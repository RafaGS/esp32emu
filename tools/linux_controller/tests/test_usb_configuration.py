from dataclasses import FrozenInstanceError, replace

import pytest

from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
    USB_TIMEOUT_MAX_MS,
    timeout_ms,
)


def test_defaults():
    config = LibUSBConfig()

    assert config.vid == 0x303A
    assert config.pid == 0x1001
    assert config.control_interface == 0
    assert config.data_interface == 1
    assert config.endpoint_out == 0x01
    assert config.endpoint_in == 0x81
    assert config.read_chunk_size == 16384


def test_immutable():
    config = LibUSBConfig()

    with pytest.raises(FrozenInstanceError):
        config.vid = 1


@pytest.mark.parametrize(
    "changes",
    [
        {"vid": 0},
        {"vid": 65536},
        {"pid": -1},
        {"vid": True},
        {"control_interface": -1},
        {"data_interface": 256},
        {"data_interface": 0},
        {"endpoint_out": 0},
        {"endpoint_out": 0x81},
        {"endpoint_out": 0x11},
        {"endpoint_in": 0x01},
        {"endpoint_in": 0x80},
        {"endpoint_in": 0x91},
        {"read_timeout_s": 0},
        {"write_timeout_s": -1},
        {"poll_timeout_s": float("nan")},
        {"read_timeout_s": float("inf")},
        {"read_timeout_s": True},
        {"poll_timeout_s": 0.5},
        {"quiet_period_s": 5},
        {"drain_timeout_s": 0},
        {"read_chunk_size": 0},
        {"read_chunk_size": 4194305},
        {"drain_max_bytes": 100},
        {"drain_max_bytes": 67108865},
    ],
)
def test_invalid_configuration(changes):
    with pytest.raises(ValueError):
        replace(LibUSBConfig(), **changes)


def test_alternative_vid_pid():
    config = LibUSBConfig(
        vid=0x1234,
        pid=0x5678,
    )

    assert config.vid == 0x1234
    assert config.pid == 0x5678


@pytest.mark.parametrize(
    "seconds,expected",
    [
        (0.000000001, 1),
        (0.0001, 1),
        (0.0009, 1),
        (0.001, 1),
        (0.0011, 2),
        (0.005, 5),
        (0.0051, 6),
        (0.2, 200),
        (0.6, 600),
        (1, 1000),
        (2.0, 2000),
        (5.0, 5000),
        (
            USB_TIMEOUT_MAX_MS / 1000,
            USB_TIMEOUT_MAX_MS,
        ),
    ],
)
def test_timeout_conversion(seconds, expected):
    assert timeout_ms(seconds) == expected


@pytest.mark.parametrize(
    "seconds",
    [
        0,
        0.0,
        -0.001,
        -1,
        float("nan"),
        float("inf"),
        float("-inf"),
        True,
        False,
        None,
        "0.2",
        10 ** 400,
        1e308,
        (USB_TIMEOUT_MAX_MS + 1) / 1000,
    ],
)
def test_invalid_timeout_conversion(seconds):
    with pytest.raises(ValueError):
        timeout_ms(seconds)


@pytest.mark.parametrize(
    "field",
    [
        "read_timeout_s",
        "write_timeout_s",
        "poll_timeout_s",
        "quiet_period_s",
        "drain_timeout_s",
    ],
)
def test_configuration_rejects_timeout_overflow(field):
    with pytest.raises(ValueError):
        replace(
            LibUSBConfig(),
            **{field: 10 ** 400},
        )


def test_default_timeout_conversion():
    config = LibUSBConfig()

    assert timeout_ms(config.read_timeout_s) == 200
    assert timeout_ms(config.write_timeout_s) == 2000
    assert timeout_ms(config.poll_timeout_s) == 5
    assert timeout_ms(config.quiet_period_s) == 600
    assert timeout_ms(config.drain_timeout_s) == 5000


def test_submillisecond_configuration():
    config = LibUSBConfig(
        read_timeout_s=0.0009,
        poll_timeout_s=0.0001,
    )

    assert timeout_ms(config.read_timeout_s) == 1
    assert timeout_ms(config.poll_timeout_s) == 1
