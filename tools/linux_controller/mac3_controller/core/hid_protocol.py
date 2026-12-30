"""Portable ESP32EMU virtual HID protocol v1 codec.

No transport, session lifecycle, retry or GUI dependencies.

Encoders return complete LF-terminated wire commands.
The response parser accepts one complete LF/CRLF-terminated
wire response, not an arbitrary transport chunk.

An OK response acknowledges the firmware operation. It does
not prove delivery to the emulated operating system.
"""

from dataclasses import dataclass
from enum import Enum
import re


PROTOCOL_VERSION = 1
MAX_LINE = 127
TOKEN_LENGTH = 32
LEASE_SECONDS = 15
MAX_HELD = 16


class HIDProtocolError(ValueError):
    """Malformed or unsupported protocol data."""


class HIDMode(str, Enum):
    LEGACY = "LEGACY"
    MANAGED = "MANAGED"


class HIDOperation(str, Enum):
    CAPABILITIES = "?"
    BEGIN = "B"
    DOWN = "D"
    UP = "U"
    RENEW = "P"
    RELEASE = "R"
    END = "E"


class HIDResponseKind(str, Enum):
    VERSION = "VERSION"
    SESSION = "SESSION"
    OK = "OK"
    ERROR = "ERROR"


class HIDErrorCode(str, Enum):
    INVALID = "INVALID"
    BLOCKED = "BLOCKED"
    STALE_SESSION = "STALE_SESSION"
    LIMIT = "LIMIT"
    EXHAUSTED = "EXHAUSTED"
    BUSY = "BUSY"
    INTERNAL = "INTERNAL"
    DISABLED = "DISABLED"
    NOT_READY = "NOT_READY"
    TIMEOUT_UNCERTAIN = "TIMEOUT_UNCERTAIN"
    CLOCK_ERROR = "CLOCK_ERROR"
    RECOVERY_ERROR = "RECOVERY_ERROR"


_TOKEN_PATTERN = re.compile(r"[0-9A-Fa-f]{32}", re.ASCII)


@dataclass(frozen=True, slots=True)
class HIDToken:
    """Boot identity and boot-local session identity."""

    boot_id: int
    session_id: int

    def __post_init__(self):
        for value in (self.boot_id, self.session_id):
            if type(value) is not int:
                raise HIDProtocolError(
                    "token fields must be integers"
                )
            if not 1 <= value <= 0xFFFFFFFFFFFFFFFF:
                raise HIDProtocolError(
                    "token fields must be nonzero uint64"
                )

    @classmethod
    def parse(cls, text):
        if type(text) is not str:
            raise HIDProtocolError("token must be text")

        if _TOKEN_PATTERN.fullmatch(text) is None:
            raise HIDProtocolError("invalid token syntax")

        return cls(
            int(text[:16], 16),
            int(text[16:], 16),
        )

    @property
    def wire(self):
        return (
            f"{self.boot_id:016X}"
            f"{self.session_id:016X}"
        )


@dataclass(frozen=True, slots=True)
class HIDResponse:
    kind: HIDResponseKind
    version: int | None = None
    mode: HIDMode | None = None
    token: HIDToken | None = None
    error: HIDErrorCode | None = None


def valid_usage(usage):
    """Validate a USB HID keyboard usage, excluding bool."""

    return (
        type(usage) is int
        and (
            0x04 <= usage <= 0xA4
            or 0xE0 <= usage <= 0xE7
        )
    )


def encode_command(operation, *, token=None, usage=None):
    """Encode exactly one HID v1 command."""

    if not isinstance(operation, HIDOperation):
        raise HIDProtocolError("invalid operation")

    if operation in (
        HIDOperation.CAPABILITIES,
        HIDOperation.BEGIN,
    ):
        if token is not None or usage is not None:
            raise HIDProtocolError(
                "unexpected token or usage"
            )

        return f"H {operation.value}\n".encode("ascii")

    if not isinstance(token, HIDToken):
        raise HIDProtocolError("session token required")

    if operation in (
        HIDOperation.DOWN,
        HIDOperation.UP,
    ):
        if not valid_usage(usage):
            raise HIDProtocolError("invalid HID usage")

        return (
            f"H {operation.value} "
            f"{token.wire} {usage:02X}\n"
        ).encode("ascii")

    if usage is not None:
        raise HIDProtocolError("unexpected usage")

    return (
        f"H {operation.value} {token.wire}\n"
    ).encode("ascii")


