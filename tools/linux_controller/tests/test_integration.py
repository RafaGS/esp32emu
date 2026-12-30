import struct
from threading import Event

import pytest

from mac3_controller.connection import ConnectionManager
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import (
    DeviceState as D,
)
from mac3_controller.core.models import (
    Operation,
    TransportConfig,
)
from mac3_controller.core.models import (
    OperationKind as K,
)
from mac3_controller.core.models import (
    OperationState as S,
)
from mac3_controller.core.models import (
    TransportState as T,
)
from mac3_controller.inputs import InputEngine
from mac3_controller.pointer import delta
from mac3_controller.profile import Mac3Profile
from mac3_controller.screen import ScreenCapture
from mac3_controller.simulator import Mac3Simulator, dump
from mac3_controller.transports.simulated import SimulatedTransport

cfg = TransportConfig(1, False, False, inter_command_delay_s=0)


def start(t):
    c = SerialClient(t, cfg)
    c.start()
    assert c.ready.wait(1)
    return c


class Gate(Mac3Simulator):
    def __init__(self, response):
        super().__init__(response, max_write_size=1, fragment=2)
        self.receiving = Event()
        self.resume = Event()

    def read(self, size=4096):
        if size == 65536:
            self.receiving.set()
            assert self.resume.wait(2)
        return super().read(size)


@pytest.mark.parametrize("fail", [True, False])
@pytest.mark.parametrize("shutdown", [True, False])
def test_exclusive(fail, shutdown):
    t = Gate(b"EMUSCREEN END\n" if fail else dump(3, 3))
    c = start(t)
    e = InputEngine(c, Mac3Profile(), [])
    e.keyboard.hold("A", 1)
    e.mouse.button(True)
    e.mouse.move(5, 5)
    ticket = e.capture()
    assert t.receiving.wait(1)
    ticket.cancel()
    assert e.keyboard.leases and e.mouse.pressed
    with pytest.raises(ValueError):
        e.keyboard.tap("Q")
    if shutdown:
        e.shutdown()
        c.stop()
    else:
        e.keyboard.release("A", 1)
        e.mouse.button(False)
    before = b"K 00 1\nm 0 0 1\ns\n"
    assert b"".join(t.writes) == before
    release = e.pending[-1][0]
    t.resume.set()
    assert release.done.wait(1)
    assert ticket.frame is None
    e.poll()
    if fail:
        assert c.closed.wait(1)
        assert c.state == T.ERROR and e.warnings
        assert b"".join(t.writes) == before
        assert release.result.state == S.REJECTED
    else:
        assert ticket.result.state == S.ACKNOWLEDGED
        assert b"".join(t.writes) == before + (
            b"m 0 0 0\nK 00 0\n" if shutdown else b"K 00 0\nm 0 0 0\n"
        )
        c.stop()
        assert c.closed.wait(1)


def test_manager():
    m = ConnectionManager()
    events = []
    t = Mac3Simulator(dump(16, 12), fragment=3)
    m.connect("demo", events.append, t)
    c = m.client
    assert c.ready.wait(1)
    m.poll()
    assert m.device == D.UNCONFIRMED
    with pytest.raises(ValueError):
        m.select(Mac3Profile())
    capture = m.inputs.capture()
    assert capture.done.wait(1)
    m.poll()
    assert m.device == D.AVAILABLE and capture.frame.width == 16
    m.disconnect()
    assert c.closed.wait(1)
    t.inject_rx(b"bad")
    m.connect("demo", events.append, t)
    assert m.client.ready.wait(1)
    assert m.client.submit(capture.op, ScreenCapture()).result.state == S.REJECTED
    assert m.inputs.capture().done.wait(1)
    m.disconnect()
    assert m.client.closed.wait(1)
    assert m.state == T.DISCONNECTED and events


@pytest.mark.parametrize("offset", [0, 1])
def test_write_failure(offset):
    class Fault(SimulatedTransport):
        def write(self, data):
            if len(self.writes) == offset:
                self.fail_next_write()
            return super().write(data)

    c = start(Fault(max_write_size=1))
    e = InputEngine(c, Mac3Profile(), [])
    with c.lock:
        e.keyboard.hold("A", 0)
        down = e.pending[0][0]
        up = e.keyboard.release("A", 0)
    assert c.closed.wait(1)
    e.poll()
    assert down.result.bytes_written == offset and down.result.write_attempted
    assert down.result.state == S.FAILED and up.result.state == S.REJECTED
    assert e.warnings and c.state == T.ERROR


def test_close_failure():
    class Fault(SimulatedTransport):
        def close(self):
            super().close()
            raise OSError("close")

    c = start(Fault())
    c.stop()
    assert c.closed.wait(1) and c.state == T.ERROR and c.error == "close"


