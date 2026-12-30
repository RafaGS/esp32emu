"""Bounded EMUMOUSE response framing, used only by the owning worker."""
from time import monotonic,sleep
from .hid_receiver import (HIDResponseFramer,HIDReceiveError,HIDReceiveTimeout,
    LOG_LINE,MAX_RESPONSE_BYTES,MAX_READ_CALLS,READ_SIZE,checked_clock)

class MouseResponseFramer(HIDResponseFramer):
    def _accept_line(self,wire):
        line=wire[:-1].removesuffix(b"\r")
        if not line or LOG_LINE.fullmatch(line):return
        if not (line.startswith(b"EMUMOUSE ") or line==b"EMUHID ERROR INVALID"):
            self._fail("unexpected mouse response")
        if self._response is not None or len(wire)>MAX_RESPONSE_BYTES:
            self._fail("multiple or oversized mouse responses")
        self._response=wire

def receive_mouse_response(transport,*,timeout=2.0,clock=monotonic,idle=sleep):
    if type(timeout) not in (int,float) or not 0<timeout<=10:
        raise ValueError("invalid timeout")
    now=checked_clock(clock);deadline=now+timeout
    f=MouseResponseFramer()
    for _ in range(MAX_READ_CALLS):
        now=checked_clock(clock,now)
        if now>=deadline:raise HIDReceiveTimeout("mouse response deadline")
        chunk=transport.read(READ_SIZE)
        now=checked_clock(clock,now)
        if now>=deadline:raise HIDReceiveTimeout("mouse response deadline")
        if type(chunk) is not bytes or len(chunk)>READ_SIZE:
            raise HIDReceiveError("invalid mouse read")
        # Require one empty bounded read after a complete response; reject
        # duplicates and partial trailing data. Not a proof of future silence.
        if not chunk and f.ready:return f.finish()
        f.feed(chunk)
        if not chunk:idle(min(.001,deadline-now))
    raise HIDReceiveError("mouse response read limit")