def _response_line(data):
    if type(data) is not bytes:
        raise HIDProtocolError(
            "response must be immutable bytes"
        )

    if len(data) > MAX_LINE + 2:
        raise HIDProtocolError("response too long")

    if not data.endswith(b"\n"):
        raise HIDProtocolError("missing LF terminator")

    line = data[:-1]

    if line.endswith(b"\r"):
        line = line[:-1]

    if not line or len(line) > MAX_LINE:
        raise HIDProtocolError("invalid line length")

    if any(not 0x20 <= byte <= 0x7E for byte in line):
        raise HIDProtocolError("invalid response byte")

    return line.decode("ascii")


def parse_response(data):
    """Parse one complete response.

    Reject unknown versions, modes, error codes, additional
    fields, malformed whitespace and embedded line endings.
    Unrelated console logs must be filtered by the caller.
    """

    fields = _response_line(data).split(" ")

    if fields == ["EMUHID", "OK"]:
        return HIDResponse(HIDResponseKind.OK)

    if len(fields) == 4 and fields[:2] == [
        "EMUHID", "VERSION"
    ]:
        if fields[2] != str(PROTOCOL_VERSION):
            raise HIDProtocolError(
                "unsupported HID protocol version"
            )

        try:
            mode = HIDMode(fields[3])
        except ValueError as exc:
            raise HIDProtocolError(
                "unsupported HID mode"
            ) from exc

        return HIDResponse(
            HIDResponseKind.VERSION,
            version=PROTOCOL_VERSION,
            mode=mode,
        )

    if len(fields) == 3 and fields[:2] == [
        "EMUHID", "SESSION"
    ]:
        return HIDResponse(
            HIDResponseKind.SESSION,
            token=HIDToken.parse(fields[2]),
        )

    if len(fields) == 3 and fields[:2] == [
        "EMUHID", "ERROR"
    ]:
        try:
            code = HIDErrorCode(fields[2])
        except ValueError as exc:
            raise HIDProtocolError(
                "unknown HID error code"
            ) from exc

        return HIDResponse(
            HIDResponseKind.ERROR,
            error=code,
        )

    raise HIDProtocolError("invalid HID response")


def validate_response(operation, response):
    """Validate response shape for the outstanding operation.

    This is not transaction correlation. The protocol has no
    per-request identifier. The caller must enforce a single
    outstanding transaction and handle uncertain completion.
    """

    if not isinstance(operation, HIDOperation):
        raise HIDProtocolError("invalid operation")

    if not isinstance(response, HIDResponse):
        raise HIDProtocolError("invalid response object")

    if response.kind is HIDResponseKind.ERROR:
        if (
            not isinstance(response.error, HIDErrorCode)
            or response.version is not None
            or response.mode is not None
            or response.token is not None
        ):
            raise HIDProtocolError(
                "inconsistent error response"
            )

        return response

    expected = {
        HIDOperation.CAPABILITIES:
            HIDResponseKind.VERSION,
        HIDOperation.BEGIN:
            HIDResponseKind.SESSION,
    }.get(operation, HIDResponseKind.OK)

    if response.kind is not expected:
        raise HIDProtocolError(
            "unexpected response kind"
        )

    if response.error is not None:
        raise HIDProtocolError("unexpected error field")

    if expected is HIDResponseKind.VERSION:
        if (
            type(response.version) is not int
            or response.version != PROTOCOL_VERSION
            or not isinstance(response.mode, HIDMode)
            or response.token is not None
        ):
            raise HIDProtocolError(
                "inconsistent version response"
            )

    elif expected is HIDResponseKind.SESSION:
        if (
            not isinstance(response.token, HIDToken)
            or response.version is not None
            or response.mode is not None
        ):
            raise HIDProtocolError(
                "inconsistent session response"
            )

    elif any(
        field is not None
        for field in (
            response.version,
            response.mode,
            response.token,
        )
    ):
        raise HIDProtocolError(
            "inconsistent OK response"
        )

    return response
