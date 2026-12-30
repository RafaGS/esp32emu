"""Operational USB session and bounded RX drain contracts."""

from array import array
from dataclasses import replace
from queue import Queue
from threading import Thread
from unittest.mock import patch

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
)

from mac3_controller.transports.usb_execution import (
    USBExecutionError,
)

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSessionError,
)

from mac3_controller.transports.usb_transport import (
    LibUSBTransport,
)

from test_usb_integrated_session import (
    integrated,
    assert_closed,
)


class SimulatedTimeout(Exception):
    pass


@pytest.fixture
def rig(integrated):

    integrated.external.core.USBTimeoutError = (
        SimulatedTimeout
    )

    yield integrated

    # The existing lifecycle fixture prohibits Bulk.
    # Assert Bulk calls in each test before clearing
    # their bookkeeping for that fixture's teardown.
    integrated.external.device.read.reset_mock()
    integrated.external.device.write.reset_mock()


class Clock:

    def __init__(self):
        self.now = 0.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        assert seconds >= 0
        self.now += seconds


def configure_clock(monkeypatch, rig, payloads):

    clock = Clock()
    iterator = iter(payloads)

    def read(*args, **kwargs):

        clock.now += rig.session.config.read_timeout_s

        payload = next(iterator, b"")

        if isinstance(payload, BaseException):
            raise payload

        return array("B", payload)

    monkeypatch.setattr("time.monotonic", clock.monotonic)
    monkeypatch.setattr("time.sleep", clock.sleep)

    rig.external.device.read.side_effect = read

    return clock


def test_session_read(rig):

    rig.session.open()

    rig.external.device.read.return_value = array(
        "B", b"EMUINFO"
    )

    assert rig.session.read(64) == b"EMUINFO"

    assert rig.external.device.read.call_count == 1
    assert rig.session.operational

    rig.session.close()

    assert_closed(rig)


def test_session_write_partial(rig):

    rig.session.open()

    rig.external.device.write.return_value = 2

    assert rig.session.write(b"abcd") == 2

    assert rig.external.device.write.call_count == 1
    assert rig.session.operational

    rig.session.close()

    assert_closed(rig)


def test_read_timeout_is_not_fault(rig):

    rig.session.open()

    rig.external.device.read.side_effect = (
        SimulatedTimeout
    )

    assert rig.session.read(64) == b""
    assert rig.session.operational

    assert rig.external.device.read.call_count == 1

    rig.session.close()

    assert_closed(rig)


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("read", 64),
        ("write", b"i\n"),
    ],
)
@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_operational_failure_blocks_further_io(
    rig,
    operation,
    argument,
    exception_type,
):

    rig.session.open()

    primary = exception_type("Bulk failure")

    device_method = getattr(
        rig.external.device,
        operation,
    )

    device_method.side_effect = primary

    with pytest.raises(exception_type) as caught:

        getattr(rig.session, operation)(argument)

    assert caught.value is primary

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.operational

    assert rig.backend.state is BackendState.DATA_CLAIMED

    assert rig.session.ledger.faulted

    with pytest.raises(USBSessionError):
        rig.session.read(64)

    with pytest.raises(USBSessionError):
        rig.session.write(b"i\n")

    assert device_method.call_count == 1

    rig.session.close()

    assert rig.session.cleanup_complete

    assert rig.external.disposed
    assert not rig.external.claimed

    rig.external.assert_drivers(
        "cdc_acm", "cdc_acm"
    )


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("read", 64),
        ("write", b"i\n"),
    ],
)
def test_revalidation_failure_prevents_transfer(
    rig,
    operation,
    argument,
):

    rig.session.open()

    path = rig.external.instance.sysfs_path

    from pathlib import Path

    (Path(path) / "devnum").write_text("31\n")

    with pytest.raises(Exception):

        getattr(rig.session, operation)(argument)

    assert not rig.session.operational

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()

    with pytest.raises(USBSessionError):
        rig.session.close()

    assert not rig.session.cleanup_complete
    assert rig.external.disposed

    rig.external.util.release_interface.assert_not_called()

    rig.external.device.attach_kernel_driver.assert_not_called()


@pytest.mark.parametrize(
    "operation,argument",
    [
        ("read", 64),
        ("write", b"i\n"),
    ],
)
def test_foreign_thread_cannot_transfer(
    rig,
    operation,
    argument,
):

    rig.session.open()

    results = Queue()

    def foreign():

        try:
            getattr(rig.session, operation)(argument)
        except BaseException as exc:
            results.put(exc)
        else:
            results.put(None)

    thread = Thread(
        target=foreign,
        daemon=True,
    )

    thread.start()
    thread.join(5)

    assert not thread.is_alive()

    assert type(
        results.get(timeout=5)
    ) is USBExecutionError

    assert rig.session.operational

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()

    rig.session.close()

    assert_closed(rig)


