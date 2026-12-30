"""Immutable configuration for direct USB Bulk transports."""

from dataclasses import dataclass
from math import ceil, isfinite


def _integer(name, value, minimum, maximum):
    if (
        type(value) is not int
        or not minimum <= value <= maximum
    ):
        raise ValueError(f"Invalid {name}: {value!r}")


USB_TIMEOUT_MAX_MS = 0xFFFFFFFF


def timeout_ms(seconds: float) -> int:
    """Convert positive seconds to a finite libusb timeout.

    Zero is forbidden because libusb interprets it as
    an unlimited timeout.
    """

    if type(seconds) not in (int, float):
        raise ValueError("Invalid USB timeout type")

    # Check bounds before multiplying or converting to float.
    # This also rejects arbitrarily large Python integers.
    if not 0 < seconds <= USB_TIMEOUT_MAX_MS / 1000:
        raise ValueError("USB timeout outside supported range")

    if not isfinite(seconds):
        raise ValueError("USB timeout must be finite")

    milliseconds = ceil(seconds * 1000)

    if not 1 <= milliseconds <= USB_TIMEOUT_MAX_MS:
        raise ValueError("Invalid USB timeout in milliseconds")

    return milliseconds


def _positive_seconds(name, value):
    try:
        timeout_ms(value)
    except ValueError as exc:
        raise ValueError(
            f"Invalid {name}: {value!r}"
        ) from exc


@dataclass(frozen=True, slots=True)
class LibUSBConfig:
    """Physical transport parameters, independent of the protocol."""

    vid: int = 0x303A
    pid: int = 0x1001

    control_interface: int = 0
    data_interface: int = 1

    endpoint_out: int = 0x01
    endpoint_in: int = 0x81

    read_timeout_s: float = 0.2
    write_timeout_s: float = 2.0
    poll_timeout_s: float = 0.005

    read_chunk_size: int = 16384

    quiet_period_s: float = 0.6
    drain_timeout_s: float = 5.0
    drain_max_bytes: int = 4194304

    def __post_init__(self):
        _integer("vid", self.vid, 1, 0xFFFF)
        _integer("pid", self.pid, 1, 0xFFFF)

        _integer(
            "control_interface",
            self.control_interface,
            0,
            255,
        )

        _integer(
            "data_interface",
            self.data_interface,
            0,
            255,
        )

        if self.control_interface == self.data_interface:
            raise ValueError("USB interfaces must be distinct")

        _integer(
            "endpoint_out",
            self.endpoint_out,
            0x01,
            0x0F,
        )

        _integer(
            "endpoint_in",
            self.endpoint_in,
            0x81,
            0x8F,
        )

        for name in (
            "read_timeout_s",
            "write_timeout_s",
            "poll_timeout_s",
            "quiet_period_s",
            "drain_timeout_s",
        ):
            _positive_seconds(name, getattr(self, name))

        _integer(
            "read_chunk_size",
            self.read_chunk_size,
            1,
            4 * 1024 * 1024,
        )

        _integer(
            "drain_max_bytes",
            self.drain_max_bytes,
            1,
            64 * 1024 * 1024,
        )

        if self.poll_timeout_s > self.read_timeout_s:
            raise ValueError("Poll timeout exceeds read timeout")

        if self.quiet_period_s >= self.drain_timeout_s:
            raise ValueError("Quiet period exceeds drain budget")

        if self.read_chunk_size > self.drain_max_bytes:
            raise ValueError("Read chunk exceeds drain budget")