def test_read_failure():
    c = start(SimulatedTransport())
    c.transport.fail_next_read()
    assert c.closed.wait(1) and c.state == T.ERROR


def test_timeout():
    c = start(Mac3Simulator(b"EMUSCREEN 1 1 1\nAAAA\n"))
    with c.lock:
        cap = c.submit(
            Operation(K.CAPTURE, b"s", session_generation=1),
            ScreenCapture(timeout=0.01),
        )
        next_op = c.submit(Operation(K.KEY_TAP, b"k 00", session_generation=1))
    assert c.closed.wait(1)
    assert cap.result.error_code == "CAPTURE_TIMEOUT" and cap.result.transmitted_at
    assert next_op.result.state == S.REJECTED and c.transport.writes == (b"s\n",)


def test_raw_motion():
    data = bytearray(22)
    struct.pack_into("=H", data, 12, 1)
    data += bytes([3, 0, 0, 0]) + bytes(16) + struct.pack("=iIiI", -3, 2**31, 4, 0)
    assert delta(data) == [-2.5, 4]


def test_demo_tk():
    import tkinter as tk

    from mac3_controller.ui import MainWindow

    try:
        root = tk.Tk()
    except tk.TclError as exc:
        pytest.skip(str(exc))
    app = MainWindow(root, True)
    assert app.manager.client.ready.wait(1)
    app.capture()
    assert app.ticket.done.wait(2)
    root.after(100, app.close)
    root.after(3000, root.quit)
    root.mainloop()
    assert app.viewer.image.size == (320, 200)
    assert app.manager.client.closed.is_set()


def test_pyserial_pty():
    """Only a kernel-created pseudoterminal, never a hardware path."""
    import os
    import select

    from mac3_controller.transports.serial import PySerialTransport

    master, slave = os.openpty()
    try:
        config = TransportConfig(
            115200, True, False, read_timeout_s=0.02, inter_command_delay_s=0
        )
        t = PySerialTransport(os.ttyname(slave), config)
        c = SerialClient(t, config)
        c.start()
        assert c.ready.wait(1) and c.state == T.CONNECTED, c.error
        cap = c.submit(
            Operation(K.CAPTURE, b"s", session_generation=1), ScreenCapture(timeout=1)
        )
        assert select.select([master], [], [], 1)[0]
        assert os.read(master, 20) == b"s\n"
        os.write(master, dump(13, 2))
        assert cap.done.wait(2)
        assert cap.frame.width == 13
        c.stop()
        assert c.closed.wait(1) and not t.is_open
    finally:
        os.close(master)
        os.close(slave)


def test_open_failure():
    class Fault(SimulatedTransport):
        def open(self):
            raise OSError("open")

    c = start(Fault())
    assert c.closed.wait(1) and c.state == T.ERROR


def test_close_while_opening():
    entered = Event()
    resume = Event()

    class Slow(SimulatedTransport):
        def open(self):
            entered.set()
            assert resume.wait(2)
            super().open()

    c = SerialClient(Slow(), cfg)
    c.start()
    assert entered.wait(1)
    c.stop()
    resume.set()
    assert c.closed.wait(1) and not c.transport.is_open
    assert c.state == T.DISCONNECTED


def test_no_idle_replay():
    t = Mac3Simulator(dump(1, 1))
    c = start(t)
    e = InputEngine(c, Mac3Profile(), [])
    with c.lock:
        e.mouse.move(99, 5)
        move = e.mouse.flush()
        ticket = e.capture()
    assert ticket.done.wait(1) and move.result.state == S.REJECTED
    assert t.writes == (b"s\n",)
    c.stop()
    assert c.closed.wait(1)


def test_reconnect_after_truncated_simulated_capture():
    class ShortProfile(Mac3Profile):
        def capture(self):
            return b"s", ScreenCapture(timeout=0.05)

    manager = ConnectionManager()
    manager.select(ShortProfile())
    t = Mac3Simulator(b"EMUSCREEN 1 1 1\nAAA=\n")
    manager.connect("demo", lambda event: None, t)
    old = manager.client
    assert old.ready.wait(1)
    ticket = manager.inputs.capture()
    assert old.closed.wait(2)
    assert ticket.result.error_code == "CAPTURE_TIMEOUT" and old.state == T.ERROR
    assert ticket.frame is None
    t.inject_rx(b"EMUSCREEN END\n")
    t.response = dump(2, 1)
    manager.connect("demo", lambda event: None, t)
    try:
        assert manager.client.ready.wait(1)
        assert (
            manager.client.submit(ticket.op, ScreenCapture()).result.state == S.REJECTED
        )
        fresh = manager.inputs.capture()
        assert fresh.done.wait(1) and fresh.frame.width == 2
        assert t.writes == (b"s\n", b"s\n")
    finally:
        manager.disconnect()
        assert manager.client.closed.wait(1)
