import serial
from typing import Callable

from .base import Transport


class PySerialTransport(Transport):
    def __init__(self, path, config, *, preflight: Callable[[], None] | None = None):
        p = serial.Serial(
            port=None,
            baudrate=config.baudrate,
            timeout=config.read_timeout_s,
            write_timeout=config.write_timeout_s,
            exclusive=True,
        )
        p.port = path
        p.dtr = config.dtr
        p.rts = config.rts
        self.port = p
        self.preflight = preflight

    def open(self):
        if self.preflight is not None:
            self.preflight()
        self.port.open()
        # Require a quiet boundary before admitting the first request.
        for _ in range(10):
            if not self.port.read(65536):
                return
        raise OSError("Flujo residual activo")

    @property
    def is_open(self):
        return self.port.is_open

    def close(self):
        self.port.close()

    def poll(self):
        from select import select

        if select([self.port], [], [], 0)[0]:
            return self.read(max(1, min(4096, self.port.in_waiting)))
        return b""

    def read(self, size=4096):
        return self.port.read(size)

    def write(self, data):
        return self.port.write(data)
