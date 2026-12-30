from __future__ import annotations

from dataclasses import dataclass


@dataclass(eq=False)
class ControllerError(Exception):
    code: str
    message: str
    operation_id: str | None = None
    retryable: bool = False

    def __str__(self) -> str:
        suffix = f" [operation={self.operation_id}]" if self.operation_id else ""
        return f"{self.code}: {self.message}{suffix}"


class PortNotFound(ControllerError):
    def __init__(self, message: str = "serial port not found"):
        super().__init__("PORT_NOT_FOUND", message)


class PortBusy(ControllerError):
    def __init__(self, message: str = "serial port is busy"):
        super().__init__("PORT_BUSY", message, retryable=True)


class TransportLost(ControllerError):
    def __init__(self, message: str = "transport connection lost"):
        super().__init__("TRANSPORT_LOST", message, retryable=False)


class QueueFull(ControllerError):
    def __init__(self, message: str = "operation queue is full"):
        super().__init__("QUEUE_FULL", message, retryable=True)


class OperationRejected(ControllerError):
    def __init__(self, message: str, operation_id: str | None = None):
        super().__init__("OPERATION_REJECTED", message, operation_id)


class CaptureInvalid(ControllerError):
    def __init__(self, message: str = "capture data is invalid"):
        super().__init__("CAPTURE_INVALID", message)


class CaptureTimeout(ControllerError):
    def __init__(self, message: str = "capture timed out"):
        super().__init__("CAPTURE_TIMEOUT", message, retryable=False)


class ReleaseIncomplete(ControllerError):
    def __init__(self, message: str = "one or more releases are unconfirmed"):
        super().__init__("RELEASE_INCOMPLETE", message, retryable=False)
