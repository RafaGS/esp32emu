import random
from dataclasses import FrozenInstanceError

import pytest

from mac3_controller.core.hid_protocol import (
    HIDErrorCode,
    HIDMode,
    HIDOperation,
    HIDProtocolError,
    HIDResponse,
    HIDResponseKind,
    HIDToken,
    encode_command,
    parse_response,
    valid_usage,
    validate_response,
)


TOKEN = HIDToken(0x123456789ABCDEF0, 0xFEDCBA9876543210)
WIRE = "123456789ABCDEF0FEDCBA9876543210"


@pytest.mark.parametrize(
    "operation,kwargs,expected",
    [
        (HIDOperation.CAPABILITIES, {}, b"H ?\n"),
        (HIDOperation.BEGIN, {}, b"H B\n"),
        (
            HIDOperation.DOWN,
            {"token": TOKEN, "usage": 4},
            f"H D {WIRE} 04\n".encode(),
        ),
        (
            HIDOperation.UP,
            {"token": TOKEN, "usage": 0xE7},
            f"H U {WIRE} E7\n".encode(),
        ),
        (
            HIDOperation.RENEW,
            {"token": TOKEN},
            f"H P {WIRE}\n".encode(),
        ),
        (
            HIDOperation.RELEASE,
            {"token": TOKEN},
            f"H R {WIRE}\n".encode(),
        ),
        (
            HIDOperation.END,
            {"token": TOKEN},
            f"H E {WIRE}\n".encode(),
        ),
    ],
)
def test_encode_operations(operation, kwargs, expected):
    assert encode_command(operation, **kwargs) == expected


@pytest.mark.parametrize("usage", range(256))
def test_all_usages(usage):
    accepted = (
        4 <= usage <= 164
        or 224 <= usage <= 231
    )

    assert valid_usage(usage) is accepted

    for operation in (HIDOperation.DOWN, HIDOperation.UP):
        if accepted:
            assert encode_command(
                operation,
                token=TOKEN,
                usage=usage,
            ) == (
                f"H {operation.value} "
                f"{WIRE} {usage:02X}\n"
            ).encode()
        else:
            with pytest.raises(HIDProtocolError):
                encode_command(
                    operation,
                    token=TOKEN,
                    usage=usage,
                )


@pytest.mark.parametrize(
    "usage",
    [None, True, False, -1, 256, 4.0, "04", b"\x04"],
)
def test_invalid_usage_types(usage):
    assert not valid_usage(usage)

    with pytest.raises(HIDProtocolError):
        encode_command(
            HIDOperation.DOWN,
            token=TOKEN,
            usage=usage,
        )


@pytest.mark.parametrize(
    "value",
    [0, -1, 2**64, True, False, 1.0, "1", None],
)
def test_invalid_token_fields(value):
    with pytest.raises(HIDProtocolError):
        HIDToken(value, 1)

    with pytest.raises(HIDProtocolError):
        HIDToken(1, value)


@pytest.mark.parametrize(
    "text",
    [
        "",
        "0" * 32,
        "0" * 16 + "1" * 16,
        "1" * 16 + "0" * 16,
        "1" * 31,
        "1" * 33,
        "G" * 32,
        "１" * 32,
        WIRE + "\n",
        " " + WIRE,
        WIRE + " ",
        WIRE.encode(),
        None,
    ],
)
def test_invalid_token_syntax(text):
    with pytest.raises(HIDProtocolError):
        HIDToken.parse(text)


def test_token_roundtrip():
    assert HIDToken.parse(WIRE) == TOKEN
    assert HIDToken.parse(WIRE.lower()) == TOKEN
    assert TOKEN.wire == WIRE

    for boot in (1, 2**64 - 1):
        for session in (1, 2**64 - 1):
            token = HIDToken(boot, session)
            assert len(token.wire) == 32
            assert HIDToken.parse(token.wire) == token

    with pytest.raises(FrozenInstanceError):
        TOKEN.boot_id = 1


