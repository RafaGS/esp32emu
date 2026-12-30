"""Ordered HID ownership with bounded effective-edge preservation.

All access must be serialized by the caller.

The queue preserves effective ownership edges, not raw input events.
An overflow is terminal. No queued edge may be replayed into another
HID session.

The caller must stop session renewal when this model is invalidated.
This module does not own the transport or the session lifecycle.
"""

from collections import deque

from .hid_ownership import (
    HIDOwnership,
    HIDOwnershipError,
    HIDTransition,
    MAX_OWNERS_PER_USAGE,
)
from .hid_protocol import HIDOperation, MAX_HELD


MAX_QUEUED_EDGES = 256


class HIDOrderedOwnership(HIDOwnership):
    """One-use ownership model preserving effective edge order."""

    def __init__(self, *, capacity=MAX_QUEUED_EDGES):
        if (
            type(capacity) is not int
            or not 1 <= capacity <= MAX_QUEUED_EDGES
        ):
            raise ValueError("Invalid HID edge capacity")

        super().__init__()

        self._capacity = capacity
        self._edges = deque()

    @property
    def capacity(self):
        return self._capacity

    @property
    def queued_count(self):
        return len(self._edges)

    @property
    def synchronized(self):
        return (
            super().synchronized
            and not self._edges
        )

    def _append_edge(self, operation, usage):
        if len(self._edges) >= self._capacity:
            self.invalidate("HID edge queue overflow")
            raise HIDOwnershipError(self.fault)

        self._edges.append((operation, usage))

    def press(self, owner, usage):
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)

        was_held = usage in self.desired

        changed = super().press(owner, usage)

        if changed and not was_held:
            self._append_edge(HIDOperation.DOWN, usage)

        return changed

    def release(self, owner, usage):
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)

        changed = super().release(owner, usage)

        if changed and usage not in self.desired:
            self._append_edge(HIDOperation.UP, usage)

        return changed

    def toggle(self, owner, usage):
        """Toggle just this owner's lease, under the caller's lock."""
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)
        if owner in self.owners(usage):
            self.release(owner, usage)
            return False
        self.press(owner, usage)
        return True

    def tap(self, owner, usage):
        return self.combo(owner, (), usage)

    def combo(self, owner, modifiers, usage):
        """Enqueue a complete chord, preserving all pre-existing owners.

        Admission is atomic against the worker and other producers when
        the caller holds its scheduler lock. It is not a wire transaction.
        Invalid local arguments are non-mutating; FIFO overflow is terminal.
        """
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)
        if type(modifiers) is not tuple or len(modifiers) > 8:
            raise ValueError("Invalid modifier tuple")
        for mod in modifiers:
            self._validate_usage(mod)
            if not 0xE0 <= mod <= 0xE7:
                raise ValueError("Not a HID modifier")
        if len(set(modifiers)) != len(modifiers) or usage in modifiers:
            raise ValueError("Duplicate chord usage")
        if usage in self.desired:
            raise ValueError("Target usage already owned")

        before = self.desired
        if len(before | frozenset(modifiers) | {usage}) > MAX_HELD:
            raise ValueError("HID desired key limit reached")
        acquired = tuple(mod for mod in modifiers if owner not in self.owners(mod))
        for mod in acquired:
            if len(self.owners(mod)) >= MAX_OWNERS_PER_USAGE:
                raise ValueError("Too many keyboard owners")

        # Each previously unheld modifier contributes DOWN and UP.
        required = 2 + 2 * sum(mod not in before for mod in acquired)
        if len(self._edges) + required > self._capacity:
            self.invalidate("HID edge queue overflow")
            raise HIDOwnershipError(self.fault)
        try:
            for mod in acquired:
                self.press(owner, mod)
            self.press(owner, usage)
            self.release(owner, usage)
            for mod in reversed(acquired):
                self.release(owner, mod)
        except Exception as exc:
            self.invalidate("HID chord admission failed")
            raise HIDOwnershipError(self.fault) from exc
        return True

    @staticmethod
    def _release_order(usage):
        return (0xE0 <= usage <= 0xE7, usage)

    def release_owner(self, owner):
        self._require_usable()
        self._validate_owner(owner)

        usages = sorted(
            self.desired,
            key=self._release_order,
        )

        count = 0

        for usage in usages:
            if self.release(owner, usage):
                count += 1

        return count

    def suspend_release(self):
        """Revoke unsent input and release only projected remote-held keys.

        The reserved transition belongs to the worker and cannot be recalled.
        Its ACK or failure must still be processed normally. The replacement
        FIFO is based on the confirmed set *after* that transition succeeds.
        Caller must close producer admission and serialize this operation.
        """
        self._require_usable()
        projected = set(self._confirmed)
        if self._pending is not None:
            transition = self._pending
            if transition.operation is HIDOperation.DOWN:
                projected.add(transition.usage)
            elif transition.operation is HIDOperation.UP:
                projected.discard(transition.usage)
            else:
                self.invalidate("Invalid pending suspension transition")
                raise HIDOwnershipError(self.fault)
        if len(projected) > self._capacity:
            self.invalidate("HID suspension release queue overflow")
            raise HIDOwnershipError(self.fault)
        try:
            self._edges.clear()
            super().release_all()
            for usage in sorted(projected, key=self._release_order):
                self._append_edge(HIDOperation.UP, usage)
        except Exception as exc:
            self.invalidate("HID suspension release failed")
            raise HIDOwnershipError(self.fault) from exc

    def release_all(self):
        self._require_usable()

        usages = sorted(
            self.desired,
            key=self._release_order,
        )

        if len(self._edges) + len(usages) > self._capacity:
            self.invalidate("HID edge queue overflow")
            raise HIDOwnershipError(self.fault)

        super().release_all()

        for usage in usages:
            self._append_edge(HIDOperation.UP, usage)

    def next_transition(self):
        self._require_usable()

        if self.pending is not None or not self._edges:
            return None

        operation, usage = self._edges[0]

        if operation is HIDOperation.DOWN:
            valid = (
                usage not in self._confirmed
                and len(self._confirmed) < MAX_HELD
            )
        elif operation is HIDOperation.UP:
            valid = usage in self._confirmed
        else:
            valid = False

        if not valid:
            self.invalidate("Invalid ordered HID transition")
            raise HIDOwnershipError(self.fault)

        self._edges.popleft()
        self._sequence += 1

        self._pending = HIDTransition(
            self._sequence,
            operation,
            usage,
        )

        return self._pending

    def invalidate(self, reason):
        super().invalidate(reason)
        self._edges.clear()
