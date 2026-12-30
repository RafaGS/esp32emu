import threading
import time

import pytest

import mac3_controller.core.client as client_module

from mac3_controller.core.client import SerialClient
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import OperationState as S
from mac3_controller.core.models import TransportState as T

from test_hid_serialclient import (
    config,
    start,
    submit,
    close,
)


TOKEN = b"8F13A621B39C045E0000000000000001"
OK = b"EMUHID OK\n"


class Clock:
    def __init__(self):
        self.value = 100.0
        self.lock = threading.Lock()

    def __call__(self):
        with self.lock:
            return self.value

    def advance(self, delta):
        with self.lock:
            self.value += delta


def eventually(predicate, timeout=3.0):
    deadline = time.monotonic() + timeout

    while time.monotonic() < deadline:
        if predicate():
            return

        time.sleep(0.002)

    assert predicate(), "condition not reached"


class RenewalTransport:
    def __init__(self):
        self.lock = threading.RLock()
        self.commands = []
        self.threads = set()
        self.pending = bytearray()
        self.held = set()
        self.opened = False
        self.closed = False
        self.renewal_error = None
        self.renewal_entered = threading.Event()
        self.renewal_gate = threading.Event()
        self.renewal_gate.set()
        self.read_gate = threading.Event()
        self.read_gate.set()
        self.read_entered = threading.Event()
        self.active_session = False

    def record_thread(self):
        with self.lock:
            self.threads.add(threading.get_ident())

    def open(self):
        self.record_thread()
        self.opened = True

    def close(self):
        self.record_thread()
        self.closed = True

    def poll(self):
        self.record_thread()

    def write(self, data):
        self.record_thread()

        assert self.opened
        assert not self.closed
        assert data.endswith(b"\n")

        fields = data.strip().split()

        assert fields[0] == b"H"

        op = fields[1]

        with self.lock:
            self.commands.append(op)

        if op == b"P":
            self.renewal_entered.set()

            assert self.renewal_gate.wait(3.0)

            if self.renewal_error == "lost":
                raise OSError("uncertain renewal")

        with self.lock:
            if op == b"?":
                reply = b"EMUHID VERSION 1 MANAGED\n"

            elif op == b"B":
                self.active_session = True
                reply = b"EMUHID SESSION " + TOKEN + b"\n"

            else:
                assert self.active_session
                assert fields[2] == TOKEN

                reply = OK

                if op == b"D":
                    self.held.add(int(fields[3], 16))

                elif op == b"U":
                    self.held.discard(int(fields[3], 16))

                elif op == b"R":
                    self.held.clear()

                elif op == b"E":
                    self.held.clear()
                    self.active_session = False

                elif op == b"P":
                    if self.renewal_error == "remote":
                        reply = b"EMUHID ERROR STALE_SESSION\n"

                    elif self.renewal_error == "malformed":
                        reply = b"EMUHID INVALID_RESPONSE\n"

                    elif self.renewal_error == "lost_reply":
                        reply = b""

                else:
                    raise AssertionError(fields)

            self.pending.extend(reply)

        return len(data)

    def read(self, size):
        self.record_thread()
        self.read_entered.set()

        assert self.read_gate.wait(3.0)

        with self.lock:
            data = bytes(self.pending[:size])
            del self.pending[:size]

        return data

    def count(self, op):
        with self.lock:
            return self.commands.count(op)

    def history(self):
        with self.lock:
            return tuple(self.commands)


@pytest.fixture
def rig(monkeypatch):
    clock = Clock()
    monkeypatch.setattr(client_module, "monotonic", clock)

    resources = []

    def create(*, capacity=16, reserve=128, delay=0.0):
        from dataclasses import replace

        transport = RenewalTransport()

        cfg = replace(
            config(b"\n"),
            inter_command_delay_s=delay,
        )

        client = SerialClient(
            transport,
            cfg,
            capacity=capacity,
            reserve=reserve,
            managed_hid=True,
            stream_boundary_confirmed=True,
        )

        resources.append((client, transport))

        start(client)

        return client, transport, clock

    yield create

    for client, transport in reversed(resources):
        transport.renewal_gate.set()
        transport.read_gate.set()

        client.stop()
        client.closed.wait(4.0)
        client.thread.join(4.0)

        assert not client.thread.is_alive()
        assert transport.closed


def activate(client):
    submit(client, H.CAPABILITIES)
    submit(client, H.BEGIN)


def advance(client, clock, delta):
    clock.advance(delta)

    with client.lock:
        client.lock.notify_all()


def wait_renewal(client, transport, count):
    eventually(lambda: transport.count(b"P") >= count)

    eventually(
        lambda: client.active is None
        and not client._hid_session.pending
    )

    assert transport.count(b"P") == count
    assert client.state is T.CONNECTED


def test_no_renewal_before_begin(rig):
    client, transport, clock = rig()

    submit(client, H.CAPABILITIES)

    advance(client, clock, 30.0)

    time.sleep(0.08)

    assert transport.history() == (b"?",)
    assert client.state is T.CONNECTED


def test_idle_renewal_exact_boundary(rig):
    client, transport, clock = rig()

    activate(client)

    advance(client, clock, 0.999)

    time.sleep(0.08)

    assert transport.count(b"P") == 0

    advance(client, clock, 0.0011)

    wait_renewal(client, transport, 1)


