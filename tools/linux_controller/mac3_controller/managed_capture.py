"""Presentation ticket and RGB565 conversion for managed captures.

The controlling thread owns ticket publication. Cancel hides the view;
it never cancels the worker's temporary lease rotation. The worker's
terminal result and its acknowledgement facts remain independently visible.
"""
from threading import Event
from uuid import uuid4

from .core.managed_console_receiver import CommonQuery, InfoReply, ScreenReply, MAX_GEOMETRY
from .core.models import ImageFrame, OperationResult, OperationState as S


_RED = bytes((n >> 3) * 8 + (n >> 5) for n in range(256))
_BLUE = bytes((n & 31) * 8 + ((n & 31) >> 2) for n in range(256))


def screen_reply_to_frame(reply, machine_id):
    if not isinstance(reply, ScreenReply):
        raise ValueError("Respuesta de captura HID inválida")
    w, h, repeat = reply.width, reply.height, reply.repeat
    if (any(type(n) is not int for n in (w,h,repeat))
            or not 1 <= w <= MAX_GEOMETRY
            or not 1 <= h <= MAX_GEOMETRY
            or repeat < 1 or h * repeat > MAX_GEOMETRY
            or type(reply.rgb565_be) is not bytes
            or len(reply.rgb565_be) != 2*w*h):
        raise ValueError("Geometría o longitud de captura HID inválida")
    hi = reply.rgb565_be[::2]
    lo = reply.rgb565_be[1::2]
    rgb = bytearray(3*w*h)
    rgb[0::3] = hi.translate(_RED)
    rgb[2::3] = lo.translate(_BLUE)
    rgb[1::3] = bytes(g*4+(g>>4)
                     for g in (((a&7)<<3)|(b>>5) for a,b in zip(hi,lo)))
    if repeat == 1:
        pixels = bytes(rgb)
    else:
        stride = 3*w
        pixels = b"".join(bytes(rgb[i:i+stride])*repeat
                          for i in range(0,len(rgb),stride))
    return ImageFrame(w,h*repeat,pixels,machine_id=machine_id)


class ManagedCaptureTicket:
    """One local capture intent, including the pre-wire suspension barrier."""

    def __init__(self, query, epoch, admission_deadline):
        self.query = query
        self.epoch = epoch
        self.admission_deadline = admission_deadline
        self.done = Event()
        self.cancelled = Event()
        self._result = OperationResult(str(uuid4()), S.QUEUED)
        self._frame = None
        self._info = None
        self._worker = None
        self._abandoned = None

    @property
    def result(self):
        return self._result

    @property
    def frame(self):
        return self._frame if self.done.is_set() and not self.cancelled.is_set() else None

    @property
    def info(self):
        return self._info if self.done.is_set() and not self.cancelled.is_set() else None

    @property
    def worker_result(self):
        return None if self._worker is None else self._worker.result

    @property
    def temporary_end_acknowledged(self):
        return bool(self._worker and self._worker.temporary_end_acknowledged)

    @property
    def replacement_begin_acknowledged(self):
        return bool(self._worker and self._worker.replacement_begin_acknowledged)

    def cancel(self):
        self.cancelled.set()

    def abandon(self, reason):
        if self._abandoned is None:
            self._abandoned = str(reason) or "Captura HID interrumpida"
        self.cancel()

    def finish(self, *, frame=None, info=None, reason=None):
        if self.done.is_set():
            raise RuntimeError("captura HID ya finalizada")
        if reason is None:
            if self.query is CommonQuery.INFO:
                if not isinstance(info, InfoReply) or frame is not None:
                    raise ValueError("Información HID inválida")
            elif info is not None:
                raise ValueError("Información inesperada en captura HID")
        result = self.worker_result
        self._frame = frame if reason is None else None
        self._info = info if reason is None else None
        self._result = OperationResult(
            self._result.operation_id, S.ACKNOWLEDGED if reason is None else S.FAILED,
            error_code=None if reason is None else ("MANAGED_INFO_FAILED"
                if self.query is CommonQuery.INFO else "MANAGED_CAPTURE_FAILED"),
            detail=None if reason is None else str(reason),
            transmitted_at=result.transmitted_at if result else None,
            bytes_written=result.bytes_written if result else 0,
            write_attempted=result.write_attempted if result else False,
        )
        self.done.set()
