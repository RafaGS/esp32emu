import base64

from .transports.simulated import SimulatedTransport


def dump(w=320, h=200, repeat=1):
    raw = bytearray()
    for y in range(h):
        for x in range(w):
            color = (
                ((x * 31 // w) << 11)
                | ((y * 63 // h) << 5)
                | ((x // 24 + y // 24) % 2 * 31)
            )
            raw.extend(color.to_bytes(2, "big"))
    lines = [f"EMUSCREEN {w} {h} {repeat}".encode()]
    lines.extend(base64.b64encode(raw[i : i + 96]) for i in range(0, len(raw), 96))
    return b"\n".join([*lines, b"EMUSCREEN END", b""])


class Mac3Simulator(SimulatedTransport):
    def __init__(self, response=None, **options):
        super().__init__(**options)
        self.response = dump() if response is None else response

    def open(self):
        super().open()
        self.buffer = b""

    def write(self, data):
        n = super().write(data)
        self.buffer += data[:n]
        while b"\n" in self.buffer:
            line, self.buffer = self.buffer.split(b"\n", 1)
            if line.rstrip(b"\r") == b"s":
                self.inject_rx(self.response)
        return n
