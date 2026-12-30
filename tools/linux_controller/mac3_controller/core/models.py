from __future__ import annotations

from dataclasses import dataclass, field
from enum import Enum, auto
from time import monotonic
from typing import Final
from uuid import uuid4


class TransportState(Enum):
    DISCONNECTED = auto()
    CONNECTING = auto()
    CONNECTED = auto()
    DISCONNECTING = auto()
    ERROR = auto()


class DeviceState(Enum):
    UNKNOWN = auto()
    AVAILABLE = auto()
    UNAVAILABLE = auto()
    UNCONFIRMED = auto()


class OperationState(Enum):
    CREATED = auto()
    QUEUED = auto()
    TRANSMITTING = auto()
    TRANSMITTED = auto()
    ACKNOWLEDGED = auto()
    UNCONFIRMED = auto()
    FAILED = auto()
    REJECTED = auto()


class OperationPriority(Enum):
    CRITICAL = 0
    NORMAL = 10
    EXCLUSIVE = 20


class OperationKind(Enum):
    KEY_DOWN = auto()
    KEY_UP = auto()
    KEY_TAP = auto()
    TEXT = auto()
    MOUSE_MOVE = auto()
    MOUSE_POSITION = auto()
    MOUSE_BUTTON = auto()
    CAPTURE = auto()
    RAW = auto()
    HID_TRANSACTION = auto()
    MANAGED_COMMON_QUERY = auto()


@dataclass(frozen=True, slots=True)
class TransportConfig:
    baudrate: int
    dtr: bool
    rts: bool
    read_timeout_s: float = 0.2
    write_timeout_s: float = 2.0
    command_separator: bytes = b"\n"
    inter_command_delay_s: float = 0.1

    def __post_init__(self) -> None:
        if self.baudrate <= 0:
            raise ValueError("baudrate must be positive")
        if self.read_timeout_s <= 0 or self.write_timeout_s <= 0:
            raise ValueError("timeouts must be positive")
        if self.inter_command_delay_s < 0:
            raise ValueError("inter_command_delay_s cannot be negative")
        if type(self.command_separator) is not bytes or self.command_separator not in (
            b"\n",
            b"\r\n",
        ):
            raise ValueError("expected LF or CRLF")


@dataclass(frozen=True, slots=True)
class Operation:
    kind: OperationKind
    payload: bytes
    priority: OperationPriority = OperationPriority.NORMAL
    session_generation: int = 0
    operation_id: str = field(default_factory=lambda: str(uuid4()))
    created_at: float = field(default_factory=monotonic)

    def __post_init__(self) -> None:
        if not self.operation_id:
            raise ValueError("operation_id cannot be empty")
        if self.session_generation < 0:
            raise ValueError("session_generation cannot be negative")
        if not isinstance(self.payload, bytes):
            raise TypeError("payload must be bytes")


@dataclass(frozen=True, slots=True)
class OperationResult:
    operation_id: str
    state: OperationState
    error_code: str | None = None
    detail: str | None = None
    transmitted_at: float | None = None
    completed_at: float = field(default_factory=monotonic)

    bytes_written: int = 0
    write_attempted: bool = False

    @property
    def terminal(self) -> bool:
        return self.state in {
            OperationState.ACKNOWLEDGED,
            OperationState.UNCONFIRMED,
            OperationState.FAILED,
            OperationState.REJECTED,
        }


@dataclass(frozen=True, slots=True)
class ImageFrame:
    width: int
    height: int
    pixels: bytes
    pixel_format: str = "RGB888"
    timestamp: float = field(default_factory=monotonic)
    machine_id: str = "unknown"

    def __post_init__(self) -> None:
        if self.width <= 0 or self.height <= 0:
            raise ValueError("image dimensions must be positive")
        if self.pixel_format != "RGB888":
            raise ValueError("ImageFrame currently accepts RGB888 only")
        if type(self.pixels) is not bytes:
            raise TypeError("immutable pixels required")
        expected = self.width * self.height * 3
        if len(self.pixels) != expected:
            raise ValueError(
                f"RGB888 buffer length must be {expected}, got {len(self.pixels)}"
            )


@dataclass(frozen=True, slots=True)
class MachineCapabilities:
    keyboard: bool = False
    mouse_relative: bool = False
    mouse_absolute: bool = False
    screen_capture: bool = False
    text_input: bool = False
    capability_notes: tuple[str, ...] = ()


DEFAULT_MAC3_USB_NATIVE: Final[TransportConfig] = TransportConfig(
    baudrate=115200, dtr=True, rts=False
)
DEFAULT_MAC3_USB_UART: Final[TransportConfig] = TransportConfig(
    baudrate=921600, dtr=False, rts=False
)
