from collections import deque
import math
import secrets
from dataclasses import dataclass
from enum import Enum
from threading import Condition, Event, Thread, Lock
from time import monotonic, sleep

from .hid_protocol import (
    HIDOperation,
    HIDResponseKind,
    valid_usage,
)
from .hid_session import HIDSession, HIDSessionState
from .firmware_identity import PROJECT, query as identity_query, require_project, require_boot
from .identity_receiver import IdentityResponseFramer
from . import mouse_protocol as mp
from .mouse_receiver import receive_mouse_response, MouseResponseFramer
from .hid_ordered_ownership import HIDOrderedOwnership
from .hid_ownership import HIDOwnershipError, HIDTransition
from .hid_receiver import (
    HIDReceiveError,
    LOG_LINE,
    MAX_LOG_BYTES,
    receive_hid_response,
    checked_clock,
    HIDReceiveTimeout,
    HIDResponseFramer,
    MAX_READ_CALLS,
    READ_SIZE,
)
from .models import Operation
from .hid_common_cycle import HIDCommonCycle, CyclePhase
from .managed_console_receiver import (
    CommonQuery, ManagedConsoleFramer, RemoteCaptureError,
)

from .events import ControllerEvent, EventBus
from .events import EventType as E
from .models import (
    OperationKind as K,
)
from .models import (
    OperationPriority as P,
)
from .models import (
    OperationResult,
)
from .models import (
    OperationState as S,
)
from .models import (
    TransportState as T,
)

# Maximum scheduler condition wait in managed mode.
# This is not a bound on transport I/O latency.
MANAGED_SCHEDULER_WAIT = 0.025
# Admission deadline, not a bound on an already executing transport call.
ORDERED_SUSPEND_TIMEOUT = 5.0
# Whole close admission/ACK deadline; not a bound on a blocked I/O call.
ORDERED_CLOSE_TIMEOUT = 10.0
# Total transaction deadline including write; not a hard bound on blocked I/O.
COMMON_INFO_TIMEOUT = 2.0
COMMON_CAPTURE_TIMEOUT = 180.0
COMMON_READ_SIZE = 4096
COMMON_MAX_READS = 1_000_000
TEMPORARY_HID_TIMEOUT = 2.0
TEMPORARY_MAX_INTER_COMMAND_DELAY = 2.0
MOUSE_QUEUE_CAPACITY = 32


TRANSITIONS = {
    S.CREATED: {S.QUEUED, S.REJECTED},
    S.QUEUED: {S.TRANSMITTING, S.REJECTED},
    S.TRANSMITTING: {S.TRANSMITTED, S.FAILED},
    S.TRANSMITTED: {S.UNCONFIRMED, S.ACKNOWLEDGED, S.FAILED},
}


class Ticket:
    def __init__(
        self, op, receiver, dependency=None, *, hid_request=None, common_query=None
    ):
        self._mouse_report = None
        self._mouse_before = 0
        self._mouse_ack = None
        self._mouse_setup_bytes = 0
        self._identity_setup_bytes = 0
        self._identity_response = None
        self._profile_binding = None
        self._hid_request = hid_request
        self._common_query = common_query
        self._common_response = None
        self._prebegin_cancel_lock = None
        self._cycle_epoch = None
        self._temporary_end_ack = False
        self._replacement_begin_ack = False
        self._replacement_mouse_ack = False
        self._ordered_transition = None
        self._hid_response = None
        self.dependency = dependency
        self.op = op
        self.receiver = receiver
        self._result = OperationResult(op.operation_id, S.CREATED)
        self.done = Event()
        self.cancelled = Event()
        self._frame = None

    @property
    def result(self):
        return self._result

    def cancel(self):
        gate = self._prebegin_cancel_lock
        if gate is not None:
            with gate:
                if not self.done.is_set():
                    self.cancelled.set()
            return
        if self.receiver or self._cycle_epoch is not None:
            self.cancelled.set()

    @property
    def hid_response(self):
        if not self.done.is_set():
            return None
        return self._hid_response

    @property
    def mouse_ack(self):
        return self._mouse_ack if self.done.is_set() else None

    @property
    def firmware_identity(self):
        if not self.done.is_set() or self.result.state is not S.ACKNOWLEDGED:
            return None
        return self._identity_response

    @property
    def profile_binding(self):
        if not self.done.is_set() or self.result.state is not S.ACKNOWLEDGED:
            return None
        return self._profile_binding

    @property
    def common_response(self):
        if not self.done.is_set():
            return None
        return self._common_response

    @property
    def temporary_end_acknowledged(self):
        return self.done.is_set() and self._temporary_end_ack

    @property
    def replacement_begin_acknowledged(self):
        return self.done.is_set() and self._replacement_begin_ack

    @property
    def replacement_mouse_acknowledged(self):
        return self.done.is_set() and self._replacement_mouse_ack

    @property
    def frame(self):
        return (
            None if self.cancelled.is_set() or not self.done.is_set() else self._frame
        )

    def _advance(self, state, error=None, **changes):
        old = self.result
        if state not in TRANSITIONS.get(old.state, ()):
            raise RuntimeError("invalid transition")
        fields = {
            "bytes_written": old.bytes_written,
            "write_attempted": old.write_attempted,
            "transmitted_at": old.transmitted_at,
        }
        fields.update(changes)
        self._result = OperationResult(
            old.operation_id,
            state,
            getattr(error, "code", type(error).__name__) if error else None,
            str(error) if error else None,
            **fields,
        )
        if self.result.terminal:
            self.done.set()


class HIDFocusState(str, Enum):
    ACTIVE = "ACTIVE"
    DRAINING = "DRAINING"
    SUSPENDED = "SUSPENDED"
    ROTATING = "ROTATING"
    TERMINAL = "TERMINAL"


@dataclass(frozen=True, slots=True)
class HIDOwnershipSnapshot:
    # Confirmation is a firmware ACK, not guest delivery.
    accepting: bool
    desired: frozenset
    confirmed: frozenset | None
    pending: HIDTransition | None
    queued_count: int
    fault: str | None
    # Immutable copy of the authoritative owner sets, not a GUI lease table.
    owners: tuple[tuple[int, frozenset[str]], ...] = ()
    focus_state: HIDFocusState = HIDFocusState.ACTIVE
    focus_epoch: int = 0


