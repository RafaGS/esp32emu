import base64
import re
from dataclasses import dataclass, field
from threading import Event
from time import monotonic, sleep

from .core.errors import CaptureInvalid, CaptureTimeout
from .core.models import ImageFrame

END = re.compile(rb"(?m)^EMUSCREEN END\r?\n")


@dataclass(frozen=True)
class ScreenCapture:
    machine_id: str = "mac3"
    max_width: int = 1280
    max_height: int = 1280
    max_bytes: int = 32 * 1024 * 1024
    timeout: float = 180
    closing: Event = field(default_factory=Event, compare=False)

    def __call__(self, transport):
        deadline = monotonic() + self.timeout
        data = bytearray()
        while monotonic() < deadline:
            if self.closing.is_set():
                deadline = min(deadline, monotonic() + 3)
            start = max(0, len(data) - 16)
            chunk = transport.read(65536)
            if monotonic() > deadline:
                break
            if not chunk:
                sleep(0.001)
                continue
            data.extend(chunk)
            if len(data) > self.max_bytes:
                raise CaptureInvalid("Límite de recepción")
            if END.search(data, start):
                return self.decode(data)
            if b"EMUSCREEN ERROR" in data[start:]:
                raise CaptureInvalid("Error de captura remoto")
        raise CaptureTimeout()

    def decode(self, data):
        if len(data) > self.max_bytes:
            raise CaptureInvalid("Límite de recepción")
        expected = None
        w = h = repeat = 0
        raw = bytearray()
        pos = 0
        while pos < len(data):
            end = data.find(b"\n", pos)
            if end < 0 or end - pos > 4096:
                raise CaptureInvalid("Línea incompleta o excesiva")
            line = bytes(data[pos:end]).removesuffix(b"\r")
            pos = end + 1
            if not line:
                continue
            if line == b"EMUSCREEN END":
                if expected is None or len(raw) != expected:
                    raise CaptureInvalid("Longitud incorrecta")
                if b"EMUSCREEN" in data[pos:]:
                    raise CaptureInvalid("Volcado adicional")
                return self.convert(w, h, repeat, raw)
            if line.startswith(b"EMUSCREEN"):
                match = re.fullmatch(
                    rb"EMUSCREEN ([0-9]{1,6}) ([0-9]{1,6}) ([0-9]{1,6})", line
                )
                if expected is not None or not match:
                    raise CaptureInvalid("Cabecera inválida")
                w, h, repeat = map(int, match.groups())
                if (
                    min(w, h, repeat) < 1
                    or w > self.max_width
                    or h * repeat > self.max_height
                ):
                    raise CaptureInvalid("Dimensiones inválidas")
                expected = 2 * w * h
                continue
            if expected is None or re.match(
                rb"(?:\x1b\[[0-9;]*m)?[IWEDV] \(\d+\) ", line
            ):
                continue
            if len(line) > 128:
                raise CaptureInvalid("Bloque excesivo")
            try:
                block = base64.b64decode(line, validate=True)
            except ValueError as exc:
                raise CaptureInvalid("Base64 inválido") from exc
            if base64.b64encode(block) != line or len(block) != min(
                96, expected - len(raw)
            ):
                raise CaptureInvalid("Bloque incorrecto")
            raw.extend(block)
        raise CaptureInvalid("Falta terminador")

    def convert(self, w, h, repeat, raw):
        rgb = bytearray()
        for y in range(h):
            row = bytearray()
            for i in range(y * w * 2, (y + 1) * w * 2, 2):
                hi, lo = raw[i], raw[i + 1]
                r, g, b = hi >> 3, ((hi & 7) << 3) | (lo >> 5), lo & 31
                row.extend((r * 8 + (r >> 2), g * 4 + (g >> 4), b * 8 + (b >> 2)))
            rgb.extend(row * repeat)
        return ImageFrame(w, h * repeat, bytes(rgb), machine_id=self.machine_id)