@pytest.mark.parametrize("operation", list(HIDOperation))
def test_invalid_command_arguments(operation):
    if operation in (
        HIDOperation.CAPABILITIES,
        HIDOperation.BEGIN,
    ):
        with pytest.raises(HIDProtocolError):
            encode_command(operation, token=TOKEN)

        with pytest.raises(HIDProtocolError):
            encode_command(operation, usage=4)

    else:
        with pytest.raises(HIDProtocolError):
            encode_command(operation)

        with pytest.raises(HIDProtocolError):
            encode_command(operation, token=WIRE)

        if operation not in (
            HIDOperation.DOWN,
            HIDOperation.UP,
        ):
            with pytest.raises(HIDProtocolError):
                encode_command(
                    operation, token=TOKEN, usage=4
                )


@pytest.mark.parametrize(
    "operation", ["D", "B", None, 1, True, b"D"]
)
def test_invalid_operation(operation):
    with pytest.raises(HIDProtocolError):
        encode_command(operation)


@pytest.mark.parametrize("ending", [b"\n", b"\r\n"])
@pytest.mark.parametrize("mode", list(HIDMode))
def test_version_response(ending, mode):
    response = parse_response(
        f"EMUHID VERSION 1 {mode.value}".encode()
        + ending
    )

    assert response.kind is HIDResponseKind.VERSION
    assert response.version == 1
    assert response.mode is mode

    assert validate_response(
        HIDOperation.CAPABILITIES, response
    ) is response


@pytest.mark.parametrize("ending", [b"\n", b"\r\n"])
def test_session_response(ending):
    response = parse_response(
        f"EMUHID SESSION {WIRE}".encode() + ending
    )

    assert response.kind is HIDResponseKind.SESSION
    assert response.token == TOKEN

    assert validate_response(
        HIDOperation.BEGIN, response
    ) is response


@pytest.mark.parametrize("ending", [b"\n", b"\r\n"])
def test_ok_response(ending):
    response = parse_response(b"EMUHID OK" + ending)

    assert response == HIDResponse(HIDResponseKind.OK)

    for operation in (
        HIDOperation.DOWN,
        HIDOperation.UP,
        HIDOperation.RENEW,
        HIDOperation.RELEASE,
        HIDOperation.END,
    ):
        assert validate_response(
            operation, response
        ) is response


@pytest.mark.parametrize("code", list(HIDErrorCode))
def test_error_responses(code):
    response = parse_response(
        f"EMUHID ERROR {code.value}\n".encode()
    )

    assert response.kind is HIDResponseKind.ERROR
    assert response.error is code

    for operation in HIDOperation:
        assert validate_response(
            operation, response
        ) is response


@pytest.mark.parametrize(
    "data",
    [
        b"",
        b"\n",
        b"\r\n",
        b"EMUHID OK",
        b"EMUHID OK\r",
        b"EMUHID OK\r\r\n",
        b"EMUHID OK\n\n",
        b"EMUHID OK\nEMUHID OK\n",
        b"EMUHID OK\x00\n",
        b"EMUHID OK\x7f\n",
        b"EMUHID OK\xff\n",
        b" EMUHID OK\n",
        b"EMUHID OK \n",
        b"EMUHID  OK\n",
        b"EMUHID\tOK\n",
        b"EMUHID ok\n",
        b"emuhid OK\n",
        b"EMUHID OK EXTRA\n",
        b"EMUHID VERSION 2 MANAGED\n",
        b"EMUHID VERSION 01 MANAGED\n",
        b"EMUHID VERSION +1 MANAGED\n",
        b"EMUHID VERSION 1 UNKNOWN\n",
        b"EMUHID VERSION 1 managed\n",
        b"EMUHID ERROR UNKNOWN\n",
        b"EMUHID ERROR\n",
        b"EMUHID SESSION\n",
        b"EMUHID SESSION " + b"0" * 32 + b"\n",
        b"EMUHID SESSION " + b"1" * 33 + b"\n",
        b"EMUINFO Mac running\n",
        b"EMUSCREEN END\n",
        b"I (100) emu: 60 fps\n",
        b"X" * 127 + b"\n",
        b"X" * 128 + b"\n",
        b"X" * 10000 + b"\n",
        "EMUHID OK\n",
        bytearray(b"EMUHID OK\n"),
        None,
    ],
)
def test_invalid_responses(data):
    with pytest.raises(HIDProtocolError):
        parse_response(data)


