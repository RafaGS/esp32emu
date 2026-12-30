"""One suspended ordered HID lease rotation around a managed common query.

No transport, timer, thread, scheduler or GUI ownership. Caller must hold
exclusive access to the existing session and ownership, prove SUSPENDED
under its scheduler lock, close all input admission, enforce deadlines,
and abort on cancellation, uncertain I/O or a changed epoch. The worker
must continue using its existing strict HID response framing.

Commands returned here have no line separator. The caller must not
pipeline them. The result transfers a new empty ownership model, not
permission to resume input. A permanent close must never use this cycle.
"""
from dataclasses import dataclass
from enum import Enum

from .hid_ordered_ownership import HIDOrderedOwnership
from .hid_protocol import HIDOperation, HIDResponseKind
from .hid_session import HIDSession, HIDSessionState
from .managed_console_receiver import (
    CommonQuery, ManagedConsoleFramer, InfoReply, ScreenReply, RemoteCaptureError,
)


class CyclePhase(str, Enum):
    READY = "READY"
    END_PENDING = "END_PENDING"
    ENDED = "ENDED"
    QUERY_PENDING = "QUERY_PENDING"
    QUERY_COMPLETE = "QUERY_COMPLETE"
    BEGIN_PENDING = "BEGIN_PENDING"
    COMPLETE_SUSPENDED = "COMPLETE_SUSPENDED"
    TRANSFERRED = "TRANSFERRED"
    FAILED = "FAILED"


class CommonCycleError(RuntimeError):
    pass


@dataclass(frozen=True)
class CommonCycleResult:
    epoch: int
    ownership: HIDOrderedOwnership
    reply: InfoReply | ScreenReply | RemoteCaptureError


