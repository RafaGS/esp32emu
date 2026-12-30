import ctypes as C
import os
import threading
import time

from dataclasses import replace

import pytest

import mac3_controller.core.client as client_module

from mac3_controller.core.client import SerialClient
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import OperationState as S
from mac3_controller.core.models import TransportState as T
from mac3_controller.transports.base import Transport

from test_hid_serialclient import config
from test_hid_automatic_renewal import eventually


class NativeRuntime:
    def __init__(self):
        self.lib = C.CDLL(os.environ["HID_RUNTIME_LIBRARY"])
        self.lock = threading.RLock()

        self.bind("init", [C.c_int, C.c_int], None)
        self.bind("advance", [C.c_uint64], None)
        self.bind("mode", [C.c_uint], None)
        self.bind("observed", [C.c_uint], C.c_uint)
        self.bind("edges", [], C.c_uint)
        self.bind("calls", [], C.c_uint)
        self.bind("session", [], C.c_uint64)
        self.bind("now_us", [], C.c_uint64)
        self.bind("last_activity_us", [], C.c_uint64)
        self.bind("leave", [], None)
        self.bind("enter", [], None)
        self.bind("clean", [], None)
        self.bind("publish", [], None)
        self.bind("service", [], None)

        self.bind(
            "physical",
            [C.POINTER(C.c_uint8), C.c_size_t],
            C.c_int,
        )

        self.bind(
            "exchange",
            [
                C.c_char_p,
                C.c_size_t,
                C.POINTER(C.c_char),
                C.c_size_t,
            ],
            C.c_int,
        )

    def bind(self, name, args, result):
        fn = getattr(self.lib, "bridge_" + name)
        fn.argtypes = args
        fn.restype = result

    def call(self, name, *args):
        with self.lock:
            return getattr(self.lib, "bridge_" + name)(*args)

    def clock(self):
        return self.call("now_us") / 1_000_000

    def advance(self, microseconds):
        assert type(microseconds) is int
        assert microseconds >= 0
        self.call("advance", microseconds)

    def exchange(self, line):
        assert b"\n" not in line
        assert b"\r" not in line

        output = C.create_string_buffer(256)

        n = self.call(
            "exchange",
            line,
            len(line),
            output,
            len(output),
        )

        assert 0 < n < len(output)

        result = output.raw[:n]

        assert result.endswith(b"\n")
        assert result.count(b"\n") == 1

        return result

    def physical(self, *usages):
        report = (C.c_uint8 * len(usages))(*usages)

        assert self.call(
            "physical",
            report,
            len(usages),
        ) == 1


class NativeTransport(Transport):
    def __init__(
        self,
        runtime,
        *,
        write_limit=4096,
        read_limit=4096,
        publish=True,
        running=True,
    ):
        self.runtime = runtime
        self.lock = threading.RLock()
        self.write_limit = write_limit
        self.read_limit = read_limit
        self.publish = publish
        self.running = running
        self.opened = False
        self.threads = set()
        self.input = bytearray()
        self.output = bytearray()
        self.commands = []
        self.responses = []
        self.write_calls = 0
        self.read_calls = 0
        self.lose_reply = None

    def record(self):
        self.threads.add(threading.get_ident())

    @property
    def is_open(self):
        return self.opened

    def open(self):
        with self.lock:
            self.record()
            assert not self.opened

            self.runtime.call(
                "init",
                int(self.publish),
                int(self.running),
            )

            self.opened = True

    def close(self):
        with self.lock:
            self.record()
            self.opened = False

            # Deliberately do not release keys or reset the
            # runtime. Remote expiry must do that independently.

    def write(self, data):
        with self.lock:
            self.record()
            assert self.opened
            assert data

            self.write_calls += 1

            n = min(len(data), self.write_limit)

            self.input.extend(data[:n])

            if b"\n" in self.input:
                assert self.input.count(b"\n") == 1
                assert self.input.endswith(b"\n")

                line = bytes(self.input[:-1])
                line = line.removesuffix(b"\r")
                self.input.clear()

                reply = self.runtime.exchange(line)

                self.commands.append(line)
                self.responses.append(reply)

                operation = line.split()[1]

                if operation != self.lose_reply:
                    self.output.extend(reply)

            return n

    def read(self, size=4096):
        with self.lock:
            self.record()
            assert self.opened

            self.read_calls += 1

            n = min(size, self.read_limit, len(self.output))

            data = bytes(self.output[:n])
            del self.output[:n]

        if not data:
            time.sleep(0.001)

        return data

    def history(self):
        with self.lock:
            return tuple(
                line.split()[1]
                for line in self.commands
            )

    def response_history(self):
        with self.lock:
            return tuple(self.responses)


def idle(client):
    eventually(
        lambda: client.active is None
        and client._hid_session.pending is None
    )


def send(client, operation, usage=None, expected=S.ACKNOWLEDGED):
    ticket = client.submit_hid(operation, usage=usage)

    assert ticket.done.wait(5.0)
    assert ticket.result.state is expected, ticket.result

    if expected is S.ACKNOWLEDGED:
        idle(client)

    return ticket


