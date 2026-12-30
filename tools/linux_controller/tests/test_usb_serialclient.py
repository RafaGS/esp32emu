"""SerialClient integration with the real USB session and fake USB."""

from array import array
from threading import Event, current_thread
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.core.client import SerialClient

from mac3_controller.core.models import (
    OperationState as S,
    TransportState as T,
)

from mac3_controller.transports.base import Transport

from mac3_controller.transports.usb_transport import (
    LibUSBTransport,
)

from test_usb_integrated_session import integrated


class SimulatedTimeout(Exception):
    pass


@pytest.fixture
def rig(integrated):

    integrated.external.core.USBTimeoutError = (
        SimulatedTimeout
    )

    integrated.external.device.read.return_value = (
        array("B")
    )

    yield integrated

    integrated.external.device.read.reset_mock()
    integrated.external.device.write.reset_mock()


def make_client(transport):

    # These are the only configuration fields consumed
    # by SerialClient itself.

    config = SimpleNamespace(
        command_separator=b"\n",
        inter_command_delay_s=0,
    )

    return SerialClient(transport, config)


def stop_client(client):

    client.stop()

    assert client.closed.wait(10)

    client.thread.join(5)

    assert not client.thread.is_alive()


def test_transport_implements_abc(rig):

    transport = LibUSBTransport(rig.session)

    assert isinstance(transport, Transport)
    assert not transport.is_open


def test_transport_default_read(rig):

    transport = LibUSBTransport(rig.session)

    transport.open()

    try:
        rig.external.device.read.reset_mock()

        rig.external.device.read.return_value = (
            array("B", b"reply")
        )

        assert transport.read() == b"reply"

        call = rig.external.device.read.call_args

        assert call.args[1] == min(
            4096,
            rig.session.config.read_chunk_size,
        )

    finally:
        transport.close()

    assert rig.session.cleanup_complete


def test_worker_owns_entire_usb_lifecycle(rig):

    transport = LibUSBTransport(rig.session)
    client = make_client(transport)

    io_threads = []

    def read(*args, **kwargs):

        io_threads.append(current_thread())

        return array("B")

    rig.external.device.read.side_effect = read

    client.start()

    try:
        assert client.ready.wait(10)
        assert client.state is T.CONNECTED

        assert transport.is_open

    finally:
        stop_client(client)

    assert client.state is T.DISCONNECTED
    assert client.active is None

    assert not transport.is_open

    assert rig.session.cleanup_complete

    assert io_threads

    assert all(
        thread is client.thread
        for thread in io_threads
    )

    assert all(
        thread is client.thread
        for name, thread in rig.external.events
    )

    assert rig.external.disposed

    rig.external.assert_drivers(
        "cdc_acm", "cdc_acm"
    )


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_worker_open_failure_finalizes(
    rig, exception_type
):

    primary = exception_type("open failure")

    def fail():
        raise primary

    rig.external.hooks["claim_data"] = fail

    transport = LibUSBTransport(rig.session)
    client = make_client(transport)

    client.start()

    assert client.ready.wait(10)
    assert client.closed.wait(10)

    client.thread.join(5)

    assert not client.thread.is_alive()

    assert client.state is T.ERROR
    assert "open failure" in client.error

    assert client.active is None
    assert not client.queue

    assert not transport.is_open
    assert rig.external.disposed


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_worker_close_failure_finalizes(
    rig, exception_type
):

    primary = exception_type("close failure")

    def fail():
        raise primary

    transport = LibUSBTransport(rig.session)
    client = make_client(transport)

    rig.external.hooks["release_data"] = fail

    client.start()

    try:
        assert client.ready.wait(10)
        assert client.state is T.CONNECTED

    finally:
        stop_client(client)

    assert client.state is T.ERROR
    assert client.error

    assert client.active is None
    assert not client.queue

    assert not transport.is_open

    assert not rig.session.cleanup_complete
    assert rig.external.disposed

    rig.external.util.dispose_resources.assert_called_once()


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_worker_poll_failure_finalizes(
    rig, exception_type
):

    primary = exception_type("poll failure")

    transport = LibUSBTransport(rig.session)
    client = make_client(transport)

    original_poll = transport.poll
    called = Event()

    def fail():

        called.set()

        raise primary

    transport.poll = fail

    client.start()

    assert called.wait(10)
    assert client.closed.wait(10)

    client.thread.join(5)

    assert not client.thread.is_alive()

    assert client.state is T.ERROR
    assert "poll failure" in client.error

    assert client.active is None
    assert not client.queue

    assert rig.session.cleanup_complete
    assert rig.external.disposed


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_execute_preserves_partial_write_accounting(
    exception_type,
):

    primary = exception_type("uncertain write")

    transport = Mock(spec=Transport)

    transport.write.side_effect = [
        2,
        primary,
    ]

    client = make_client(transport)

    ticket = Mock()

    ticket.op.payload = b"abcd"
    ticket.receiver = None

    client.emit = Mock()

    with pytest.raises(exception_type) as caught:

        client._execute(ticket)

    assert caught.value is primary

    assert [
        call.args[0]
        for call in transport.write.call_args_list
    ] == [
        b"abcd\n",
        b"cd\n",
    ]

    ticket._advance.assert_called_once_with(
        S.FAILED,
        primary,
        bytes_written=2,
        write_attempted=True,
    )


def test_execute_resumes_only_confirmed_suffix():

    transport = Mock(spec=Transport)

    transport.write.side_effect = [2, 1, 2]

    client = make_client(transport)

    ticket = Mock()
    ticket.op.payload = b"abcd"
    ticket.receiver = None

    client.emit = Mock()

    client._execute(ticket)

    assert [
        call.args[0]
        for call in transport.write.call_args_list
    ] == [
        b"abcd\n",
        b"cd\n",
        b"d\n",
    ]

    transmitted = ticket._advance.call_args_list[0]

    assert transmitted.args == (S.TRANSMITTED,)

    assert transmitted.kwargs["bytes_written"] == 5

    assert transmitted.kwargs["write_attempted"] is True

    ticket._advance.assert_called_with(
        S.UNCONFIRMED
    )


@pytest.mark.parametrize(
    "result",
    [0, -1, 6, True, None, 1.5],
)
def test_execute_rejects_invalid_write_count(result):

    transport = Mock(spec=Transport)

    transport.write.return_value = result

    client = make_client(transport)

    ticket = Mock()
    ticket.op.payload = b"abcd"
    ticket.receiver = None

    client.emit = Mock()

    with pytest.raises(OSError):

        client._execute(ticket)

    transport.write.assert_called_once_with(
        b"abcd\n"
    )

    failed = ticket._advance.call_args

    assert failed.args[0] is S.FAILED
    assert failed.kwargs["bytes_written"] == 0


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_execute_receiver_failure_is_terminal(
    exception_type,
):

    transport = Mock(spec=Transport)

    transport.write.return_value = 5

    client = make_client(transport)

    primary = exception_type("receiver failure")

    ticket = Mock()

    ticket.op.payload = b"abcd"
    ticket.receiver.side_effect = primary

    client.emit = Mock()

    with pytest.raises(exception_type) as caught:

        client._execute(ticket)

    assert caught.value is primary

    failed = ticket._advance.call_args

    assert failed.args == (S.FAILED, primary)

    assert failed.kwargs["bytes_written"] == 5

    transport.write.assert_called_once()
    ticket.receiver.assert_called_once_with(transport)
