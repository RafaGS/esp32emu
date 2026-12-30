import pytest

from mac3_controller.core.errors import TransportLost
from mac3_controller.transports.simulated import SimulatedTransport


def test_write_and_read():
    transport = SimulatedTransport()
    transport.open()
    assert transport.write(b"k 00\n") == 5
    assert transport.writes == (b"k 00\n",)
    transport.inject_rx(b"abcdef")
    assert transport.read(2) == b"ab"
    assert transport.read(8) == b"cdef"


def test_fragmented_receive():
    transport = SimulatedTransport()
    transport.open()
    transport.inject_rx(b"abcdef", chunks=(1, 2, 3))
    assert transport.read() == b"a"
    assert transport.read() == b"bc"
    assert transport.read() == b"def"


def test_write_failure_disconnects():
    transport = SimulatedTransport()
    transport.open()
    transport.fail_next_write()
    with pytest.raises(TransportLost):
        transport.write(b"x")
    assert not transport.is_open


def test_closed_transport_rejects_io():
    transport = SimulatedTransport()
    with pytest.raises(TransportLost):
        transport.read()


def test_session():
    from mac3_controller.transports.base import Transport

    t = SimulatedTransport()
    assert isinstance(t, Transport)
    t.open()
    t.inject_rx(b"old")
    t.close()
    t.open()
    assert not t.read()
