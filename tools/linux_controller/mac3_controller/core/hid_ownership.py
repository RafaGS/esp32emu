"""Single-threaded, session-scoped HID keyboard ownership model.

This module does not submit commands or access the transport.
Its caller must serialize all access and report transaction outcomes.

Confirmed means acknowledged by the HID runtime, not delivered
to or interpreted by the emulated operating system.
"""

from dataclasses import dataclass

from .hid_protocol import HIDOperation, MAX_HELD, valid_usage


MAX_OWNERS_PER_USAGE = 16
MAX_OWNER_LENGTH = 128


class HIDOwnershipError(RuntimeError):
    pass


@dataclass(frozen=True, slots=True)
class HIDTransition:
    sequence: int
    operation: HIDOperation
    usage: int


class HIDOwnership:
    """One-use ownership model for an established empty HID session."""

    def __init__(self):
        self._owners = {}
        self._confirmed = set()
        self._pending = None
        self._sequence = 0
        self._fault = None

    @property
    def desired(self):
        return frozenset(self._owners)

    @property
    def confirmed(self):
        if self._fault is not None:
            return None
        return frozenset(self._confirmed)

    @property
    def pending(self):
        return self._pending

    @property
    def fault(self):
        return self._fault

    @property
    def synchronized(self):
        return (
            self._fault is None
            and self._pending is None
            and self.desired == self.confirmed
        )

    def _require_usable(self):
        if self._fault is not None:
            raise HIDOwnershipError(self._fault)

    @staticmethod
    def _validate_owner(owner):
        if (
            type(owner) is not str
            or not owner
            or len(owner) > MAX_OWNER_LENGTH
        ):
            raise ValueError("Invalid keyboard owner")

    @staticmethod
    def _validate_usage(usage):
        if not valid_usage(usage):
            raise ValueError("Invalid HID usage")

    def owners(self, usage):
        self._validate_usage(usage)
        return frozenset(self._owners.get(usage, ()))

    def press(self, owner, usage):
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)

        owners = self._owners.get(usage)

        if owners is not None:
            if owner in owners:
                return False
            if len(owners) >= MAX_OWNERS_PER_USAGE:
                raise ValueError("Too many keyboard owners")
            owners.add(owner)
            return True

        if len(self._owners) >= MAX_HELD:
            raise ValueError("HID desired key limit reached")

        self._owners[usage] = {owner}
        return True

    def release(self, owner, usage):
        self._require_usable()
        self._validate_owner(owner)
        self._validate_usage(usage)

        owners = self._owners.get(usage)

        if owners is None or owner not in owners:
            return False

        owners.remove(owner)

        if not owners:
            del self._owners[usage]

        return True

    def release_owner(self, owner):
        self._require_usable()
        self._validate_owner(owner)

        count = 0

        for usage in tuple(self._owners):
            if self.release(owner, usage):
                count += 1

        return count

    def release_all(self):
        self._require_usable()
        self._owners.clear()

    def next_transition(self):
        """Reserve one transition; do not call again before completion."""

        self._require_usable()

        if self._pending is not None:
            return None

        # Release before acquiring new usages. This ensures that
        # the acknowledged remote set never exceeds MAX_HELD.
        removed = self._confirmed - self.desired
        added = self.desired - self._confirmed

        if removed:
            # Release ordinary keys before modifiers.
            usage = min(
                removed,
                key=lambda u: (0xE0 <= u <= 0xE7, u),
            )
            operation = HIDOperation.UP
        elif added:
            if len(self._confirmed) >= MAX_HELD:
                raise HIDOwnershipError("Remote key limit reached")

            # Acquire modifiers before ordinary keys.
            usage = min(
                added,
                key=lambda u: (not 0xE0 <= u <= 0xE7, u),
            )
            operation = HIDOperation.DOWN
        else:
            return None

        self._sequence += 1

        self._pending = HIDTransition(
            self._sequence,
            operation,
            usage,
        )

        return self._pending

    def complete(self, transition, *, acknowledged):
        """Consume exactly the reserved transition, once."""

        self._require_usable()

        if (
            self._pending is None
            or transition is not self._pending
        ):
            self.invalidate("Unexpected transition completion")
            raise HIDOwnershipError(self._fault)

        if type(acknowledged) is not bool:
            self.invalidate("Invalid acknowledgement")
            raise HIDOwnershipError(self._fault)

        self._pending = None

        if not acknowledged:
            self.invalidate("HID transition not acknowledged")
            return

        if transition.operation is HIDOperation.DOWN:
            self._confirmed.add(transition.usage)
        else:
            self._confirmed.discard(transition.usage)

        if len(self._confirmed) > MAX_HELD:
            self.invalidate("Confirmed key limit exceeded")
            raise HIDOwnershipError(self._fault)

    def invalidate(self, reason):
        """Terminal invalidation. Never imply remote release."""

        if self._fault is not None:
            return

        self._fault = str(reason) or "HID ownership invalidated"
        self._owners.clear()
        self._confirmed.clear()
        self._pending = None