def advance(client, runtime, microseconds):
    with client.lock:
        runtime.advance(microseconds)
        client.lock.notify_all()


def activate(client):
    send(client, H.CAPABILITIES)
    ticket = send(client, H.BEGIN)

    assert ticket.hid_response.token.session_id > 0

    return ticket.hid_response.token


def stop(client):
    client.stop()

    assert client.closed.wait(5.0)

    client.thread.join(5.0)

    assert not client.thread.is_alive()


@pytest.fixture
def rig(monkeypatch):
    resources = []

    def create(
        *,
        delay=0.0,
        separator=b"\n",
        **kwargs,
    ):
        runtime = NativeRuntime()

        monkeypatch.setattr(
            client_module,
            "monotonic",
            runtime.clock,
        )

        transport = NativeTransport(runtime, **kwargs)

        cfg = replace(
            config(separator),
            inter_command_delay_s=delay,
        )

        client = SerialClient(
            transport,
            cfg,
            managed_hid=True,
            stream_boundary_confirmed=True,
        )

        resources.append((client, transport, runtime))

        client.start()

        assert client.ready.wait(5.0)
        assert client.state is T.CONNECTED

        return client, transport, runtime

    yield create

    for client, transport, runtime in resources:
        stop(client)

        assert transport.threads == {client.thread.ident}

        runtime.call("leave")
        runtime.call("clean")


@pytest.mark.parametrize(
    "separator,write_limit,read_limit",
    [
        (b"\n", 4096, 4096),
        (b"\n", 1, 1),
        (b"\r\n", 3, 2),
    ],
)
def test_all_operations(
    rig,
    separator,
    write_limit,
    read_limit,
):
    c, t, r = rig(
        separator=separator,
        write_limit=write_limit,
        read_limit=read_limit,
    )

    token = activate(c)

    assert r.call("session") == token.session_id

    send(c, H.DOWN, 4)
    assert r.call("observed", 4)

    send(c, H.DOWN, 4)
    assert r.call("edges") == 1

    send(c, H.UP, 4)
    assert not r.call("observed", 4)

    send(c, H.UP, 4)
    assert r.call("edges") == 2

    send(c, H.DOWN, 0xE1)
    assert r.call("observed", 0xE1)

    activity = r.call("last_activity_us")

    send(c, H.RENEW)

    assert r.call("last_activity_us") > activity

    send(c, H.RELEASE)

    assert not r.call("observed", 0xE1)
    assert r.call("session") == token.session_id

    send(c, H.END)

    r.call("clean")

    assert t.history() == (
        b"?", b"B", b"D", b"D",
        b"U", b"U", b"D", b"P", b"R", b"E",
    )

    assert r.call("edges") == 4

    if write_limit == 1:
        assert t.write_calls > len(t.history())

    if read_limit == 1:
        assert t.read_calls > len(t.history())

    second = send(c, H.BEGIN).hid_response.token

    assert second.boot_id == token.boot_id
    assert second.session_id > token.session_id

    send(c, H.END)
    r.call("clean")


def test_automatic_renewal_keeps_native_session(rig):
    c, t, r = rig()

    token = activate(c)

    send(c, H.DOWN, 4)

    started = r.call("now_us")

    for i in range(40):
        previous_activity = r.call("last_activity_us")

        advance(c, r, 1_000_000)

        eventually(
            lambda: t.history().count(b"P") == i + 1
        )

        idle(c)

        assert r.call("session") == token.session_id
        assert r.call("observed", 4)
        assert r.call("edges") == 1

        assert (
            r.call("last_activity_us")
            > previous_activity
        )

    assert r.call("now_us") - started >= 40_000_000

    send(c, H.END)

    assert r.call("edges") == 2
    r.call("clean")


def test_disconnect_native_exact_expiry(rig):
    c, t, r = rig()

    activate(c)

    send(c, H.DOWN, 4)

    stop(c)

    before = t.history()

    deadline = (
        r.call("last_activity_us")
        + 15_000_000
    )

    remaining = deadline - r.call("now_us")

    assert remaining > 1

    r.advance(remaining - 1)

    assert r.call("session") != 0
    assert r.call("observed", 4)

    r.advance(1)

    assert r.call("session") == 0
    assert not r.call("observed", 4)

    assert r.call("edges") == 2
    assert t.history() == before

    r.call("clean")


def test_expiry_preserves_physical_ownership(rig):
    c, t, r = rig()

    activate(c)

    r.physical(4, 5)

    send(c, H.DOWN, 4)
    send(c, H.DOWN, 6)

    assert r.call("edges") == 3

    stop(c)

    remaining = (
        r.call("last_activity_us")
        + 15_000_000
        - r.call("now_us")
    )

    assert remaining > 0

    r.advance(remaining)

    assert r.call("session") == 0

    assert r.call("observed", 4)
    assert r.call("observed", 5)
    assert not r.call("observed", 6)

    assert r.call("edges") == 4

    r.physical()

    assert r.call("edges") == 6

    r.call("clean")