def test_consecutive_renewals_preserve_keys(rig):
    client, transport, clock = rig()

    activate(client)
    submit(client, H.DOWN, 4)
    submit(client, H.DOWN, 0xE1)

    for count in range(1, 41):
        advance(client, clock, 1.01)
        wait_renewal(client, transport, count)

        assert transport.held == {4, 0xE1}
        assert client._hid_session.held == {4, 0xE1}

    submit(client, H.UP, 4)
    submit(client, H.END)

    assert not transport.held
    assert transport.count(b"P") == 40


def test_no_renewal_after_end(rig):
    client, transport, clock = rig()

    activate(client)
    submit(client, H.END)

    advance(client, clock, 30.0)

    time.sleep(0.08)

    assert transport.count(b"P") == 0
    assert client.state is T.CONNECTED


def test_explicit_renewal_reschedules_automatic(rig):
    client, transport, clock = rig()

    activate(client)

    advance(client, clock, 0.75)
    submit(client, H.RENEW)

    assert transport.count(b"P") == 1

    advance(client, clock, 0.75)

    time.sleep(0.08)

    assert transport.count(b"P") == 1

    advance(client, clock, 0.26)

    wait_renewal(client, transport, 2)


def test_ordinary_traffic_does_not_reschedule(rig):
    client, transport, clock = rig()

    activate(client)

    advance(client, clock, 0.75)
    submit(client, H.DOWN, 4)

    advance(client, clock, 0.26)

    wait_renewal(client, transport, 1)

    assert transport.held == {4}


def test_renewal_outside_queue_and_fifo(rig):
    client, transport, clock = rig(capacity=2, reserve=2)

    activate(client)

    transport.renewal_gate.clear()

    advance(client, clock, 1.01)

    assert transport.renewal_entered.wait(3.0)

    first = client.submit_hid(H.DOWN, usage=4)
    second = client.submit_hid(H.DOWN, usage=5)
    rejected = client.submit_hid(H.DOWN, usage=6)
    release = client.submit_hid(H.UP, usage=4)
    end = client.submit_hid(H.END)

    assert rejected.result.state is S.REJECTED

    with client.lock:
        assert len(client.queue) == 4

    transport.renewal_gate.set()

    for ticket in (first, second, release, end):
        assert ticket.done.wait(3.0)
        assert ticket.result.state is S.ACKNOWLEDGED

    assert transport.history() == (
        b"?", b"B", b"P", b"D", b"D", b"U", b"E",
    )


def test_stop_during_renewal(rig):
    client, transport, clock = rig()

    activate(client)

    transport.renewal_gate.clear()

    advance(client, clock, 1.01)

    assert transport.renewal_entered.wait(3.0)

    queued = client.submit_hid(H.DOWN, usage=4)

    client.stop()

    assert queued.done.wait(3.0)
    assert queued.result.state is S.REJECTED

    transport.renewal_gate.set()

    assert client.closed.wait(3.0)

    assert transport.history() == (b"?", b"B", b"P")
    assert transport.count(b"P") == 1


@pytest.mark.parametrize(
    "failure",
    ["lost", "remote", "malformed", "lost_reply"],
)
def test_renewal_failure_no_retry(rig, failure):
    client, transport, clock = rig()

    activate(client)

    transport.renewal_error = failure

    advance(client, clock, 1.01)

    assert client.closed.wait(5.0)

    assert client.state is T.ERROR
    assert transport.count(b"P") == 1

    advance(client, clock, 30.0)

    assert transport.count(b"P") == 1


def test_expired_before_renewal(rig):
    client, transport, clock = rig()

    activate(client)

    advance(client, clock, 15.0)

    assert client.closed.wait(3.0)

    assert client.state is T.ERROR
    assert transport.count(b"P") == 0


def test_clock_rollback(rig):
    client, transport, clock = rig()

    activate(client)

    advance(client, clock, -1.0)

    assert client.closed.wait(3.0)

    assert client.state is T.ERROR
    assert transport.count(b"P") == 0


def test_single_transport_worker(rig):
    client, transport, clock = rig()

    activate(client)

    for count in range(1, 11):
        advance(client, clock, 1.01)
        wait_renewal(client, transport, count)

    client.stop()

    assert client.closed.wait(3.0)

    assert transport.threads == {client.thread.ident}


def test_blocked_idle_read_prevents_timely_renewal(rig):
    client, transport, clock = rig()

    activate(client)

    transport.read_entered.clear()
    transport.read_gate.clear()

    assert transport.read_entered.wait(3.0)

    advance(client, clock, 15.0)

    assert transport.count(b"P") == 0

    transport.read_gate.set()

    assert client.closed.wait(3.0)
    assert client.state is T.ERROR
    assert transport.count(b"P") == 0


@pytest.mark.parametrize("delay", [1.0, 1.5, 2.0])
def test_external_queue_must_not_starve(rig, delay):
    client, transport, clock = rig(delay=delay)

    submit(client, H.CAPABILITIES)

    eventually(lambda: client.active is None)

    begin = client.submit_hid(H.BEGIN)

    advance(client, clock, delay + 0.01)

    assert begin.done.wait(3.0)
    assert begin.result.state is S.ACKNOWLEDGED

    eventually(lambda: client.active is None)

    external = client.submit_hid(H.DOWN, usage=4)

    for _ in range(8):
        advance(client, clock, delay + 0.01)

        time.sleep(0.08)

        if external.done.is_set():
            break

    assert external.done.is_set(), (
        "External operation starved by automatic renewal",
        delay,
        transport.history(),
    )

    assert external.result.state is S.ACKNOWLEDGED
