from __future__ import annotations

from collections import deque
from threading import RLock

from mac3_controller.core.errors import TransportLost

from .base import Transport


class SimulatedTransport(Transport):
    """Deterministic in-memory transport; it never claims remote execution."""

    def __init__(
        self, *, max_write_size: int | None = None, fragment=65536, delay=0
    ) -> None:
        if max_write_size is not None and max_write_size <= 0:
            raise ValueError("max_write_size must be positive")
        self._lock = RLock()
        self.fragment = fragment
        self.delay = delay
        self._open = False
        self._rx = deque[bytes]()
        self._writes: list[bytes] = []
        self._max_write_size = max_write_size
        self._fail_next_write = False
        self._fail_next_read = False

    def open(self) -> None:
        with self._lock:
            if not self._open:
                self._rx.clear()
            self._open = True

    def close(self) -> None:
        with self._lock:
            self._open = False
            self._rx.clear()

    @property
    def is_open(self) -> bool:
        with self._lock:
            return self._open

    @property
    def writes(self) -> tuple[bytes, ...]:
        with self._lock:
            return tuple(self._writes)

    def write(self, data: bytes) -> int:
        with self._lock:
            self._require_open()
            if self._fail_next_write:
                self._fail_next_write = False
                self._open = False
                raise TransportLost("injected write failure")
            accepted = data
            if self._max_write_size is not None:
                accepted = data[: self._max_write_size]
            self._writes.append(accepted)
            return len(accepted)

    def read(self, size: int = 4096) -> bytes:
        if self.delay:
            from time import sleep

            sleep(self.delay)
        size = min(size, self.fragment)
        if size <= 0:
            raise ValueError("size must be positive")
        with self._lock:
            self._require_open()
            if self._fail_next_read:
                self._fail_next_read = False
                self._open = False
                raise TransportLost("injected read failure")
            if not self._rx:
                return b""
            chunk = self._rx.popleft()
            if len(chunk) <= size:
                return chunk
            self._rx.appendleft(chunk[size:])
            return chunk[:size]

    def inject_rx(self, data: bytes, *, chunks: tuple[int, ...] | None = None) -> None:
        if not isinstance(data, bytes):
            raise TypeError("data must be bytes")
        with self._lock:
            if chunks is None:
                if data:
                    self._rx.append(data)
                return
            if any(n <= 0 for n in chunks) or sum(chunks) != len(data):
                raise ValueError("chunks must be positive and sum to data length")
            offset = 0
            for n in chunks:
                self._rx.append(data[offset : offset + n])
                offset += n

    def fail_next_write(self) -> None:
        with self._lock:
            self._fail_next_write = True

    def fail_next_read(self) -> None:
        with self._lock:
            self._fail_next_read = True

    def _require_open(self) -> None:
        if not self._open:
            raise TransportLost("transport is closed")