def test_admission_not_ready_then_explicit_begin(rig):
    c, t, r = rig(publish=False)

    send(c, H.CAPABILITIES)

    ticket = send(
        c,
        H.BEGIN,
        expected=S.FAILED,
    )

    assert ticket.hid_response.error.value == "NOT_READY"

    idle(c)

    assert c.state is T.CONNECTED
    assert r.call("session") == 0

    assert t.history() == (b"?", b"B")

    r.call("publish")

    send(c, H.BEGIN)
    send(c, H.END)

    assert t.history() == (
        b"?", b"B", b"B", b"E",
    )

    r.call("clean")


def test_runtime_leave_invalidates_session(rig):
    c, t, r = rig()

    activate(c)
    send(c, H.DOWN, 4)

    r.call("leave")

    assert not r.call("observed", 4)
    assert r.call("session") == 0

    send(c, H.UP, 4, expected=S.FAILED)

    assert c.closed.wait(5.0)
    assert c.state is T.ERROR

    assert t.history().count(b"U") == 1

    r.call("clean")


@pytest.mark.parametrize("operation", [H.DOWN, H.RENEW])
def test_lost_reply_never_replayed(rig, operation):
    c, t, r = rig()

    activate(c)

    if operation is H.RENEW:
        send(c, H.DOWN, 4)

    t.lose_reply = operation.value.encode("ascii")

    ticket = send(
        c,
        operation,
        usage=4 if operation is H.DOWN else None,
        expected=S.FAILED,
    )

    assert ticket.result.write_attempted
    assert ticket.result.bytes_written > 0

    assert c.closed.wait(5.0)
    assert c.state is T.ERROR

    assert r.call("observed", 4)

    before = t.history()

    assert before.count(t.lose_reply) == 1

    remaining = (
        r.call("last_activity_us")
        + 15_000_000
        - r.call("now_us")
    )

    assert remaining > 0

    r.advance(remaining)

    assert t.history() == before

    r.call("clean")


def test_lost_automatic_renewal_never_replayed(rig):
    c, t, r = rig()

    activate(c)
    send(c, H.DOWN, 4)

    t.lose_reply = b"P"

    previous_activity = r.call("last_activity_us")

    advance(c, r, 1_000_000)

    assert c.closed.wait(5.0)
    assert c.state is T.ERROR

    assert t.history().count(b"P") == 1

    assert r.call("last_activity_us") > previous_activity
    assert r.call("observed", 4)

    before = t.history()

    remaining = (
        r.call("last_activity_us")
        + 15_000_000
        - r.call("now_us")
    )

    r.advance(remaining)

    assert t.history() == before

    r.call("clean")


@pytest.mark.parametrize("mode", [1, 2])
def test_native_requester_uncertain_timeout(rig, mode):
    c, t, r = rig()

    activate(c)
    send(c, H.DOWN, 4)

    r.call("mode", mode)

    ticket = send(
        c,
        H.DOWN,
        5,
        expected=S.FAILED,
    )

    assert ticket.hid_response.error.value == "TIMEOUT_UNCERTAIN"

    assert c.closed.wait(5.0)
    assert c.state is T.ERROR

    assert t.history().count(b"D") == 2

    before = t.history()

    r.call("mode", 0)
    r.call("service")

    assert t.history() == before

    r.call("clean")


@pytest.mark.parametrize("delay", [1.0, 3.0, 7.0])
def test_native_scheduler_fairness(rig, delay):
    c, t, r = rig(delay=delay)

    # Cross the floating-point scheduler deadline by 1 us.
    # Do not change the native lease or production scheduler.
    delta = int(delay * 1_000_000) + 1

    send(c, H.CAPABILITIES)

    advance(c, r, delta)

    send(c, H.BEGIN)

    operations = []

    for usage in range(4, 12):
        operations.append((H.DOWN, usage))
        operations.append((H.UP, usage))

    operations.append((H.END, None))

    tickets = [
        c.submit_hid(op, usage=usage)
        for op, usage in operations
    ]

    expected = [
        op.value.encode("ascii")
        for op, _ in operations
    ]

    external = []
    previous_renewal = False

    for _ in range(2 * len(tickets) + 2):
        before = len(t.history())

        advance(c, r, delta)

        eventually(
            lambda: len(t.history()) > before
            or c.closed.is_set()
        )

        assert not c.closed.is_set(), c.error

        idle(c)

        history = t.history()

        assert len(history) == before + 1

        operation = history[-1]

        if operation == b"P":
            assert not previous_renewal
            previous_renewal = True
        else:
            previous_renewal = False

            external.append(operation)

            index = len(external) - 1

            assert operation == expected[index]
            assert tickets[index].done.is_set()
            assert tickets[index].result.state is S.ACKNOWLEDGED

        if len(external) == len(expected):
            break

    assert external == expected

    assert all(
        ticket.result.state is S.ACKNOWLEDGED
        for ticket in tickets
    )

    assert r.call("edges") == 16

    r.call("clean")