class SerialClient:
    """One-use session. The worker alone calls Transport methods."""

    def __init__(
        self, transport, config, generation=1,
        capacity=16, reserve=128, *,
        managed_hid=False,
        stream_boundary_confirmed=False,
        ordered_hid=False,
        managed_mouse=False,
        combined_capture=False,
        combined_prebegin_info=False,
        expected_firmware_project=None,
        profile_admission=None,
    ):
        if type(managed_hid) is not bool:
            raise TypeError("managed_hid must be bool")

        if type(stream_boundary_confirmed) is not bool:
            raise TypeError("stream_boundary_confirmed must be bool")

        if managed_hid and not stream_boundary_confirmed:
            raise ValueError(
                "Managed HID requires an externally established stream boundary"
            )

        if type(ordered_hid) is not bool:
            raise TypeError("ordered_hid must be bool")
        if ordered_hid and not managed_hid:
            raise ValueError("Ordered HID requires managed HID")

        if type(managed_mouse) is not bool:
            raise TypeError("managed_mouse must be bool")
        if managed_mouse and (not ordered_hid or config.command_separator != b"\n"):
            raise ValueError("Managed mouse requires ordered HID and LF framing")
        if type(combined_capture) is not bool:
            raise TypeError("combined_capture must be bool")
        if combined_capture and not managed_mouse:
            raise ValueError("Combined capture requires managed mouse")
        if type(combined_prebegin_info) is not bool:
            raise TypeError("combined_prebegin_info must be bool")
        if combined_prebegin_info and not managed_mouse:
            raise ValueError("Combined pre-BEGIN INFO requires managed mouse")
        if expected_firmware_project is not None:
            if (type(expected_firmware_project) is not str
                    or PROJECT.fullmatch(expected_firmware_project) is None):
                raise ValueError("Invalid expected firmware project")
            if not managed_mouse or combined_prebegin_info:
                raise ValueError("Identity requires combined HID without pre-BEGIN INFO")
        if profile_admission is not None:
            from ..profile_admission import ProfileAdmission
            if type(profile_admission) is not ProfileAdmission:
                raise TypeError("ProfileAdmission required")
            if expected_firmware_project is not None:
                raise ValueError("Explicit project and automatic admission are mutually exclusive")
            if not managed_mouse or combined_prebegin_info:
                raise ValueError("Profile admission requires combined HID without pre-BEGIN INFO")
            if (getattr(transport,"automatic_generation",None)!=generation
                    or not callable(getattr(transport,"bind_profile",None))):
                raise ValueError("Automatic admission requires generation-bound trace")
        self._profile_admission = profile_admission
        self._resolved_profile = None
        self._identity_required = expected_firmware_project is not None or profile_admission is not None
        self._expected_firmware_project = expected_firmware_project
        self._identity_attempted = False
        self._firmware_identity = None
        self._combined_prebegin_info = combined_prebegin_info
        self._prebegin_info_admitted = False
        self._prebegin_info_framed = False
        self._combined_capture = combined_capture
        self._managed_mouse = managed_mouse
        self._mouse_queue = deque()
        self._mouse_pending = None
        self._mouse_mask = None
        self._mouse_seq = 0
        self._mouse_capable = False
        self._ordered_hid = ordered_hid
        self._ownership = None
        self._ordered_started = False
        self._ordered_accepting = False
        self._ordered_abort = None
        self._ordered_focus = HIDFocusState.ACTIVE
        self._ordered_focus_epoch = 0
        self._ordered_suspend_deadline = None
        self._ordered_close_requested = False
        self._ordered_close_deadline = None
        self._ordered_end_acknowledged = False
        self._managed_hid = managed_hid
        self._hid_session = None
        self._hid_idle_line = bytearray()
        # Protected by self.lock: opened only by MANAGED CAPS ACK, closed
        # permanently on first admitted BEGIN. Not a new HID session lifecycle.
        self._common_window = False
        self._common_begin_admitted = False
        self._common_ticket = None
        self.transport = transport
        self.config = config
        self.generation = generation
        self.capacity = capacity
        self.reserve = reserve
        self.bus = EventBus()
        self.lock = Condition()
        self.queue = deque()
        self.state = T.DISCONNECTED
        self.ready = Event()
        self.closed = Event()
        self._transport_close_succeeded = None
        self.error = None
        self.thread = Thread(target=self._run, daemon=True)
        self.active = None

    def emit(self, event, t=None, detail=""):
        self.bus.publish(
            ControllerEvent(
                event,
                {
                    "generation": self.generation,
                    "kind": t.op.kind.name if t else "",
                    "id": t.op.operation_id if t else "",
                    "detail": str(detail),
                },
            )
        )

    def start(self):
        with self.lock:
            if self.thread.ident is not None:
                raise RuntimeError("session already used")
            self.state = T.CONNECTING
            self.thread.start()

    def submit(self, op, receiver=None, dependency=None):
        t = Ticket(op, receiver, dependency)
        with self.lock:
            critical = op.priority == P.CRITICAL and op.kind in (
                K.KEY_UP,
                K.MOUSE_BUTTON,
            )
            if self._managed_hid or op.kind in (K.HID_TRANSACTION, K.MANAGED_COMMON_QUERY):
                reason = "Use explicit managed HID submission"
            elif dependency and dependency.result.state == S.REJECTED:
                reason = "Pulsación previa descartada"
            elif self.state != T.CONNECTED or op.session_generation != self.generation:
                reason = "Sesión inactiva"
            elif op.priority == P.CRITICAL and not critical:
                reason = "Prioridad reservada"
            elif (
                not op.payload
                or b"\n" in op.payload
                or b"\r" in op.payload
                or (op.kind == K.CAPTURE) != (receiver is not None)
            ):
                reason = "Operación inválida"
            elif len(self.queue) >= self.capacity + (self.reserve if critical else 0):
                reason = "Cola llena"
                self.emit(E.QUEUE_SATURATED, t)
            else:
                t._advance(S.QUEUED)
                self.queue.append(t)
                self.emit(E.OPERATION_QUEUED, t)
                self.lock.notify()
                return t
            self._reject(t, reason)
            return t

    def _common_pending_locked(self):
        return self._common_ticket is not None and not self._common_ticket.done.is_set()

    def submit_common(self, query):
        """One explicit, read-only query in the negotiated pre-BEGIN window.

        No user-supplied payload or receiver. No capture within a HID lease.
        The window never reopens on this client after BEGIN admission.
        """
        op = Operation(K.MANAGED_COMMON_QUERY, b"",
                       session_generation=self.generation)
        t = Ticket(op, None, common_query=query)
        with self.lock:
            if self._managed_mouse and (
                    not self._combined_prebegin_info or query is not CommonQuery.INFO):
                reason = "Combined HID common queries not qualified"
            elif self._combined_prebegin_info and self._prebegin_info_admitted:
                reason = "Pre-BEGIN INFO already admitted"
            elif not isinstance(query, CommonQuery):
                reason = "Invalid managed common query"
            elif not self._managed_hid or self.state != T.CONNECTED:
                reason = "Managed console inactive"
            elif not self._common_window or self._ordered_abort or self._ordered_close_requested:
                reason = "Common query requires negotiated pre-BEGIN window"
            elif self.queue or self._common_pending_locked() or (
                self.active is not None and not self.active.done.is_set()
            ):
                reason = "Managed console busy"
            elif len(self.queue) >= self.capacity:
                reason = "Managed console queue full"
            else:
                if self._combined_prebegin_info:
                    t._prebegin_cancel_lock = Lock()
                    self._prebegin_info_admitted = True
                self._common_ticket = t
                t._advance(S.QUEUED)
                self.queue.append(t)
                self.emit(E.OPERATION_QUEUED, t)
                self.lock.notify()
                return t
            self._reject(t, reason)
            return t

    def submit_suspended_common(self, query, *, epoch):
        """One temporary END/query/BEGIN on an already suspended epoch.

        The outer ticket counts all commands, including optional mouse activation. No input is
        resumed here; caller must explicitly resume the same epoch.
        """
        op = Operation(K.MANAGED_COMMON_QUERY, b"",
                       session_generation=self.generation)
        t = Ticket(op, None, common_query=query)
        with self.lock:
            model = self._ownership
            if self._managed_mouse and not self._combined_capture:
                reason = "Combined HID rotation not qualified"
            elif not isinstance(query, CommonQuery):
                reason = "Invalid managed common query"
            elif type(epoch) is not int or epoch != self._ordered_focus_epoch or epoch < 1:
                reason = "Stale suspended epoch"
            elif (not self._ordered_hid or self.state != T.CONNECTED
                    or self._ordered_abort or self._ordered_close_requested
                    or not self._ordered_accepting
                    or self._ordered_focus is not HIDFocusState.SUSPENDED
                    or model is None or not model.synchronized or model.desired
                    or model.confirmed != frozenset()
                    or not self._mouse_empty_locked()):
                reason = "Confirmed empty ordered suspension required"
            elif (not math.isfinite(self.config.inter_command_delay_s)
                  or self.config.inter_command_delay_s > TEMPORARY_MAX_INTER_COMMAND_DELAY):
                reason = "Unsupported temporary rotation inter-command delay"
            elif self.queue or self._common_pending_locked() or (
                self.active is not None and not self.active.done.is_set()
            ):
                reason = "Managed console busy"
            elif len(self.queue) >= self.capacity:
                reason = "Managed console queue full"
            else:
                t._cycle_epoch = epoch
                self._ordered_focus = HIDFocusState.ROTATING
                self._common_ticket = t
                t._advance(S.QUEUED)
                self.queue.append(t)
                self.emit(E.OPERATION_QUEUED, t)
                self.lock.notify()
                return t
            self._reject(t, reason)
            return t

    @property
    def combined_capture_enabled(self):
        return self._combined_capture

    @property
    def managed_mouse_enabled(self):
        return self._managed_mouse

    def mouse_snapshot(self):
        """Firmware ACK state, not evidence of delivery to the guest."""
        with self.lock:
            return (self._mouse_accepting_locked(), self._mouse_mask,
                    len(self._mouse_queue), self._mouse_pending is not None,
                    self._ordered_focus_epoch)

    def _mouse_accepting_locked(self):
        return (self._managed_mouse and self._mouse_mask is not None
                and self.state == T.CONNECTED and self._ordered_accepting
                and not self._ordered_abort
                and self._ordered_focus is HIDFocusState.ACTIVE)

    def submit_mouse(self, dx, dy, mask, *, epoch=None):
        """Queue one relative report with a complete mask; no direct I/O.
        The producer is single-owner. Motion batching belongs above this API.
        """
        t = Ticket(Operation(K.HID_TRANSACTION, b"",
                  session_generation=self.generation), None)
        with self.lock:
            if not self._mouse_accepting_locked():
                self._reject(t, "Managed mouse inactive")
                return t
            try:
                self._check_focus_epoch_locked(epoch)
            except HIDOwnershipError as exc:
                self._reject(t, str(exc))
                return t
            if (any(type(n) is not int or not -mp.DELTA <= n <= mp.DELTA
                    for n in (dx,dy))
                    or type(mask) is not int or not 0 <= mask <= mp.MASK):
                self._reject(t, "Invalid mouse report")
                return t
            if len(self._mouse_queue) >= MOUSE_QUEUE_CAPACITY:
                self._abort_ordered_locked("Mouse queue overflow; remote state uncertain")
                self._reject(t, "Mouse queue full; session aborted")
                return t
            t._mouse_report = (dx,dy,mask)
            # All effective keyboard edges already queued precede this report.
            # Later keyboard edges cannot pass it.
            t._mouse_before = self._ownership.queued_count
            t._advance(S.QUEUED)
            self._mouse_queue.append(t)
            self.emit(E.OPERATION_QUEUED, t)
            self.lock.notify_all()
            return t

    def _discard_mouse_locked(self, reason):
        while self._mouse_queue:
            self._reject(self._mouse_queue.popleft(), reason)

    def _mouse_empty_locked(self):
        return (not self._managed_mouse or
                (self._mouse_mask == 0 and not self._mouse_queue
                 and self._mouse_pending is None))

    def _mouse_work_pending(self):
        return self._managed_mouse and (
            bool(self._mouse_queue) or
            (self._ordered_focus is HIDFocusState.DRAINING
             and self._mouse_mask not in (None,0)
             and self._mouse_pending is None))

    def _mouse_next_ready(self):
        return self._mouse_work_pending() and (
            not self._mouse_queue or self._mouse_queue[0]._mouse_before == 0)

    def _make_mouse_ticket(self):
        if self._mouse_pending is not None:
            raise HIDOwnershipError("Mouse transaction already admitted")
        if self._mouse_queue:
            t = self._mouse_queue.popleft()
            if t._mouse_before:
                raise HIDOwnershipError("Mouse keyboard barrier not satisfied")
        else:
            t = Ticket(Operation(K.HID_TRANSACTION,b"",
                       session_generation=self.generation),None)
            t._mouse_report = (0,0,0)
            t._advance(S.QUEUED)
        self._mouse_pending = t
        t._advance(S.TRANSMITTING)
        return t

    def _mouse_exchange(self, data, t):
        # Only called in the transport worker, with no v1 ticket outstanding.
        if self._hid_idle_line or self._hid_session.pending is not None:
            raise HIDReceiveError("Uncertain mouse stream boundary")
        with self.lock:
            if self.state != T.CONNECTED or self._ordered_abort:
                raise HIDOwnershipError("Mouse session stopped")
        self._hid_session.renewal_due(monotonic())
        count = self.transport.write(data)
        if type(count) is int and 0 <= count <= len(data):
            t._mouse_setup_bytes += count
        if type(count) is not int or count != len(data):
            raise OSError("Partial mouse write; no retry")
        wire = receive_mouse_response(self.transport)
        self._hid_session.renewal_due(monotonic())
        return wire

    def _read_firmware_identity(self, t):
        # Called only by the worker, after both capabilities and before BEGIN.
        session = self._hid_session
        if (session.state is not HIDSessionState.NEGOTIATED
                or session.pending is not None or session.token is not None
                or session.held or not self._mouse_capable or self._hid_idle_line):
            raise HIDReceiveError("Identity requires a negotiated inactive stream")
        nonce = secrets.randbelow((1 << 64) - 1) + 1
        data = identity_query(nonce)
        framer = IdentityResponseFramer(nonce)
        previous = checked_clock(monotonic)
        deadline = previous + COMMON_INFO_TIMEOUT

        def check():
            nonlocal previous
            self._common_check_running()
            if t.cancelled.is_set():
                raise HIDReceiveError("Identity negotiation cancelled")
            previous = checked_clock(monotonic, previous)
            if previous >= deadline:
                raise HIDReceiveTimeout("Identity response deadline")

        check()
        count = self.transport.write(data)
        if type(count) is int and 0 <= count <= len(data):
            t._identity_setup_bytes += count
        if type(count) is not int or count != len(data):
            raise OSError("Partial identity write; no retry")
        check()
        for _ in range(MAX_READ_CALLS):
            check()
            chunk = self.transport.read(READ_SIZE)
            check()
            framer.feed(chunk)
            # One empty bounded read, not a proof of future stream silence.
            if not chunk and framer.ready:
                identity = framer.finish()
                if self._profile_admission is None:
                    require_project(identity, self._expected_firmware_project)
                check()
                return identity
            if not chunk:
                sleep(min(0.001, max(0.0, deadline - previous)))
        raise HIDReceiveError("Identity receive call limit exceeded")

    def _mouse_negotiate(self, operation, t):
        if not self._managed_mouse:
            return
        if operation is HIDOperation.CAPABILITIES:
            if self._hid_session.state is not HIDSessionState.NEGOTIATED:
                raise HIDOwnershipError("Combined mode requires managed HID")
            sleep(self.config.inter_command_delay_s)
            if mp.parse_probe(self._mouse_exchange(mp.probe(), t)) is not mp.Capability.AVAILABLE:
                raise HIDOwnershipError("Required mouse capability unavailable")
            self._mouse_capable = True
        elif operation is HIDOperation.BEGIN:
            if not self._mouse_capable:
                raise HIDOwnershipError("Mouse capability was not established")
            token = self._hid_session.token
            sleep(self.config.inter_command_delay_s)
            mp.parse_activate(self._mouse_exchange(mp.activate(token), t), token)
            with self.lock:
                if self.state != T.CONNECTED or self._ordered_abort:
                    raise HIDOwnershipError("Mouse activation interrupted")
                self._mouse_mask = 0
                self._mouse_seq = 0

    def _execute_mouse(self, t):
        count=0
        attempted=False
        try:
            if self._hid_session.state is not HIDSessionState.ACTIVE:
                raise HIDOwnershipError("Mouse requires active shared lease")
            with self.lock:
                if self._mouse_pending is not t or self._mouse_mask is None:
                    raise HIDOwnershipError("Mouse admission lost")
                previous=self._mouse_mask
                if self._mouse_seq >= mp.MAX_SEQ:
                    raise HIDOwnershipError("Mouse sequence exhausted")
                self._mouse_seq += 1
                seq=self._mouse_seq
            dx,dy,mask=t._mouse_report
            report=mp.Report(self._hid_session.token,seq,dx,dy,mask)
            data=mp.encode_report(report.token,seq,dx,dy,mask)
            self.emit(E.TRANSACTION_STARTED,t)
            # One atomic write, never replay a relative report.
            if self._hid_idle_line or self._hid_session.pending is not None:
                raise HIDReceiveError("Uncertain mouse stream boundary")
            self._hid_session.renewal_due(monotonic())
            attempted=True
            n=self.transport.write(data)
            if type(n) is int and 0 <= n <= len(data):
                count=n
            if type(n) is not int or n != len(data):
                raise OSError("Partial mouse write; no retry")
            t._advance(S.TRANSMITTED,transmitted_at=monotonic(),
                       bytes_written=count,write_attempted=True)
            self.emit(E.OPERATION_TRANSMITTED,t)
            ack=mp.parse_ack(receive_mouse_response(self.transport),report)
            self._hid_session.renewal_due(monotonic())
            if (dx or dy or mask!=previous) and ack.result is not mp.Result.CALLBACK_RETURNED_UNCONFIRMED:
                raise HIDReceiveError("Mouse effect callback not established")
            with self.lock:
                if self.state != T.CONNECTED or self._ordered_abort:
                    raise HIDOwnershipError("Mouse ACK after terminal invalidation")
                self._mouse_mask=mask
                self._mouse_pending=None
                t._mouse_ack=ack
                self._ordered_progress_locked(monotonic())
                t._advance(S.ACKNOWLEDGED)
                self.lock.notify_all()
            self.emit(E.TRANSACTION_COMPLETED,t)
        except BaseException as exc:
            self._hid_session.transport_failed()
            with self.lock:
                self._mouse_pending=None
                self._abort_ordered_locked(exc)
                if not t.result.terminal:
                    t._advance(S.FAILED,exc,bytes_written=count,
                               write_attempted=attempted)
                self.emit(E.OPERATION_FAILED,t,exc)
                self.emit(E.TRANSACTION_FAILED,t,exc)
            raise

    @property
    def ordered_hid_enabled(self):
        return self._ordered_hid

    def hid_ownership_snapshot(self):
        with self.lock:
            model = self._ownership
            if model is None:
                return None
            return HIDOwnershipSnapshot(
                self._ordered_accepting and self.state == T.CONNECTED
                and self._ordered_focus is HIDFocusState.ACTIVE,
                model.desired, model.confirmed, model.pending,
                model.queued_count, model.fault,
                tuple((usage, model.owners(usage))
                      for usage in sorted(model.desired)),
                self._ordered_focus, self._ordered_focus_epoch,
            )

    @property
    def transport_close_succeeded(self):
        """None before close returns; True/False records its local result."""
        with self.lock:
            return self._transport_close_succeeded

    @property
    def ordered_end_acknowledged(self):
        """Valid END ACK accepted under the worker's ownership lock."""
        with self.lock:
            return self._ordered_end_acknowledged

    def _abort_ordered_locked(self, reason):
        # Admission and invalidation linearize under the scheduler lock.
        # An already admitted wire transaction can still finish.
        self._ordered_accepting = False
        self._ordered_focus = HIDFocusState.TERMINAL
        self._ordered_suspend_deadline = None
        self._ordered_close_deadline = None
        if self._ordered_abort is None:
            self._ordered_abort = str(reason) or "Ordered HID invalidated"
        self._mouse_mask = None
        self._discard_mouse_locked(self._ordered_abort)
        if self._ownership is not None:
            self._ownership.invalidate(self._ordered_abort)
        self.lock.notify_all()

    def _check_focus_epoch_locked(self, epoch):
        # Pre-suspension callers retain the original API. After the first
        # suspension, all producers must identify their focus generation.
        if epoch is None:
            epoch = 0
        if type(epoch) is not int or epoch != self._ordered_focus_epoch:
            raise HIDOwnershipError("Stale ordered HID focus epoch")

    def _ordered_progress_locked(self, now):
        if self._ordered_close_deadline is not None and now >= self._ordered_close_deadline:
            self._abort_ordered_locked("Ordered HID close deadline expired")
            raise HIDOwnershipError(self._ordered_abort)
        if self._ordered_focus is not HIDFocusState.DRAINING:
            return
        if now >= self._ordered_suspend_deadline:
            self._abort_ordered_locked("Ordered HID suspension deadline expired")
            raise HIDOwnershipError(self._ordered_abort)
        if (self._ownership.synchronized and not self._ownership.desired
                and self._mouse_empty_locked()):
            self._ordered_focus = HIDFocusState.SUSPENDED
            self._ordered_suspend_deadline = None
            self.lock.notify_all()

    def hid_suspend(self, *, epoch=None):
        """Close admission, revoke unsent edges, and drain necessary UPs.

        Returns the new focus epoch, not confirmation of remote release.
        Repeated calls with the current epoch never extend the deadline.
        """
        with self.lock:
            if not self._ordered_hid or self.state != T.CONNECTED:
                raise HIDOwnershipError("Ordered HID session inactive")
            self._check_focus_epoch_locked(epoch)
            if self._ordered_abort:
                raise HIDOwnershipError(self._ordered_abort)
            if self._ownership is None:
                self._abort_ordered_locked("Focus lost before ordered HID BEGIN")
                raise HIDOwnershipError(self._ordered_abort)
            if not self._ordered_accepting:
                raise HIDOwnershipError("Ordered HID session ending or ended")
            if self._ordered_focus is not HIDFocusState.ACTIVE:
                self._ordered_progress_locked(monotonic())
                return self._ordered_focus_epoch

            now = monotonic()
            self._ordered_focus_epoch += 1
            self._ordered_focus = HIDFocusState.DRAINING
            self._ordered_suspend_deadline = now + ORDERED_SUSPEND_TIMEOUT
            try:
                self._discard_mouse_locked("Mouse focus epoch retired")
                self._ownership.suspend_release()
                self._ordered_progress_locked(monotonic())
            except HIDOwnershipError as exc:
                self._abort_ordered_locked(exc)
                raise
            self.lock.notify_all()
            return self._ordered_focus_epoch

    def hid_begin_close(self, *, epoch=None):
        """Atomically enter an irreversible close barrier for this client."""
        with self.lock:
            if self._ordered_focus is HIDFocusState.ROTATING:
                self._check_focus_epoch_locked(epoch)
                # A temporary END is not evidence of permanent close. Stop
                # the cycle fail-closed; worker owns any in-flight wire result.
                self._abort_ordered_locked("Permanent close interrupted temporary HID rotation")
                raise HIDOwnershipError(self._ordered_abort)
            start = monotonic()
            current = self.hid_suspend(epoch=epoch)
            if not self._ordered_close_requested:
                self._ordered_close_requested = True
                self._ordered_close_deadline = start + ORDERED_CLOSE_TIMEOUT
            self.lock.notify_all()
            return current

    def hid_close_progress(self):
        """Check the deadline from a controller poll, even during blocked I/O."""
        with self.lock:
            if not self._ordered_close_requested:
                raise HIDOwnershipError("Ordered HID close not requested")
            self._ordered_progress_locked(monotonic())

    def hid_resume(self, epoch):
        """Reopen only a confirmed-empty suspension of this focus epoch."""
        with self.lock:
            if not self._ordered_hid or self.state != T.CONNECTED:
                raise HIDOwnershipError("Ordered HID session inactive")
            self._check_focus_epoch_locked(epoch)
            if self._ordered_abort or not self._ordered_accepting or self._ordered_close_requested:
                raise HIDOwnershipError("Ordered HID session inactive")
            self._ordered_progress_locked(monotonic())
            if self._ordered_focus is HIDFocusState.DRAINING:
                return False
            if self._ordered_focus is not HIDFocusState.SUSPENDED:
                return False
            if not self._mouse_empty_locked():
                self._abort_ordered_locked("Mouse not confirmed empty before resume")
                raise HIDOwnershipError(self._ordered_abort)
            self._ordered_focus = HIDFocusState.ACTIVE
            self.lock.notify_all()
            return True

    def _ordered_input(self, method, *args, epoch=None):
        with self.lock:
            if (
                not self._ordered_hid or self.state != T.CONNECTED
                or not self._ordered_accepting or self._ordered_abort
                or self._ordered_focus is not HIDFocusState.ACTIVE
            ):
                raise HIDOwnershipError("Ordered HID input inactive")
            self._check_focus_epoch_locked(epoch)
            try:
                result = getattr(self._ownership, method)(*args)
            except HIDOwnershipError as exc:
                self._abort_ordered_locked(exc)
                raise
            self.lock.notify_all()
            return result

    def hid_press(self, owner, usage, *, epoch=None):
        return self._ordered_input("press", owner, usage, epoch=epoch)

    def hid_release(self, owner, usage, *, epoch=None):
        return self._ordered_input("release", owner, usage, epoch=epoch)

    def hid_toggle(self, owner, usage, *, epoch=None):
        return self._ordered_input("toggle", owner, usage, epoch=epoch)

    def hid_tap(self, owner, usage, *, epoch=None):
        return self._ordered_input("tap", owner, usage, epoch=epoch)

    def hid_combo(self, owner, modifiers, usage, *, epoch=None):
        return self._ordered_input("combo", owner, modifiers, usage, epoch=epoch)

    def hid_release_owner(self, owner, *, epoch=None):
        return self._ordered_input("release_owner", owner, epoch=epoch)

    def hid_release_all(self, *, epoch=None):
        return self._ordered_input("release_all", epoch=epoch)

    def abort_hid_ownership(self, reason="Ordered HID invalidated"):
        with self.lock:
            if not self._ordered_hid:
                raise HIDOwnershipError("Ordered HID is not enabled")
            self._abort_ordered_locked(reason)

    def _ordered_submission_reason(self, operation):
        # No raw key mutation or explicit renew can bypass ownership.
        if self._ordered_abort:
            return self._ordered_abort
        if operation in (HIDOperation.CAPABILITIES, HIDOperation.BEGIN):
            if self._ordered_started:
                return "Ordered HID session already used"
            return None
        if operation is HIDOperation.END:
            model = self._ownership
            if (
                not self._ordered_accepting or model is None
                or not model.synchronized or model.desired
                or not self._mouse_empty_locked()
            ):
                return "Ordered HID must be empty and synchronized before END"
            return None
        return "Use ordered HID ownership API"

    def submit_hid(self, operation, *, usage=None):
        # The queue contains intent, not a token-bearing wire command.
        op = Operation(
            K.HID_TRANSACTION,
            b"",
            session_generation=self.generation,
        )
        t = Ticket(op, None, hid_request=(operation, usage))

        with self.lock:
            if not self._managed_hid:
                reason = "Managed HID is not enabled"
            elif self.state != T.CONNECTED:
                reason = "Session inactive"
            elif self._common_pending_locked():
                reason = "Managed common query in progress"
            elif not isinstance(operation, HIDOperation):
                reason = "Invalid HID operation"
            elif operation in (HIDOperation.DOWN, HIDOperation.UP):
                reason = None if valid_usage(usage) else "Invalid HID usage"
            elif usage is not None:
                reason = "Unexpected HID usage"
            else:
                reason = None

            if reason is None and self._identity_required:
                if operation is HIDOperation.CAPABILITIES and self._identity_attempted:
                    reason = "Identity negotiation already admitted"
                elif operation is HIDOperation.BEGIN and self._firmware_identity is None:
                    reason = "Verified firmware project required"
            if (reason is None and self._combined_prebegin_info
                    and operation is HIDOperation.BEGIN and not self._prebegin_info_framed):
                reason = "Pre-BEGIN INFO framing required"
            if reason is None and self._ordered_hid:
                reason = self._ordered_submission_reason(operation)

            critical = operation in (
                HIDOperation.UP,
                HIDOperation.RELEASE,
                HIDOperation.END,
            )

            limit = self.capacity + (self.reserve if critical else 0)

            if reason is None and len(self.queue) >= limit:
                reason = "HID queue full"
                self.emit(E.QUEUE_SATURATED, t)

            if reason is not None:
                self._reject(t, reason)
                return t

            if (operation is HIDOperation.CAPABILITIES
                    and self._identity_required):
                self._identity_attempted = True
                t._prebegin_cancel_lock = Lock()
            if operation is HIDOperation.BEGIN:
                self._common_begin_admitted = True
                self._common_window = False
            if self._ordered_hid and operation is HIDOperation.END:
                # Close input admission before END becomes visible.
                self._ordered_accepting = False
            t._advance(S.QUEUED)
            self.queue.append(t)
            self.emit(E.OPERATION_QUEUED, t)
            self.lock.notify()
            return t

    def _hid_idle_poll(self):
        # Never silently discard an unsolicited HID response.
        chunk = self.transport.read(4096)

        if type(chunk) is not bytes or len(chunk) > 4096:
            raise HIDReceiveError("invalid idle read")

        for byte in chunk:
            self._hid_idle_line.append(byte)

            if len(self._hid_idle_line) > MAX_LOG_BYTES:
                raise HIDReceiveError("idle line too long")

            if byte == 10:
                line = bytes(self._hid_idle_line[:-1])
                line = line.removesuffix(b"\r")
                self._hid_idle_line.clear()

                if line and not LOG_LINE.fullmatch(line):
                    raise HIDReceiveError("unsolicited stream data")

    def _ordered_ack(self, t):
        if not self._ordered_hid:
            return
        operation, _ = t._hid_request
        with self.lock:
            if self.state != T.CONNECTED or self._ordered_abort:
                # The wire ACK may be valid, but cannot revive ownership.
                return
            self._ordered_progress_locked(monotonic())
            if operation is HIDOperation.BEGIN:
                if self._ordered_started or self._hid_session.held:
                    raise HIDOwnershipError("Unexpected ordered BEGIN")
                self._ownership = HIDOrderedOwnership()
                self._ordered_started = True
                self._ordered_accepting = True
            elif operation is HIDOperation.END:
                self._ordered_accepting = False
                self._ordered_focus = HIDFocusState.TERMINAL
                self._ordered_suspend_deadline = None
                self._ordered_close_deadline = None
                self._ordered_end_acknowledged = True
                self._mouse_mask = None
                self._ownership.invalidate("Ordered HID session ended")
            elif t._ordered_transition is not None:
                self._ownership.complete(
                    t._ordered_transition, acknowledged=True
                )
                if self._ownership.confirmed != self._hid_session.held:
                    raise HIDOwnershipError("Ordered HID confirmation mismatch")
                self._ordered_progress_locked(monotonic())

    def _ordered_failure(self, t, reason):
        if not self._ordered_hid:
            return
        operation, _ = t._hid_request
        with self.lock:
            if (
                t._ordered_transition is not None
                or operation in (HIDOperation.END, HIDOperation.RENEW)
                or self._hid_session.state is HIDSessionState.FAULTED
            ):
                self._abort_ordered_locked(reason)

    def _execute_hid(self, t):
        session = self._hid_session
        operation, usage = t._hid_request
        count = 0
        attempted = False
        data = b""

        try:
            if self._hid_idle_line:
                raise HIDReceiveError("partial idle stream line")

            payload = session.request_payload(
                operation, monotonic(), usage=usage
            )

            data = payload + self.config.command_separator
            self.emit(E.TRANSACTION_STARTED, t)

            while count < len(data):
                attempted = True
                n = self.transport.write(data[count:])

                if type(n) is not int or not 0 < n <= len(data) - count:
                    raise OSError("HID write made no progress")

                count += n

            t._advance(
                S.TRANSMITTED,
                transmitted_at=monotonic(),
                bytes_written=count,
                write_attempted=True,
            )

            self.emit(E.OPERATION_TRANSMITTED, t)

            wire = receive_hid_response(self.transport)
            response = session.complete(wire, monotonic())
            t._hid_response = response

            if response.kind is HIDResponseKind.ERROR:
                error = RuntimeError(response.error.value)
                self._ordered_failure(t, error)
                t._advance(S.FAILED, error)
                self.emit(E.OPERATION_FAILED, t, error)
                self.emit(E.TRANSACTION_FAILED, t, error)

                if session.state is HIDSessionState.FAULTED:
                    raise error

                # Only explicitly permitted admission errors
                # leave the session usable. Never retry here.
                return

            if operation is HIDOperation.CAPABILITIES:
                with self.lock:
                    self._common_window = (
                        self.state == T.CONNECTED and not self._ordered_abort
                        and not self._common_begin_admitted
                        and session.state is HIDSessionState.NEGOTIATED
                    )
            if (operation is HIDOperation.BEGIN
                    and self._identity_required):
                require_boot(self._firmware_identity, session.token)
            self._mouse_negotiate(operation, t)
            self._ordered_ack(t)
            if (operation is HIDOperation.CAPABILITIES
                    and self._identity_required):
                sleep(self.config.inter_command_delay_s)
                identity = self._read_firmware_identity(t)
                binding = None if self._profile_admission is None else self._profile_admission.resolve(identity, self.generation)
                # Atomic publication versus cancellation and stop.
                with self.lock, t._prebegin_cancel_lock:
                    self._common_check_running()
                    if t.cancelled.is_set():
                        raise HIDReceiveError("Identity negotiation cancelled")
                    if binding is not None:
                        self.transport.bind_profile(binding)
                    self._resolved_profile = t._profile_binding = binding
                    self._firmware_identity = t._identity_response = identity
                    t._advance(S.ACKNOWLEDGED,
                        bytes_written=count+t._mouse_setup_bytes+t._identity_setup_bytes)
            else:
                t._advance(S.ACKNOWLEDGED, bytes_written=count+t._mouse_setup_bytes)
            self.emit(E.TRANSACTION_COMPLETED, t)

        except BaseException as exc:
            if attempted or session.pending is not None:
                session.transport_failed()

            self._ordered_failure(t, exc)

            if not t.result.terminal:
                t._advance(
                    S.FAILED,
                    exc,
                    bytes_written=count+t._mouse_setup_bytes+t._identity_setup_bytes,
                    write_attempted=attempted,
                )
                self.emit(E.OPERATION_FAILED, t, exc)
                self.emit(E.TRANSACTION_FAILED, t, exc)

            # A local rejection before reserving or writing
            # a command does not poison an otherwise valid stream.
            if (
                attempted
                or session.state is HIDSessionState.FAULTED
                or isinstance(exc, HIDReceiveError)
                or not isinstance(exc, (ValueError, RuntimeError))
            ):
                raise

    def _reject(self, t, reason):
        t._advance(S.REJECTED, ValueError(reason))
        self.emit(E.OPERATION_REJECTED, t, reason)

    def invalidate(self, motion_only=False):
        with self.lock:
            if self._ordered_hid and not motion_only:
                self._abort_ordered_locked("Ordered HID input invalidated")
            for t in tuple(self.queue):
                if (
                    (t.dependency and t.dependency.result.state == S.REJECTED)
                    or t.op.kind == K.MOUSE_MOVE
                    or (not motion_only and t.op.priority != P.CRITICAL)
                ):
                    self.queue.remove(t)
                    self._reject(t, "Entrada invalidada")
            self.lock.notify_all()

    def stop(self):
        with self.lock:
            if self.state in (T.CONNECTED, T.CONNECTING):
                self.state = T.DISCONNECTING
                self.invalidate()

    def _common_check_running(self):
        with self.lock:
            if (self.state != T.CONNECTED or self._ordered_abort
                    or self._ordered_close_requested or not self._common_window):
                raise HIDReceiveError("managed common transaction interrupted")

    def _execute_common(self, t):
        session = self._hid_session
        count = 0
        attempted = False
        try:
            self._common_check_running()
            if (session.state is not HIDSessionState.NEGOTIATED
                    or session.pending is not None or session.token is not None
                    or session.held):
                raise HIDReceiveError("managed common requires inactive HID lease")
            if self._hid_idle_line:
                raise HIDReceiveError("partial idle stream line")
            query = t._common_query
            framer = ManagedConsoleFramer(query)
            data = query.value + self.config.command_separator
            previous = checked_clock(monotonic)
            deadline = previous + (
                COMMON_INFO_TIMEOUT if query is CommonQuery.INFO
                else COMMON_CAPTURE_TIMEOUT
            )

            def check():
                nonlocal previous
                self._common_check_running()
                if self._combined_prebegin_info and t.cancelled.is_set():
                    raise HIDReceiveError("Pre-BEGIN INFO cancelled")
                previous = checked_clock(monotonic, previous)
                if previous >= deadline:
                    raise HIDReceiveTimeout("managed common response deadline")

            self.emit(E.TRANSACTION_STARTED, t)
            while count < len(data):
                check()
                attempted = True
                n = self.transport.write(data[count:])
                if type(n) is not int or not 0 < n <= len(data) - count:
                    raise OSError("managed common write made no progress")
                count += n
                check()
            t._advance(S.TRANSMITTED, transmitted_at=monotonic(),
                       bytes_written=count, write_attempted=True)
            self.emit(E.OPERATION_TRANSMITTED, t)

            for _ in range(COMMON_MAX_READS):
                check()
                chunk = self.transport.read(COMMON_READ_SIZE)
                check()
                if type(chunk) is not bytes or len(chunk) > COMMON_READ_SIZE:
                    raise HIDReceiveError("invalid common read")
                framer.feed(chunk)
                if framer.ready and (not self._combined_prebegin_info or not chunk):
                    # Opt-in: require one empty bounded read after the complete
                    # reply. Not a proof of future stream silence.
                    reply = framer.finish()
                    check()
                    t._common_response = reply
                    # A fully framed remote capture error is distinct from a
                    # lost boundary. It is not success and is never retried.
                    if isinstance(reply, RemoteCaptureError):
                        error = RuntimeError(reply.message)
                        t._advance(S.FAILED, error)
                        self.emit(E.OPERATION_FAILED, t, error)
                        self.emit(E.TRANSACTION_FAILED, t, error)
                    else:
                        if self._combined_prebegin_info:
                            # Linearize completion against Ticket.cancel().
                            # Order: client lock, then ticket lock; cancel()
                            # takes only the latter and never calls the client.
                            with self.lock, t._prebegin_cancel_lock:
                                if (self.state != T.CONNECTED or self._ordered_abort
                                        or self._ordered_close_requested or not self._common_window
                                        or t.cancelled.is_set()):
                                    raise HIDReceiveError("Pre-BEGIN INFO interrupted")
                                self._prebegin_info_framed = True
                                t._advance(S.ACKNOWLEDGED)
                        else:
                            t._advance(S.ACKNOWLEDGED)
                        self.emit(E.TRANSACTION_COMPLETED, t)
                    return
                if not chunk:
                    sleep(min(0.001, max(0.0, deadline - previous)))
            raise HIDReceiveError("managed common receive call limit exceeded")
        except BaseException as exc:
            if self._combined_prebegin_info and not t.result.terminal:
                t._common_response = None
                with self.lock:
                    self._prebegin_info_framed = False
            session.transport_failed()
            if not t.result.terminal:
                t._advance(S.FAILED, exc, bytes_written=count,
                           write_attempted=attempted)
                self.emit(E.OPERATION_FAILED, t, exc)
                self.emit(E.TRANSACTION_FAILED, t, exc)
            # No retry or HID BEGIN after uncertainty (including stop in flight).
            raise

    def _cycle_check_locked(self, t):
        if (self.state != T.CONNECTED or self._ordered_abort
                or self._ordered_close_requested or not self._ordered_accepting
                or self._ordered_focus is not HIDFocusState.ROTATING
                or self._common_ticket is not t or self.active is not t
                or t.cancelled.is_set() or t._cycle_epoch != self._ordered_focus_epoch):
            raise HIDReceiveError("temporary HID rotation interrupted")

    def _execute_common_cycle(self, t):
        # The worker is the sole transport/session owner. The scheduler lock
        # only protects admission, model transitions and publication, never I/O.
        cycle = None
        count = 0
        attempted = False
        epoch = t._cycle_epoch
        previous = None

        def check_locked():
            nonlocal previous
            self._cycle_check_locked(t)
            previous = checked_clock(monotonic, previous)
            return previous

        def exchange(payload, timeout, feed, finish, limit, read_size, *, last=False, atomic=False):
            nonlocal count, attempted
            with self.lock:
                deadline = check_locked() + timeout

            def check():
                now = check_locked()
                if now >= deadline:
                    raise HIDReceiveTimeout("temporary HID rotation step deadline")
                return now

            data = payload + self.config.command_separator
            offset = 0
            while offset < len(data):
                with self.lock:
                    check()
                    attempted = True  # admission of this transport call
                n = self.transport.write(data[offset:])
                if type(n) is not int or not 0 < n <= len(data) - offset:
                    raise OSError("temporary HID rotation write made no progress")
                offset += n
                count += n
                if atomic and offset != len(data):
                    raise OSError("Partial mouse activation write; no retry")
                with self.lock:
                    check()
            if last:
                with self.lock:
                    now = check()
                    t._advance(S.TRANSMITTED, transmitted_at=now,
                               bytes_written=count, write_attempted=True)
                    self.emit(E.OPERATION_TRANSMITTED, t)

            for _ in range(limit):
                with self.lock:
                    check()
                chunk = self.transport.read(read_size)
                with self.lock:
                    now = check()
                    if type(chunk) is not bytes or len(chunk) > read_size:
                        raise HIDReceiveError("invalid temporary rotation read")
                    if feed(chunk):
                        value = finish()
                        check()
                        return value
                if not chunk:
                    sleep(min(0.001, max(0.0, deadline - now)))
            raise HIDReceiveError("temporary HID rotation receive call limit exceeded")

        def inter_command_wait():
            # Preserve the configured command gap without blocking the lock.
            with self.lock:
                until = check_locked() + self.config.inter_command_delay_s
            while True:
                with self.lock:
                    remaining = until - check_locked()
                    if remaining <= 0:
                        return
                sleep(min(MANAGED_SCHEDULER_WAIT, remaining))

        def hid_exchange(payload, *, last=False):
            framer = HIDResponseFramer()

            def feed(chunk):
                framer.feed(chunk)
                return framer.ready

            return exchange(payload, TEMPORARY_HID_TIMEOUT, feed,
                            framer.finish, MAX_READ_CALLS, READ_SIZE, last=last)

        def mouse_activate_exchange(token):
            framer = MouseResponseFramer()

            def feed(chunk):
                # One empty bounded read after the complete reply.
                if not chunk and framer.ready:
                    return True
                framer.feed(chunk)
                return False

            return exchange(mp.activate(token)[:-1], TEMPORARY_HID_TIMEOUT,
                            feed, framer.finish, MAX_READ_CALLS, READ_SIZE,
                            last=True, atomic=True)

        def publish_cycle():
            now = check_locked()
            result = cycle.transfer(now, epoch=epoch)
            # Publish both new producer states under the same lock.
            # Still SUSPENDED, never automatic resume.
            if self._combined_capture:
                if not t._replacement_mouse_ack:
                    raise HIDOwnershipError("Replacement mouse not acknowledged")
                self._mouse_mask = 0
                self._mouse_seq = 0
            self._ownership = result.ownership
            self._ordered_focus = HIDFocusState.SUSPENDED
            t._temporary_end_ack = cycle.end_acknowledged
            t._replacement_begin_ack = cycle.begin_acknowledged
            t._common_response = result.reply
            if isinstance(result.reply, RemoteCaptureError):
                error = RuntimeError(result.reply.message)
                t._advance(S.FAILED, error)
                self.emit(E.OPERATION_FAILED, t, error)
                self.emit(E.TRANSACTION_FAILED, t, error)
            else:
                t._advance(S.ACKNOWLEDGED)
                self.emit(E.TRANSACTION_COMPLETED, t)
            self.lock.notify_all()

        try:
            with self.lock:
                now = check_locked()
                if self._hid_idle_line:
                    raise HIDReceiveError("partial idle stream line")
                if not self._mouse_empty_locked():
                    raise HIDOwnershipError("Mouse not confirmed empty before temporary END")
                cycle = HIDCommonCycle(self._hid_session, self._ownership,
                                       t._common_query, epoch=epoch)
                payload = cycle.request_end(now, epoch=epoch)
            self.emit(E.TRANSACTION_STARTED, t)
            wire = hid_exchange(payload)
            with self.lock:
                now = check_locked()
                cycle.accept_end(wire, now, epoch=epoch)
                if self._managed_mouse:
                    self._mouse_mask = None
            inter_command_wait()
            with self.lock:
                check_locked()
                payload = cycle.request_query(epoch=epoch)

            timeout = (COMMON_INFO_TIMEOUT if t._common_query is CommonQuery.INFO
                       else COMMON_CAPTURE_TIMEOUT)
            exchange(payload, timeout,
                     lambda chunk: cycle.feed_query(chunk, epoch=epoch),
                     lambda: cycle.finish_query(epoch=epoch),
                     COMMON_MAX_READS, COMMON_READ_SIZE)
            inter_command_wait()

            with self.lock:
                now = check_locked()
                payload = cycle.request_begin(now, epoch=epoch)
            wire = hid_exchange(payload, last=not self._combined_capture)
            with self.lock:
                now = check_locked()
                cycle.accept_begin(wire, now, epoch=epoch)
                token = self._hid_session.token
                if self._identity_required:
                    require_boot(self._firmware_identity, token)
                if not self._combined_capture:
                    publish_cycle()
                    return
            if self._combined_capture:
                inter_command_wait()
                with self.lock:
                    now = check_locked()
                    self._hid_session.renewal_due(now)
                    if (not self._mouse_capable or token is None
                            or self._mouse_mask is not None
                            or self._mouse_queue or self._mouse_pending is not None):
                        raise HIDOwnershipError("Incoherent replacement mouse state")
                mouse_wire = mouse_activate_exchange(token)
                with self.lock:
                    now = check_locked()
                    self._hid_session.renewal_due(now)
                    mp.parse_activate(mouse_wire, token)
                    t._replacement_mouse_ack = True
                    publish_cycle()

        except BaseException as exc:
            with self.lock:
                if cycle is not None:
                    t._temporary_end_ack = cycle.end_acknowledged
                    t._replacement_begin_ack = cycle.begin_acknowledged
                    if cycle.phase is not CyclePhase.TRANSFERRED:
                        cycle.abort(exc)
                    else:
                        self._hid_session.transport_failed()
                else:
                    self._hid_session.transport_failed()
                self._abort_ordered_locked(exc)
                if not t.result.terminal:
                    t._advance(S.FAILED, exc, bytes_written=count,
                               write_attempted=attempted)
                    self.emit(E.OPERATION_FAILED, t, exc)
                    self.emit(E.TRANSACTION_FAILED, t, exc)
            raise

    def _execute(self, t):
        if self._managed_hid:
            if t._mouse_report is not None:
                self._execute_mouse(t)
                return
            if t.op.kind is K.MANAGED_COMMON_QUERY:
                if t._cycle_epoch is not None:
                    self._execute_common_cycle(t)
                    return
                self._execute_common(t)
                return
            self._execute_hid(t)
            return
        data = t.op.payload + self.config.command_separator
        count = 0
        try:
            if t.receiver:
                self.emit(E.TRANSACTION_STARTED, t)
            while count < len(data):
                n = self.transport.write(data[count:])
                if (
                    type(n) is not int
                    or not 0 < n <= len(data) - count
                ):
                    raise OSError("Escritura sin progreso")
                count += n
            t._advance(
                S.TRANSMITTED,
                transmitted_at=monotonic(),
                bytes_written=count,
                write_attempted=True,
            )
            self.emit(
                E.OPERATION_TRANSMITTED,
                t,
                "Sin confirmación remota" if not t.receiver else "",
            )
            if t.receiver:
                t._frame = t.receiver(self.transport)
                t._advance(S.ACKNOWLEDGED)
                self.emit(E.TRANSACTION_COMPLETED, t)
            else:
                t._advance(S.UNCONFIRMED)
        except BaseException as exc:
            t._advance(S.FAILED, exc, bytes_written=count, write_attempted=True)
            self.emit(
                E.OPERATION_FAILED,
                t,
                f"{exc} · {count}/{len(data)} bytes aceptados, resultado incierto",
            )
            if t.receiver:
                self.emit(E.TRANSACTION_FAILED, t, exc)
            raise

    def _ordered_work_pending(self):
        return (
            self._ordered_hid and self._ordered_accepting
            and self._ownership is not None
            and self._ownership.queued_count > 0
        )

    def _make_ordered_ticket(self):
        # Called by the worker under self.lock, just before admission.
        transition = self._ownership.next_transition()
        if transition is None:
            raise HIDOwnershipError("Ordered transition unavailable")
        for waiting in self._mouse_queue:
            if waiting._mouse_before > 0:
                waiting._mouse_before -= 1
        t = Ticket(
            Operation(K.HID_TRANSACTION, b"",
                      session_generation=self.generation),
            None, hid_request=(transition.operation, transition.usage),
        )
        t._ordered_transition = transition
        t._advance(S.QUEUED)
        t._advance(S.TRANSMITTING)
        return t

    def _make_internal_renewal(self):
        # Called only by the transport worker, under self.lock.
        # Internal renewal never consumes ordinary queue capacity.
        op = Operation(
            K.HID_TRANSACTION,
            b"",
            session_generation=self.generation,
        )
        t = Ticket(
            op,
            None,
            hid_request=(HIDOperation.RENEW, None),
        )
        t._advance(S.QUEUED)
        t._advance(S.TRANSMITTING)
        return t

    def _run(self):
        try:
            if self._managed_hid:
                self._hid_session = HIDSession()

            self.transport.open()
            with self.lock:
                if self.state != T.CONNECTING:
                    return
                self.state = T.CONNECTED
                self.ready.set()
                self.emit(E.TRANSPORT_CONNECTED)
            deadline = 0
            last_was_internal_renewal = False

            while True:
                internal_renewal = False

                with self.lock:
                    if self._managed_hid:
                        # Stop prevents admission of any new
                        # automatic renewal. An already admitted
                        # transaction retains its normal outcome.
                        if self.state != T.CONNECTED:
                            return

                        if self._ordered_abort:
                            raise HIDOwnershipError(self._ordered_abort)
                        if (self._common_pending_locked()
                                and self._common_ticket._cycle_epoch is not None
                                and self._common_ticket.cancelled.is_set()):
                            self._abort_ordered_locked("Temporary HID rotation cancelled")
                            raise HIDOwnershipError(self._ordered_abort)

                        now = monotonic()
                        self._ordered_progress_locked(now)
                        due = self._hid_session.renewal_due(now)
                        work = (bool(self.queue) or self._ordered_work_pending()
                                or self._mouse_work_pending())
                        delay = deadline - now

                        if due or work:
                            if delay > 0:
                                self.lock.wait(
                                    min(
                                        delay,
                                        MANAGED_SCHEDULER_WAIT,
                                    )
                                )
                                continue

                            # Renewal has bounded priority.
                            # If external work is pending, allow
                            # one external transaction after an
                            # acknowledged automatic renewal.
                            # renewal_due() above still validates
                            # the clock and lease before admission.
                            if due and (
                                not work
                                or not last_was_internal_renewal
                            ):
                                self.active = (
                                    self._make_internal_renewal()
                                )
                                internal_renewal = True
                            elif self.queue:
                                self.active = self.queue.popleft()
                                self.active._advance(S.TRANSMITTING)
                            elif self._mouse_next_ready():
                                self.active = self._make_mouse_ticket()
                            else:
                                self.active = self._make_ordered_ticket()
                        else:
                            self.active = None
                            self.lock.wait(MANAGED_SCHEDULER_WAIT)

                            # Re-evaluate the clock and queue
                            # after every condition wait.
                            if self.state != T.CONNECTED:
                                return

                            if self._ordered_abort:
                                raise HIDOwnershipError(self._ordered_abort)
                            if (self._common_pending_locked()
                                    and self._common_ticket._cycle_epoch is not None
                                    and self._common_ticket.cancelled.is_set()):
                                self._abort_ordered_locked("Temporary HID rotation cancelled")
                                raise HIDOwnershipError(self._ordered_abort)

                            now = monotonic()
                            self._ordered_progress_locked(now)
                            due = self._hid_session.renewal_due(now)

                            if (due or self.queue or self._ordered_work_pending()
                                    or self._mouse_work_pending()):
                                continue

                    else:
                        # Preserve the legacy scheduler.
                        if not self.queue:
                            if self.state != T.CONNECTED:
                                return
                            self.lock.wait(0.025)
                            if not self.queue and self.state != T.CONNECTED:
                                return
                        if self.queue:
                            delay = deadline - monotonic()
                            if delay > 0:
                                self.lock.wait(delay)
                                continue
                            self.active = self.queue.popleft()
                            self.active._advance(S.TRANSMITTING)
                        else:
                            self.active = None

                if self.active is None:
                    if self._managed_hid:
                        self._hid_idle_poll()
                    else:
                        self.transport.poll()
                    continue

                self._execute(self.active)

                if (
                    internal_renewal
                    and self.active.result.state != S.ACKNOWLEDGED
                ):
                    # Even a locally rejected automatic renewal
                    # must not produce an implicit retry loop.
                    raise RuntimeError(
                        "Automatic HID renewal not acknowledged"
                    )

                # Only completed transactions update the
                # scheduler's fairness history. An unsuccessful
                # internal renewal has already raised above.
                last_was_internal_renewal = internal_renewal

                deadline = monotonic() + self.config.inter_command_delay_s

                with self.lock:
                    if self._common_ticket is self.active:
                        self._common_ticket = None
                    self.active = None
        except BaseException as exc:  # noqa: BLE001 - boundary reports failures
            self._fault(exc)
        finally:
            if self._hid_session is not None:
                self._hid_session.disconnected()

            close_succeeded = False
            try:
                self.transport.close()
                close_succeeded = True
            except BaseException as exc:  # noqa: BLE001 - boundary reports failures
                self._fault(exc)
            with self.lock:
                self._transport_close_succeeded = close_succeeded
                self._common_ticket = None
                self._common_window = False
                self.active = None
                self._mouse_pending = None
                if self._ordered_hid:
                    self._abort_ordered_locked("Ordered HID disconnected")

                while self.queue:
                    self._reject(self.queue.popleft(), "Puerto cerrado")
                if not self.error:
                    self.state = T.DISCONNECTED
                self.ready.set()
                try:
                    self.emit(
                        E.TRANSPORT_DISCONNECTED,
                        detail=self.error or "",
                    )
                finally:
                    self.closed.set()

    def _fault(self, exc):
        with self.lock:
            if self._ordered_hid:
                self._abort_ordered_locked(exc)
            self.state = T.ERROR
            self.error = " ".join(filter(None, [self.error, str(exc) or repr(exc)]))
            self.emit(E.TRANSPORT_ERROR, detail=self.error)
