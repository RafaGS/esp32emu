import os
from collections.abc import Mapping
from types import MappingProxyType
from typing import Protocol

from .core.models import (
    DEFAULT_MAC3_USB_NATIVE,
    DEFAULT_MAC3_USB_UART,
    MachineCapabilities,
    TransportConfig,
)


class MachineProfile(Protocol):
    machine_id: str
    name: str
    version: str
    capabilities: MachineCapabilities
    layout: tuple
    keys: Mapping[str, int]
    modifiers: Mapping[str, str]
    locks: frozenset[str]

    def config(self, path: str) -> TransportConfig: ...
    def key(self, name, down=None) -> bytes: ...
    def text(self, text) -> bytes: ...
    def mouse(self, x, y, button) -> bytes: ...
    def capture(self) -> tuple: ...


# Backward-compatible public imports; implementation lives in its own module.
from .mac3_profile import CODES, Mac3Profile