class HIDCommonCycle:
    """Single-use, explicitly advanced lifecycle; no implicit recovery."""

    def __init__(self, session, ownership, query, *, epoch):
        if not isinstance(session, HIDSession) or not isinstance(ownership, HIDOrderedOwnership):
            raise ValueError("ordered HID session and model required")
        if not isinstance(query, CommonQuery) or type(epoch) is not int or epoch < 1:
            raise ValueError("explicit common query and suspended epoch required")
        if (session.state is not HIDSessionState.ACTIVE or session.pending is not None
                or session.token is None or session.held or not ownership.synchronized
                or ownership.desired or ownership.confirmed != frozenset()):
            raise CommonCycleError("confirmed-empty active lease required")
        self._session = session
        self._old = ownership
        self._old_token = session.token
        self._new_token = None
        self._query = query
        self._epoch = epoch
        self._phase = CyclePhase.READY
        self._end_ack = self._begin_ack = False
        self._fault = None
        self._framer = self._reply = self._new = None

    @property
    def phase(self):
        return self._phase

    @property
    def end_acknowledged(self):
        """Temporary END only; not a permanent application-close result."""
        return self._end_ack

    @property
    def begin_acknowledged(self):
        return self._begin_ack

    @property
    def fault(self):
        return self._fault

    def abort(self, reason):
        """Terminal, preserves historical ACK facts, never claims release."""
        if self._phase is CyclePhase.TRANSFERRED:
            raise CommonCycleError("cycle ownership already transferred")
        if self._phase is CyclePhase.FAILED:
            return
        self._fault = str(reason) or "managed common cycle aborted"
        self._phase = CyclePhase.FAILED
        self._session.transport_failed()
        self._old.invalidate(self._fault)
        if self._new is not None:
            self._new.invalidate(self._fault)
        self._framer = self._reply = self._new = None

    def _fail(self, reason):
        self.abort(reason)
        raise CommonCycleError(str(reason) or "managed common cycle failed")

    def _require(self, phase, epoch):
        if self._phase in (CyclePhase.FAILED, CyclePhase.TRANSFERRED):
            raise CommonCycleError("cycle no longer usable")
        if type(epoch) is not int or epoch != self._epoch:
            self._fail("stale suspended epoch")
        if self._phase is not phase:
            self._fail("unexpected cycle phase")

    def _check_old_empty(self):
        if (not self._old.synchronized or self._old.desired
                or self._old.confirmed != frozenset() or self._session.held
                or self._session.token != self._old_token
                or self._session.state is not HIDSessionState.ACTIVE):
            self._fail("old lease or ownership changed")

    def _check_ended(self):
        if (not self._end_ack or self._session.state is not HIDSessionState.NEGOTIATED
                or self._session.pending is not None or self._session.token is not None
                or self._session.held or self._old.fault is None):
            self._fail("inactive lease not confirmed")

    def request_end(self, now, *, epoch):
        self._require(CyclePhase.READY, epoch)
        self._check_old_empty()
        if self._session.pending is not None:
            self._fail("unexpected external HID request")
        try:
            payload = self._session.request_payload(HIDOperation.END, now)
        except Exception as exc:
            self._fail(exc)
        self._phase = CyclePhase.END_PENDING
        return payload

    def accept_end(self, wire, now, *, epoch):
        self._require(CyclePhase.END_PENDING, epoch)
        self._check_old_empty()
        if self._session.pending != (HIDOperation.END, None):
            self._fail("temporary END not pending")
        try:
            response = self._session.complete(wire, now)
        except Exception as exc:
            self._fail(exc)
        if response.kind is not HIDResponseKind.OK:
            self._fail("temporary END not acknowledged")
        self._end_ack = True
        self._old.invalidate("temporary HID lease retired")
        self._check_ended()
        self._phase = CyclePhase.ENDED

    def request_query(self, *, epoch):
        self._require(CyclePhase.ENDED, epoch)
        self._check_ended()
        self._framer = ManagedConsoleFramer(self._query)
        self._phase = CyclePhase.QUERY_PENDING
        return self._query.value

    def feed_query(self, chunk, *, epoch):
        self._require(CyclePhase.QUERY_PENDING, epoch)
        self._check_ended()
        try:
            self._framer.feed(chunk)
        except Exception as exc:
            self._fail(exc)
        return self._framer.ready

    def finish_query(self, *, epoch):
        self._require(CyclePhase.QUERY_PENDING, epoch)
        self._check_ended()
        try:
            self._reply = self._framer.finish()
        except Exception as exc:
            self._fail(exc)
        self._framer = None
        self._phase = CyclePhase.QUERY_COMPLETE

    def request_begin(self, now, *, epoch):
        self._require(CyclePhase.QUERY_COMPLETE, epoch)
        self._check_ended()
        try:
            payload = self._session.request_payload(HIDOperation.BEGIN, now)
        except Exception as exc:
            self._fail(exc)
        self._phase = CyclePhase.BEGIN_PENDING
        return payload

    def accept_begin(self, wire, now, *, epoch):
        self._require(CyclePhase.BEGIN_PENDING, epoch)
        if (self._session.state is not HIDSessionState.NEGOTIATED
                or self._session.pending != (HIDOperation.BEGIN, None)
                or self._session.token is not None or self._session.held):
            self._fail("replacement BEGIN not pending")
        try:
            response = self._session.complete(wire, now)
        except Exception as exc:
            self._fail(exc)
        if response.kind is not HIDResponseKind.SESSION:
            self._fail("replacement BEGIN not acknowledged")
        token = self._session.token
        if (self._session.state is not HIDSessionState.ACTIVE or token is None
                or token.boot_id != self._old_token.boot_id
                or token.session_id <= self._old_token.session_id
                or self._session.pending is not None or self._session.held):
            self._fail("invalid replacement HID lease")
        self._begin_ack = True
        self._new_token = token
        self._new = HIDOrderedOwnership(capacity=self._old.capacity)
        self._phase = CyclePhase.COMPLETE_SUSPENDED

    def transfer(self, now, *, epoch):
        """Transfer once to the suspended caller, never reopen input here."""
        self._require(CyclePhase.COMPLETE_SUSPENDED, epoch)
        try:
            # Validates clock and lease without sending a renewal.
            self._session.renewal_due(now)
        except Exception as exc:
            self._fail(exc)
        token = self._session.token
        if (self._session.state is not HIDSessionState.ACTIVE
                or token != self._new_token
                or self._session.pending is not None or self._session.held
                or not self._new.synchronized or self._new.desired):
            self._fail("replacement lease changed before transfer")
        result = CommonCycleResult(self._epoch, self._new, self._reply)
        self._new = self._reply = None
        self._phase = CyclePhase.TRANSFERRED
        return result
