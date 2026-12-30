import pytest

from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import (
    Operation,
    TransportConfig,
)
from mac3_controller.core.models import (
    OperationKind as K,
)
from mac3_controller.core.models import (
    OperationPriority as P,
)
from mac3_controller.core.models import (
    OperationState as S,
)
from mac3_controller.transports.simulated import SimulatedTransport

cfg = TransportConfig(115200, True, False, inter_command_delay_s=0)


def test_fifo():
    transport = SimulatedTransport(max_write_size=1)
    c = SerialClient(transport, cfg, capacity=1)
    c.start()
    assert c.ready.wait(1)
    with c.lock:
        a = c.submit(Operation(K.KEY_DOWN, b"down", session_generation=1))
        assert c.submit(a.op).result.state == S.REJECTED
        b = c.submit(Operation(K.KEY_UP, b"up", P.CRITICAL, 1))
        assert c.submit(Operation(K.KEY_TAP, b"old")).result.state == S.REJECTED
    assert b.done.wait(1)
    assert a.result.state == b.result.state == S.UNCONFIRMED
    with pytest.raises(RuntimeError):
        a._advance(S.FAILED)
    c.stop()
    assert c.closed.wait(1)
    assert b"".join(transport.writes) == b"down\nup\n"


def test_no_progress():
    class Stuck(SimulatedTransport):
        def write(self, data):
            return 0

    c = SerialClient(Stuck(), cfg)
    c.start()
    assert c.ready.wait(1)
    t = c.submit(Operation(K.KEY_TAP, b"k 00", session_generation=1))
    assert c.closed.wait(1)
    assert t.result.state == S.FAILED and t.result.bytes_written == 0


def test_separators():
    for bad in (b"", b"\r", b" ", b"\n\n"):
        with pytest.raises(ValueError):
            TransportConfig(1, False, False, command_separator=bad)
    c = SerialClient(
        SimulatedTransport(),
        TransportConfig(1, False, False, command_separator=b"\r\n"),
    )
    c.start()
    assert c.ready.wait(1)
    assert (
        c.submit(Operation(K.TEXT, b"T a\ns", session_generation=1)).result.state
        == S.REJECTED
    )
    assert c.submit(Operation(K.TEXT, b"T a", session_generation=1)).done.wait(1)
    c.stop()
    assert c.closed.wait(1)
    assert c.transport.writes == (b"T a\r\n",)
