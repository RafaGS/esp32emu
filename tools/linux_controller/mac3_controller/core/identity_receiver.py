"""Bounded identity response framing. No I/O or admission authority."""
from .firmware_identity import parse_reply, query
from .hid_receiver import HIDReceiveError, LOG_LINE, MAX_LOG_BYTES, MAX_RECEIVE_BYTES, READ_SIZE

class IdentityResponseFramer:
    def __init__(self, nonce):
        query(nonce)  # validate the expected nonce even before reception
        self.nonce = nonce
        self._line = bytearray()
        self._total = 0
        self._reply = None
        self._failed = self._finished = False

    @property
    def ready(self):
        return (not self._failed and not self._finished
                and self._reply is not None and not self._line)

    def _fail(self, reason):
        self._failed = True
        self._reply = None
        self._line.clear()
        raise HIDReceiveError(reason)

    def feed(self, chunk):
        if self._failed or self._finished:
            self._fail("identity framer no longer usable")
        if type(chunk) is not bytes or len(chunk) > READ_SIZE:
            self._fail("invalid identity read")
        self._total += len(chunk)
        if self._total > MAX_RECEIVE_BYTES:
            self._fail("identity receive byte budget exceeded")
        pieces = chunk.split(b"\n")
        for piece in pieces[:-1]:
            if len(self._line) + len(piece) + 1 > MAX_LOG_BYTES:
                self._fail("identity line limit exceeded")
            self._line.extend(piece)
            line = bytes(self._line)
            self._line.clear()
            diagnostic = line.removesuffix(b"\r")
            if not diagnostic or LOG_LINE.fullmatch(diagnostic):
                continue
            if self._reply is not None:
                self._fail("unexpected trailing identity data")
            try:
                self._reply = parse_reply(line + b"\n", self.nonce)
            except ValueError as exc:
                self._fail(str(exc))
        if len(self._line) + len(pieces[-1]) >= MAX_LOG_BYTES:
            self._fail("identity line limit exceeded")
        self._line.extend(pieces[-1])

    def finish(self):
        if not self.ready:
            self._fail("incomplete identity response")
        self._finished = True
        return self._reply
