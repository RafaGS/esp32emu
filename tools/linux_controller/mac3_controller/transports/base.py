from __future__ import annotations

from abc import ABC, abstractmethod


class Transport(ABC):
    @abstractmethod
    def open(self) -> None: ...

    @abstractmethod
    def close(self) -> None: ...

    @abstractmethod
    def write(self, data: bytes) -> int: ...

    @abstractmethod
    def read(self, size: int = 4096) -> bytes: ...

    def poll(self):
        """Check idle transport health and consume unsolicited bytes."""
        return self.read(4096)

    @property
    @abstractmethod
    def is_open(self) -> bool: ...
