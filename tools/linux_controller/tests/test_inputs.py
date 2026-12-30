import pytest

from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import OperationState as S
from mac3_controller.core.models import TransportConfig
from mac3_controller.inputs import InputEngine
from mac3_controller.profile import Mac3Profile
from mac3_controller.transports.simulated import SimulatedTransport


@pytest.fixture
def engine():
    c = SerialClient(
        SimulatedTransport(), TransportConfig(1, False, False, inter_command_delay_s=0)
    )
    c.start()
    assert c.ready.wait(1)
    yield InputEngine(c, Mac3Profile(), [])
    c.stop()
    assert c.closed.wait(2)


def test_leases(engine):
    k = engine.keyboard
    k.hold("Shift", 1)
    k.hold("RShift", 2)
    k.combo(["Shift", "Command"], "A")
    k.release("Shift", 1)
    with pytest.raises(ValueError):
        k.text("a")
    assert k.release("RShift", 2).done.wait(1)
    engine.poll()
    assert engine.client.transport.writes == (
        b"K 38 1\n",
        b"K 37 1\n",
        b"k 00\n",
        b"K 37 0\n",
        b"K 38 0\n",
    )
    assert not engine.transmitted and engine.confirmed is None


def test_focus(engine):
    with engine.client.lock:
        a = engine.keyboard.tap("A")
        engine.keyboard.hold("B", 1)
        engine.focus(False)
        assert a.result.state == S.REJECTED
        with pytest.raises(ValueError):
            engine.keyboard.tap("C")
    engine.client.stop()
    assert engine.client.closed.wait(1)
    assert engine.client.transport.writes == ()


def test_click(engine):
    m = engine.mouse
    m.move(1, 2)
    m.move(3, 4)
    m.button(True)
    m.move(-1, 0)
    m.button(False)
    assert engine.pending[-1][0].done.wait(1)
    assert engine.client.transport.writes == (
        b"m 4 6 0\n",
        b"m 0 0 1\n",
        b"m -1 0 1\n",
        b"m 0 0 0\n",
    )


def test_revoked_pair(engine):
    with engine.client.lock:
        engine.mouse.button(True)
        engine.mouse.button(False)
        engine.keyboard.combo(["Command"], "A")
        engine.focus(False)
    engine.client.stop()
    assert engine.client.closed.wait(1)
    engine.poll()
    assert not engine.client.transport.writes and not engine.warnings


def test_sent_then_blur(engine):
    engine.keyboard.hold("A", 1)
    assert engine.pending[0][0].done.wait(1)
    engine.poll()
    assert engine.transmitted == {"A"}
    engine.focus(False)
    assert engine.pending[0][0].done.wait(1)
    engine.poll()
    assert engine.client.transport.writes == (b"K 00 1\n", b"K 00 0\n")
    assert not engine.transmitted
