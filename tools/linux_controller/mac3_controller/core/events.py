from __future__ import annotations

from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from enum import Enum, auto
from threading import RLock
from time import monotonic
from types import MappingProxyType
from uuid import uuid4


def freeze(value):
    if isinstance(value, Mapping):
        if not all(type(k) is str for k in value):
            raise TypeError("event keys")
        return MappingProxyType({k: freeze(v) for k, v in value.items()})
    if isinstance(value, (list, tuple)):
        return tuple(map(freeze, value))
    if type(value) in (str, int, float, bool, bytes, type(None)):
        return value
    raise TypeError("unsupported event value")


class EventType(Enum):
    TRANSPORT_CONNECTED = auto()
    TRANSPORT_DISCONNECTED = auto()
    TRANSPORT_ERROR = auto()
    OPERATION_QUEUED = auto()
    OPERATION_TRANSMITTED = auto()
    OPERATION_FAILED = auto()
    OPERATION_REJECTED = auto()
    QUEUE_SATURATED = auto()
    TRANSACTION_STARTED = auto()
    TRANSACTION_COMPLETED = auto()
    TRANSACTION_FAILED = auto()


@dataclass(frozen=True, slots=True)
class ControllerEvent:
    event_type: EventType
    data: Mapping[str, object] = field(default_factory=dict)
    event_id: str = field(default_factory=lambda: str(uuid4()))
    timestamp: float = field(default_factory=monotonic)

    def __post_init__(self):
        if not isinstance(self.data, Mapping):
            raise TypeError("event data")
        object.__setattr__(self, "data", freeze(self.data))


EventHandler = Callable[[ControllerEvent], None]


class EventBus:
    """Small synchronous event bus. Handler failures never stop other handlers."""

    def __init__(self) -> None:
        self._lock = RLock()
        self._handlers: dict[str, EventHandler] = {}

    def subscribe(self, handler: EventHandler) -> str:
        token = str(uuid4())
        with self._lock:
            self._handlers[token] = handler
        return token

    def unsubscribe(self, token: str) -> bool:
        with self._lock:
            return self._handlers.pop(token, None) is not None

    def publish(self, event: ControllerEvent) -> tuple[Exception, ...]:
        with self._lock:
            handlers = tuple(self._handlers.values())
        failures: list[Exception] = []
        for handler in handlers:
            try:
                handler(event)
            except Exception as exc:  # noqa: BLE001 - boundary reports failures
                failures.append(exc)
        return tuple(failures)