def test_invalid_arguments_do_not_fault(rig):

    rig.session.open()

    with pytest.raises(ValueError):
        rig.session.read(0)

    with pytest.raises(TypeError):
        rig.session.write("i\n")

    with pytest.raises(ValueError):
        rig.session.write(b"")

    assert rig.session.operational

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()

    rig.session.close()

    assert_closed(rig)


def test_drain_waits_for_quiet_period(
    rig, monkeypatch
):

    rig.session.open()

    clock = configure_clock(
        monkeypatch,
        rig,
        [b"old", b"", b"more", b"", b"", b"", b""],
    )

    assert rig.session.drain_rx() == 7

    assert clock.now >= (
        rig.session.config.quiet_period_s
    )

    assert rig.external.device.read.call_count >= 6

    assert rig.session.operational

    rig.session.close()

    assert_closed(rig)


def test_drain_deadline_is_enforced(
    rig, monkeypatch
):

    rig.session.open()

    clock = configure_clock(
        monkeypatch,
        rig,
        [b"x"] * 1000,
    )

    with pytest.raises(
        USBSessionError,
        match="deadline",
    ):
        rig.session.drain_rx()

    assert clock.now >= (
        rig.session.config.drain_timeout_s
    )

    assert not rig.session.operational

    rig.session.close()

    assert rig.session.cleanup_complete


def test_drain_byte_limit_is_enforced(
    rig, monkeypatch
):

    rig.session.open()

    clock = Clock()

    monkeypatch.setattr(
        "time.monotonic", clock.monotonic
    )

    monkeypatch.setattr(
        "time.sleep", clock.sleep
    )

    def read(endpoint, size, *, timeout):
        return array("B", bytes(size))

    rig.external.device.read.side_effect = read

    with pytest.raises(
        USBSessionError,
        match="byte limit",
    ):
        rig.session.drain_rx()

    assert not rig.session.operational

    total_requested = sum(
        call.args[1]
        for call in rig.external.device.read.call_args_list
    )

    assert total_requested == (
        rig.session.config.drain_max_bytes
    )

    rig.session.close()

    assert rig.session.cleanup_complete


def test_transport_open_drain_io_close(
    rig, monkeypatch
):

    configure_clock(
        monkeypatch,
        rig,
        [b"stale"],
    )

    transport = LibUSBTransport(rig.session)

    assert not transport.is_open

    transport.open()

    assert transport.is_open
    assert transport.discarded_rx_bytes == 5

    rig.external.device.read.side_effect = None

    rig.external.device.read.return_value = array(
        "B", b"reply"
    )

    rig.external.device.write.return_value = 2

    assert transport.write(b"i\n") == 2
    assert transport.read(64) == b"reply"
    assert transport.poll() == b"reply"

    assert rig.external.device.write.call_count == 1

    transport.close()

    assert not transport.is_open

    assert_closed(rig)

    with pytest.raises(USBSessionError):
        transport.open()


def test_transport_drain_failure_rolls_back(
    rig, monkeypatch
):

    primary = RuntimeError("RX failed")

    configure_clock(
        monkeypatch,
        rig,
        [primary],
    )

    transport = LibUSBTransport(rig.session)

    with pytest.raises(RuntimeError) as caught:
        transport.open()

    assert caught.value is primary

    assert not transport.is_open

    assert rig.session.cleanup_complete
    assert rig.external.disposed

    assert rig.external.device.read.call_count == 1

    with pytest.raises(USBSessionError):
        transport.open()


def test_transport_uncertain_write_is_not_retried(
    rig, monkeypatch
):

    configure_clock(monkeypatch, rig, [])

    transport = LibUSBTransport(rig.session)

    transport.open()

    primary = RuntimeError("uncertain write")

    rig.external.device.write.side_effect = primary

    with pytest.raises(RuntimeError) as caught:
        transport.write(b"i\n")

    assert caught.value is primary

    assert not transport.is_open

    with pytest.raises(USBSessionError):
        transport.write(b"i\n")

    assert rig.external.device.write.call_count == 1

    transport.close()

    assert rig.session.cleanup_complete


def test_transport_close_before_open(rig):

    transport = LibUSBTransport(rig.session)

    transport.close()

    assert not transport.is_open

    with pytest.raises(USBSessionError):
        transport.open()

    rig.external.device.read.assert_not_called()
    rig.external.device.write.assert_not_called()
