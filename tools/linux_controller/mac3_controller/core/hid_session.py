"""Transport-independent ESP32EMU HID v1 session state.

Single externally serialized owner.

No transport I/O, threads, automatic retries or GUI calls.

A returned command is reserved as the only outstanding
transaction. The caller must complete it or report failure.

Confirmed keys represent firmware acknowledgements,
not proof of guest operating system delivery.

FAULTED is terminal for this object. Creating a replacement
requires external transport recovery and synchronization.

The caller must establish response correlation. HID v1
does not identify individual OK responses, so this class
cannot distinguish a stale OK from a current one.
"""

from enum import Enum
import math

from .hid_protocol import (
    HIDErrorCode,
    HIDMode,
    HIDOperation,
    HIDResponseKind,
    MAX_HELD,
    LEASE_SECONDS,
    encode_command,
    parse_response,
    validate_response,
)


RENEW_INTERVAL = 1.0
MAX_MONOTONIC_SECONDS = 2 ** 40


class HIDSessionError(RuntimeError):
    """Invalid local session operation."""


class HIDSessionState(str, Enum):
    DISCONNECTED = "DISCONNECTED"
    NEGOTIATED = "NEGOTIATED"
    DISABLED = "DISABLED"
    ACTIVE = "ACTIVE"
    FAULTED = "FAULTED"


class HIDSession:
    """Single-owner, explicitly completed transaction machine."""

    def __init__(self):
        self._state = HIDSessionState.DISCONNECTED
        self._token = None
        self._held = set()
        self._pending = None
        self._sent_at = None
        self._activity = None
        self._last_now = None
        self._fault = None
        self._last_token = None

    @property
    def state(self):
        return self._state

    @property
    def token(self):
        return self._token

    @property
    def held(self):
        return frozenset(self._held)

    @property
    def pending(self):
        return self._pending

    @property
    def fault(self):
        return self._fault

    def _clear_session(self):
        self._token = None
        self._held.clear()
        self._activity = None

    def _clear_pending(self):
        self._pending = None
        self._sent_at = None

    def _fail(self, reason):
        if self._state is HIDSessionState.FAULTED:
            return

        self._clear_session()
        self._clear_pending()
        self._fault = reason
        self._state = HIDSessionState.FAULTED

    def _clock(self, now):
        if self._state is HIDSessionState.FAULTED:
            raise HIDSessionError("session faulted")

        if (
            type(now) not in (int, float)
            or now < 0
            or now > MAX_MONOTONIC_SECONDS
            or not math.isfinite(now)
            or (
                self._last_now is not None
                and now < self._last_now
            )
        ):
            self._fail("CLOCK_ERROR")
            raise HIDSessionError("invalid monotonic clock")

        self._last_now = now
        return now

    def _check_expiry(self, now):
        if (
            self._state is HIDSessionState.ACTIVE
            and self._activity is not None
            and now - self._activity >= LEASE_SECONDS
        ):
            self._fail("LOCAL_LEASE_EXPIRED")
            raise HIDSessionError("local lease expired")

    def _require_idle(self):
        if self._pending is not None:
            raise HIDSessionError("transaction pending")

        if self._state is HIDSessionState.FAULTED:
            raise HIDSessionError("session faulted")

    def request(self, operation, now, *, usage=None):
        """Reserve one command; caller performs transport I/O."""

        self._require_idle()
        now = self._clock(now)
        self._check_expiry(now)

        if not isinstance(operation, HIDOperation):
            raise HIDSessionError("invalid operation")

        if operation is HIDOperation.CAPABILITIES:
            required = HIDSessionState.DISCONNECTED
        elif operation is HIDOperation.BEGIN:
            required = HIDSessionState.NEGOTIATED
        else:
            required = HIDSessionState.ACTIVE

        if self._state is not required:
            raise HIDSessionError("operation not allowed")

        token = (
            self._token
            if required is HIDSessionState.ACTIVE
            else None
        )

        wire = encode_command(
            operation,
            token=token,
            usage=usage,
        )

        if (
            operation is HIDOperation.DOWN
            and usage not in self._held
            and len(self._held) >= MAX_HELD
        ):
            raise HIDSessionError("local key limit")

        self._pending = (operation, usage)
        self._sent_at = now

        return wire

    def request_payload(self, operation, now, *, usage=None):
        """Reserve one command without its LF terminator.

        The caller owns framing and must append exactly
        one supported line separator.
        """
        wire = self.request(operation, now, usage=usage)
        return wire[:-1]

    def renewal_due(self, now):
        """Return scheduling hint; never sends a command."""

        now = self._clock(now)
        self._check_expiry(now)

        return (
            self._state is HIDSessionState.ACTIVE
            and self._pending is None
            and self._activity is not None
            and now - self._activity >= RENEW_INTERVAL
        )

    def complete(self, wire, now):
        """Complete the reserved transaction with one response."""

        if self._pending is None:
            self._fail("UNEXPECTED_RESPONSE")
            raise HIDSessionError("no pending transaction")

        now = self._clock(now)
        self._check_expiry(now)

        operation, usage = self._pending
        sent_at = self._sent_at

        try:
            response = parse_response(wire)
            validate_response(operation, response)
        except Exception:
            self._fail("PROTOCOL_ERROR")
            raise

        self._clear_pending()

        if response.kind is HIDResponseKind.ERROR:
            # Conservative initial policy:
            # only admission BUSY/NOT_READY/BLOCKED permits
            # another explicit BEGIN attempt.
            if (
                operation is HIDOperation.BEGIN
                and response.error in (
                    HIDErrorCode.BUSY,
                    HIDErrorCode.NOT_READY,
                    HIDErrorCode.BLOCKED,
                )
            ):
                return response

            self._fail(response.error.value)
            return response

        if operation is HIDOperation.CAPABILITIES:
            self._state = (
                HIDSessionState.NEGOTIATED
                if response.mode is HIDMode.MANAGED
                else HIDSessionState.DISABLED
            )

        elif operation is HIDOperation.BEGIN:
            if now - sent_at >= LEASE_SECONDS:
                self._fail("BEGIN_RESPONSE_TOO_LATE")
                raise HIDSessionError("late BEGIN response")

            token = response.token

            if self._last_token is not None:
                if token.boot_id != self._last_token.boot_id:
                    self._fail("BOOT_ID_CHANGED")
                    raise HIDSessionError("boot identity changed")

                if token.session_id <= self._last_token.session_id:
                    self._fail("NON_MONOTONIC_SESSION")
                    raise HIDSessionError(
                        "session identity did not advance"
                    )

            self._last_token = token
            self._token = token
            self._activity = sent_at
            self._state = HIDSessionState.ACTIVE

        elif operation is HIDOperation.END:
            self._clear_session()
            self._state = HIDSessionState.NEGOTIATED

        else:
            if operation is HIDOperation.DOWN:
                self._held.add(usage)
            elif operation is HIDOperation.UP:
                self._held.discard(usage)
            elif operation is HIDOperation.RELEASE:
                self._held.clear()

            # Conservative lease estimate:
            # only BEGIN and explicit RENEW extend the
            # local deadline, using request start time.
            if operation is HIDOperation.RENEW:
                self._activity = sent_at

        return response

    def transport_failed(self):
        """Outcome may be uncertain; never retry implicitly."""
        self._fail("TRANSPORT_UNCERTAIN")

    def disconnected(self):
        """Invalidate local state without claiming remote release."""
        self._fail("DISCONNECTED")