@pytest.mark.parametrize("operation", list(HIDOperation))
@pytest.mark.parametrize(
    "wire",
    [
        b"EMUHID VERSION 1 MANAGED\n",
        f"EMUHID SESSION {WIRE}\n".encode(),
        b"EMUHID OK\n",
    ],
)
def test_response_shape_matrix(operation, wire):
    response = parse_response(wire)

    expected = {
        HIDOperation.CAPABILITIES:
            HIDResponseKind.VERSION,
        HIDOperation.BEGIN:
            HIDResponseKind.SESSION,
    }.get(operation, HIDResponseKind.OK)

    if response.kind is expected:
        assert validate_response(
            operation, response
        ) is response
    else:
        with pytest.raises(HIDProtocolError):
            validate_response(operation, response)


@pytest.mark.parametrize(
    "operation,response",
    [
        (
            HIDOperation.DOWN,
            HIDResponse(
                HIDResponseKind.OK,
                token=TOKEN,
            ),
        ),
        (
            HIDOperation.BEGIN,
            HIDResponse(HIDResponseKind.SESSION),
        ),
        (
            HIDOperation.CAPABILITIES,
            HIDResponse(
                HIDResponseKind.VERSION,
                version=True,
                mode=HIDMode.MANAGED,
            ),
        ),
        (
            HIDOperation.CAPABILITIES,
            HIDResponse(
                HIDResponseKind.VERSION,
                version=1,
                mode="MANAGED",
            ),
        ),
        (
            HIDOperation.DOWN,
            HIDResponse(HIDResponseKind.ERROR),
        ),
        (
            HIDOperation.DOWN,
            HIDResponse(
                HIDResponseKind.ERROR,
                token=TOKEN,
                error=HIDErrorCode.BUSY,
            ),
        ),
    ],
)
def test_inconsistent_response_objects(operation, response):
    with pytest.raises(HIDProtocolError):
        validate_response(operation, response)


def test_response_immutable():
    response = parse_response(b"EMUHID OK\n")

    with pytest.raises(FrozenInstanceError):
        response.kind = HIDResponseKind.ERROR


def test_response_byte_mutations():
    original = b"EMUHID OK\n"

    for offset in range(len(original)):
        for byte in range(256):
            mutated = (
                original[:offset]
                + bytes([byte])
                + original[offset + 1:]
            )

            if mutated == original:
                assert parse_response(mutated).kind \
                    is HIDResponseKind.OK
            else:
                with pytest.raises(HIDProtocolError):
                    parse_response(mutated)


def test_random_malformed_responses():
    rng = random.Random(0x48494431)

    for _ in range(50000):
        data = rng.randbytes(rng.randrange(0, 160))

        # Ensure this corpus cannot accidentally contain
        # a syntactically valid HID response.
        if data.startswith(b"EMUHID "):
            data = b"X" + data

        with pytest.raises(HIDProtocolError):
            parse_response(data)


def test_random_valid_tokens():
    rng = random.Random(0x53455353)

    for _ in range(10000):
        token = HIDToken(
            rng.randrange(1, 2**64),
            rng.randrange(1, 2**64),
        )

        response = parse_response(
            f"EMUHID SESSION {token.wire}\n".encode()
        )

        assert response.token == token

        assert encode_command(
            HIDOperation.RENEW,
            token=response.token,
        ) == f"H P {token.wire}\n".encode()
