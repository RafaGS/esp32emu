"""Bounded HID v1 response reception.

One externally serialized transport owner.

No writes, retries, session mutation or background threads.

The caller must establish the initial stream boundary and
must not reuse an uncertain transaction stream.

A valid response is not proof of transaction correlation.
"""

import math
import re
from time import monotonic, sleep

from .hid_protocol import parse_response


class HIDReceiveError(RuntimeError):
    """The response stream cannot be safely accepted."""


class HIDReceiveTimeout(HIDReceiveError):
    """No complete acceptable response before the deadline."""


LOG_LINE = re.compile(
    rb"(?:\x1b\[[0-9;]*m)?[IWEDV] \([0-9]+\) "
    rb"[\x20-\x7e]*(?:\x1b\[0m)?"
)

MAX_RESPONSE_BYTES = 129
MAX_LOG_BYTES = 4096
MAX_RECEIVE_BYTES = 65536
MAX_READ_CALLS = 8192
READ_SIZE = 4096


def checked_clock(clock, previous=None):
    value = clock()

    if (
        type(value) not in (int, float)
        or value < 0
        or value > 2 ** 40
        or not math.isfinite(value)
        or (previous is not None and value < previous)
    ):
        raise HIDReceiveError("invalid monotonic clock")

    return value


class HIDResponseFramer:
    """One response, with bounded diagnostic-line filtering.

    Complete trailing diagnostic lines are permitted.
    A second response or an unknown line is rejected.
    Partial trailing data is rejected at transaction completion.
    """

    def __init__(self):
        self._line = bytearray()
        self._total = 0
        self._response = None
        self._failed = False
        self._finished = False

    @property
    def ready(self):
        return (
            self._response is not None
            and not self._line
            and not self._failed
        )

    def _fail(self, reason):
        self._failed = True
        self._response = None
        self._line.clear()
        raise HIDReceiveError(reason)

    def _accept_line(self, wire):
        line = wire[:-1].removesuffix(b"\r")

        if not line:
            return

        if line.startswith(b"EMUHID"):
            if self._response is not None:
                self._fail("multiple HID responses")

            if len(wire) > MAX_RESPONSE_BYTES:
                self._fail("oversized HID response")

            try:
                parse_response(wire)
            except ValueError as exc:
                self._fail("invalid HID response: " + str(exc))

            self._response = wire
            return

        if LOG_LINE.fullmatch(line):
            return

        self._fail("unexpected response stream line")

    def feed(self, chunk):
        if self._failed or self._finished:
            raise HIDReceiveError("framer no longer usable")

        if type(chunk) is not bytes:
            self._fail("invalid transport read result")

        self._total += len(chunk)

        if self._total > MAX_RECEIVE_BYTES:
            self._fail("receive byte limit exceeded")

        for byte in chunk:
            self._line.append(byte)

            if len(self._line) > MAX_LOG_BYTES:
                self._fail("receive line limit exceeded")

            if byte == 10:
                wire = bytes(self._line)
                self._line.clear()
                self._accept_line(wire)

    def finish(self):
        if self._failed or self._finished:
            raise HIDReceiveError("framer no longer usable")

        if not self.ready:
            self._fail("incomplete response stream")

        self._finished = True
        return self._response


def receive_hid_response(
    transport,
    *,
    timeout=2.0,
    clock=monotonic,
    idle=sleep,
):
    """Return one validated raw HID response including LF.

    The deadline is checked before and after each read.
    The transport must itself provide bounded read calls.

    No automatic retry is performed.
    """

    if (
        type(timeout) not in (int, float)
        or not 0 < timeout <= 10
        or not math.isfinite(timeout)
    ):
        raise ValueError("invalid HID receive timeout")

    previous = checked_clock(clock)
    deadline = previous + timeout
    framer = HIDResponseFramer()

    for _ in range(MAX_READ_CALLS):
        previous = checked_clock(clock, previous)

        if previous >= deadline:
            raise HIDReceiveTimeout("HID response deadline")

        chunk = transport.read(READ_SIZE)

        previous = checked_clock(clock, previous)

        if previous >= deadline:
            raise HIDReceiveTimeout("HID response deadline")

        if type(chunk) is not bytes or len(chunk) > READ_SIZE:
            raise HIDReceiveError("invalid transport read result")

        framer.feed(chunk)

        if framer.ready:
            return framer.finish()

        if not chunk:
            idle(min(0.001, deadline - previous))

    raise HIDReceiveError("receive call limit exceeded")
