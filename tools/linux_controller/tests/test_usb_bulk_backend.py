"""Bulk primitives with real execution gate and simulated USB."""

from array import array

import pytest

from mac3_controller.transports.usb_backend import (
    USBBackendError,
    BackendState,
)

from mac3_controller.transports.usb_execution import (
    USBExecutionError,
)

from mac3_controller.transports.usb_configuration import (
    timeout_ms,
)

from test_usb_integrated_session import integrated


class SimulatedTimeout(Exception):
    pass


@pytest.fixture
def acquired(integrated):
    rig = integrated

    rig.external.core.USBTimeoutError = SimulatedTimeout

    rig.session.open()

    try:
        yield rig
    finally:
        rig.session.close()


@pytest.mark.parametrize(
    "payload",
    [b"", b"A", b"EMUINFO\n", bytes(range(64))],
)
def test_bulk_read_confirmed_bytes(acquired, payload):
    rig = acquired

    rig.external.device.read.return_value = array(
        "B", payload
    )

    with rig.gate.operation("read") as permit:

        result = rig.backend.bulk_read(
            64,
            owner=rig.owner,
            permit=permit,
        )

    assert result == payload
    assert type(result) is bytes

    rig.external.device.read.assert_called_once_with(
        0x81,
        64,
        timeout=timeout_ms(
            rig.session.config.read_timeout_s
        ),
    )

    # Existing fixture forbids read/write for lifecycle tests.
    # This module explicitly exercises those two operations.
    rig.external.device.read.reset_mock()


def test_bulk_read_timeout_returns_empty(acquired):
    rig = acquired

    rig.external.device.read.side_effect = SimulatedTimeout

    with rig.gate.operation("read") as permit:

        assert rig.backend.bulk_read(
            64,
            owner=rig.owner,
            permit=permit,
        ) == b""

    assert rig.external.device.read.call_count == 1

    rig.external.device.read.reset_mock()


@pytest.mark.parametrize("count", [1, 2, 4])
def test_bulk_write_confirmed_count(acquired, count):
    rig = acquired

    rig.external.device.write.return_value = count

    with rig.gate.operation("write") as permit:

        result = rig.backend.bulk_write(
            b"abcd",
            owner=rig.owner,
            permit=permit,
        )

    assert result == count

    rig.external.device.write.assert_called_once_with(
        0x01,
        b"abcd",
        timeout=timeout_ms(
            rig.session.config.write_timeout_s
        ),
    )

    rig.external.device.write.reset_mock()


@pytest.mark.parametrize(
    "result",
    [0, -1, 5, True, None, 1.5],
)
def test_invalid_write_result_is_not_retried(
    acquired, result
):
    rig = acquired

    rig.external.device.write.return_value = result

    with rig.gate.operation("write") as permit:

        with pytest.raises(USBBackendError):
            rig.backend.bulk_write(
                b"abcd",
                owner=rig.owner,
                permit=permit,
            )

    assert rig.external.device.write.call_count == 1

    assert rig.backend.state is BackendState.DATA_CLAIMED

    rig.external.device.write.reset_mock()


@pytest.mark.parametrize(
    "exception_type",
    [
        RuntimeError,
        SimulatedTimeout,
        KeyboardInterrupt,
        SystemExit,
    ],
)
def test_write_exception_preserved_without_retry(
    acquired, exception_type
):
    rig = acquired

    primary = exception_type("uncertain write")

    rig.external.device.write.side_effect = primary

    with rig.gate.operation("write") as permit:

        with pytest.raises(exception_type) as caught:
            rig.backend.bulk_write(
                b"abcd",
                owner=rig.owner,
                permit=permit,
            )

    assert caught.value is primary

    assert rig.external.device.write.call_count == 1

    rig.external.device.write.reset_mock()


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_read_exception_preserved(
    acquired, exception_type
):
    rig = acquired

    primary = exception_type("read failure")

    rig.external.device.read.side_effect = primary

    with rig.gate.operation("read") as permit:

        with pytest.raises(exception_type) as caught:
            rig.backend.bulk_read(
                64,
                owner=rig.owner,
                permit=permit,
            )

    assert caught.value is primary

    assert rig.external.device.read.call_count == 1

    rig.external.device.read.reset_mock()


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("bulk_read", 64),
        ("bulk_write", b"i\n"),
    ],
)
def test_bulk_rejects_wrong_owner(
    acquired, operation, argument
):
    rig = acquired

    with rig.gate.operation("bulk") as permit:

        with pytest.raises(USBBackendError):
            getattr(rig.backend, operation)(
                argument,
                owner=object(),
                permit=permit,
            )

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("bulk_read", 64),
        ("bulk_write", b"i\n"),
    ],
)
def test_bulk_rejects_expired_permit(
    acquired, operation, argument
):
    rig = acquired

    with rig.gate.operation("expired") as permit:
        expired = permit

    with rig.gate.operation("bulk"):

        with pytest.raises(USBExecutionError):
            getattr(rig.backend, operation)(
                argument,
                owner=rig.owner,
                permit=expired,
            )

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("bulk_read", 64),
        ("bulk_write", b"i\n"),
    ],
)
def test_bulk_requires_claimed_interface(
    integrated, operation, argument
):
    rig = integrated

    with rig.gate.operation("bulk") as permit:

        with pytest.raises(USBBackendError):
            getattr(rig.backend, operation)(
                argument,
                owner=rig.owner,
                permit=permit,
            )

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()

    rig.session.close()


@pytest.mark.parametrize(
    "size",
    [0, -1, True, 1.5, 4194305],
)
def test_invalid_read_size(acquired, size):
    rig = acquired

    with rig.gate.operation("read") as permit:

        with pytest.raises(ValueError):
            rig.backend.bulk_read(
                size,
                owner=rig.owner,
                permit=permit,
            )

    rig.external.device.read.assert_not_called()


@pytest.mark.parametrize(
    "data,error",
    [
        (b"", ValueError),
        ("i", TypeError),
        (bytearray(b"i"), TypeError),
        (None, TypeError),
    ],
)
def test_invalid_write_payload(acquired, data, error):
    rig = acquired

    with rig.gate.operation("write") as permit:

        with pytest.raises(error):
            rig.backend.bulk_write(
                data,
                owner=rig.owner,
                permit=permit,
            )

    rig.external.device.write.assert_not_called()
