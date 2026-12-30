"""Pure framing for the audited managed console common commands.

No transport access, no scheduling, no HID lease manipulation.
Only the owner of the stream may use a framer for one solicited reply.
Successful finish proves the supplied bytes, not future stream quiescence.
"""
from __future__ import annotations

import base64
import binascii
import re
from dataclasses import dataclass
from enum import Enum

from .hid_receiver import LOG_LINE, MAX_LOG_BYTES, HIDReceiveError

DUMP_ROWS = 12  # LC.7.4-E1 console.c:250
MAX_GEOMETRY = 2048
MAX_WIRE_BYTES = 16 * 1024 * 1024
MAX_DIAGNOSTIC_BYTES = 65536
MAX_FEED = 65536
INFO = re.compile(
    rb"EMUINFO ([!-~]+) (setup|running|paused|halted|stopped|failed)"
    rb" mode ([0-9]{1,6})x([0-9]{1,6}) ([0-9]{1,6}) Hz"
    rb" signature ([0-9a-f]{8}) ([ -~]*)"
)
HEADER = re.compile(rb"EMUSCREEN ([0-9]{1,6}) ([0-9]{1,6}) ([0-9]{1,6})")
CAPTURE_ERRORS = frozenset({
    b"EMUSCREEN ERROR", b"EMUSCREEN ERROR no LCD",
    b"EMUSCREEN ERROR invalid geometry", b"EMUSCREEN ERROR presenter busy",
    b"EMUERROR machine not running",
})


class CommonQuery(Enum):
    INFO = b"i"
    MACHINE_SCREEN = b"s"
    LCD_SCREEN = b"L"


@dataclass(frozen=True)
class InfoReply:
    machine: str
    state: str
    width: int
    height: int
    hz: int
    signature: int
    detail: str


@dataclass(frozen=True)
class ScreenReply:
    width: int
    height: int
    repeat: int
    rgb565_be: bytes


@dataclass(frozen=True)
class RemoteCaptureError:
    message: str


class ManagedConsoleFramer:
    def __init__(self, query: CommonQuery):
        if not isinstance(query, CommonQuery):
            raise ValueError("explicit managed common query required")
        self.query = query
        self._line = bytearray()
        self._wire = self._diagnostics = 0
        self._reply = None
        self._geometry = None
        self._raw = bytearray()
        self._failed = self._finished = False

    @property
    def ready(self):
        return (not self._failed and not self._finished
                and self._reply is not None and not self._line)

    def _fail(self, reason):
        self._failed = True
        self._line.clear()
        self._raw.clear()
        self._reply = None
        raise HIDReceiveError(reason)

    def _diagnostic(self, line):
        if line and not LOG_LINE.fullmatch(line):
            return False
        self._diagnostics += len(line) + 2
        if self._diagnostics > MAX_DIAGNOSTIC_BYTES:
            self._fail("diagnostic budget exceeded")
        return True

    def _accept(self, wire):
        line = wire.removesuffix(b"\r")
        if self._reply is not None:
            if not self._diagnostic(line):
                self._fail("unexpected trailing data")
            return
        if self._geometry is None:
            if self._diagnostic(line):
                return
            if self.query is CommonQuery.INFO:
                m = INFO.fullmatch(line)
                if not m:
                    self._fail("invalid information reply")
                machine, state, w, h, hz, sig, detail = m.groups()
                self._reply = InfoReply(machine.decode("ascii"), state.decode("ascii"),
                                        int(w), int(h), int(hz), int(sig, 16),
                                        detail.decode("ascii"))
                return
            if line in CAPTURE_ERRORS:
                self._reply = RemoteCaptureError(line.decode("ascii"))
                return
            m = HEADER.fullmatch(line)
            if not m:
                self._fail("invalid capture header")
            w, h, repeat = map(int, m.groups())
            if not (1 <= w <= MAX_GEOMETRY and 1 <= h <= MAX_GEOMETRY
                    and 1 <= repeat and h * repeat <= MAX_GEOMETRY):
                self._fail("capture geometry out of bounds")
            if self.query is CommonQuery.LCD_SCREEN and repeat != 1:
                self._fail("LCD capture has invalid repeat")
            self._geometry = w, h, repeat
            return
        w, h, repeat = self._geometry
        expected = 2 * w * h
        offset = len(self._raw)
        if line == b"EMUSCREEN END":
            if offset != expected:
                self._fail("short capture")
            self._reply = ScreenReply(w, h, repeat, bytes(self._raw))
            self._raw.clear()
            return
        if offset >= expected or not line or len(line) > 128:
            self._fail("unexpected capture payload")
        # Firmware restarts base64 independently for each group of DUMP_ROWS.
        group_size = 2 * w * DUMP_ROWS
        group_offset = offset % group_size
        block_size = min(96, expected - offset, group_size - group_offset)
        try:
            block = base64.b64decode(line, validate=True)
        except (ValueError, binascii.Error):
            self._fail("invalid base64")
        if len(block) != block_size or base64.b64encode(block) != line:
            self._fail("invalid capture block boundary")
        self._raw.extend(block)

    def feed(self, chunk):
        if self._failed or self._finished:
            raise HIDReceiveError("framer no longer usable")
        if type(chunk) is not bytes or len(chunk) > MAX_FEED:
            self._fail("invalid feed")
        self._wire += len(chunk)
        if self._wire > MAX_WIRE_BYTES:
            self._fail("receive byte budget exceeded")
        pieces = chunk.split(b"\n")
        for piece in pieces[:-1]:
            if len(self._line) + len(piece) + 1 > MAX_LOG_BYTES:
                self._fail("line limit exceeded")
            self._line.extend(piece)
            self._accept(bytes(self._line))
            self._line.clear()
        if len(self._line) + len(pieces[-1]) >= MAX_LOG_BYTES:
            self._fail("line limit exceeded")
        self._line.extend(pieces[-1])

    def finish(self):
        if not self.ready:
            self._fail("incomplete or unavailable response")
        self._finished = True
        return self._reply
