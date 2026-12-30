from collections import deque
from threading import get_ident
from time import sleep

import pytest

from mac3_controller.core.client import SerialClient
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.hid_protocol import HIDResponseKind
from mac3_controller.core.models import (
    Operation,
    OperationKind as K,
    OperationState as S,
    TransportConfig,
    TransportState as T,
)

TOKEN = b"8F13A621B39C045E0000000000000001"


class ScriptedTransport:
    def __init__(self, responses=(), max_write=4096):
        self.responses = deque(responses)
        self.max_write = max_write
        self.rx = deque()
        self.commands = []
        self.pending = bytearray()
        self.owner = None
        self.opened = False
        self.write_calls = 0
        self.close_calls = 0

    def check_owner(self):
        assert self.owner == get_ident()

    def open(self):
        self.owner = get_ident()
        self.opened = True

    def close(self):
        self.check_owner()
        self.opened = False
        self.close_calls += 1

    def write(self, data):
        self.check_owner()
        assert self.opened
        self.write_calls += 1

        n = min(len(data), self.max_write)
        self.pending.extend(data[:n])

        if self.pending.endswith(b"\n"):
            self.commands.append(bytes(self.pending))
            self.pending.clear()

            if self.responses:
                response = self.responses.popleft()

                if isinstance(response, bytes):
                    self.rx.append(response)
                else:
                    self.rx.extend(response)

        return n

    def read(self, size=4096):
        self.check_owner()
        assert self.opened

        if not self.rx:
            sleep(0.001)
            return b""

        chunk = self.rx.popleft()
        assert len(chunk) <= size
        return chunk

    def poll(self):
        return self.read()


def config(separator=b"\n"):
    return TransportConfig(
        115200, False, False,
        command_separator=separator,
        inter_command_delay_s=0,
    )


def make_client(transport, separator=b"\n", **kwargs):
    return SerialClient(
        transport,
        config(separator),
        managed_hid=True,
        stream_boundary_confirmed=True,
        **kwargs,
    )


def start(client):
    client.start()
    assert client.ready.wait(3)
    assert client.state == T.CONNECTED


def wait(ticket, expected=S.ACKNOWLEDGED):
    assert ticket.done.wait(5)
    assert ticket.result.state == expected, ticket.result
    return ticket


def submit(client, operation, usage=None, expected=S.ACKNOWLEDGED):
    return wait(
        client.submit_hid(operation, usage=usage),
        expected,
    )


def close(client):
    client.stop()
    assert client.closed.wait(5)
    client.thread.join(1)
    assert not client.thread.is_alive()


def negotiated_responses():
    return [
        b"EMUHID VERSION 1 MANAGED\n",
        b"EMUHID SESSION " + TOKEN + b"\n",
    ]


def activate(client):
    submit(client, H.CAPABILITIES)
    submit(client, H.BEGIN)


def test_boundary_required():
    with pytest.raises(ValueError):
        SerialClient(
            ScriptedTransport(),
            config(),
            managed_hid=True,
        )


def test_default_mode_rejects_managed_submission():
    tr = ScriptedTransport()
    c = SerialClient(tr, config())
    start(c)
    try:
        submit(c, H.CAPABILITIES, expected=S.REJECTED)
        assert not tr.commands
    finally:
        close(c)


@pytest.mark.parametrize("separator", [b"\n", b"\r\n"])
@pytest.mark.parametrize("max_write", [1, 2, 7, 4096])
def test_complete_lifecycle(separator, max_write):
    tr = ScriptedTransport(
        negotiated_responses() + [b"EMUHID OK\n"] * 5,
        max_write=max_write,
    )
    c = make_client(tr, separator)
    start(c)

    try:
        activate(c)

        for operation, usage in [
            (H.DOWN, 4),
            (H.RENEW, None),
            (H.UP, 4),
            (H.RELEASE, None),
            (H.END, None),
        ]:
            ticket = submit(c, operation, usage)
            assert ticket.hid_response.kind is HIDResponseKind.OK
            assert ticket.result.write_attempted
            assert ticket.result.bytes_written == len(tr.commands[-1])

        assert tr.commands == [
            b"H ?" + separator,
            b"H B" + separator,
            b"H D " + TOKEN + b" 04" + separator,
            b"H P " + TOKEN + separator,
            b"H U " + TOKEN + b" 04" + separator,
            b"H R " + TOKEN + separator,
            b"H E " + TOKEN + separator,
        ]
    finally:
        close(c)

    assert tr.close_calls == 1


def test_fifo_intents():
    tr = ScriptedTransport(
        negotiated_responses() + [b"EMUHID OK\n"] * 3
    )
    c = make_client(tr)
    start(c)

    try:
        with c.lock:
            tickets = [
                c.submit_hid(H.CAPABILITIES),
                c.submit_hid(H.BEGIN),
                c.submit_hid(H.DOWN, usage=4),
                c.submit_hid(H.UP, usage=4),
                c.submit_hid(H.END),
            ]

        for ticket in tickets:
            wait(ticket)

        assert len(tr.commands) == 5
        assert tr.commands[2] == b"H D " + TOKEN + b" 04\n"
    finally:
        close(c)


@pytest.mark.parametrize("usage", [None, -1, 0, 3, 0xA5, 256, True, "04"])
def test_invalid_usage(usage):
    tr = ScriptedTransport()
    c = make_client(tr)
    start(c)

    try:
        submit(c, H.DOWN, usage, S.REJECTED)
        assert not tr.commands
    finally:
        close(c)


@pytest.mark.parametrize("operation", [H.BEGIN, H.DOWN, H.UP, H.END])
def test_local_state_rejection(operation):
    tr = ScriptedTransport([b"EMUHID VERSION 1 MANAGED\n"])
    c = make_client(tr)
    start(c)

    try:
        usage = 4 if operation in (H.DOWN, H.UP) else None
        ticket = submit(c, operation, usage, S.FAILED)

        assert not ticket.result.write_attempted
        assert ticket.result.bytes_written == 0
        assert not tr.commands

        submit(c, H.CAPABILITIES)
        assert c.state == T.CONNECTED
    finally:
        close(c)


@pytest.mark.parametrize("code", [b"BUSY", b"BLOCKED", b"NOT_READY"])
def test_explicit_admission_retry_only(code):
    tr = ScriptedTransport([
        b"EMUHID VERSION 1 MANAGED\n",
        b"EMUHID ERROR " + code + b"\n",
        b"EMUHID SESSION " + TOKEN + b"\n",
    ])
    c = make_client(tr)
    start(c)

    try:
        submit(c, H.CAPABILITIES)
        ticket = submit(c, H.BEGIN, expected=S.FAILED)

        assert ticket.hid_response.error.value.encode() == code
        assert tr.commands == [b"H ?\n", b"H B\n"]
        assert c.state == T.CONNECTED

        submit(c, H.BEGIN)
        assert tr.commands == [b"H ?\n", b"H B\n", b"H B\n"]
    finally:
        close(c)


@pytest.mark.parametrize("response", [
    b"EMUHID ERROR STALE_SESSION\n",
    b"EMUHID ERROR TIMEOUT_UNCERTAIN\n",
    b"EMUHID ERROR RECOVERY_ERROR\n",
    b"EMUHID ERROR INTERNAL\n",
    b"EMUHID OK\nEMUHID OK\n",
    b"EMUHID UNKNOWN\n",
    b"EMUHID VERSION 1 MANAGED\n",
    b"unexpected\n",
    b"",
])
def test_uncertain_or_terminal_response_closes_stream(response):
    tr = ScriptedTransport(
        negotiated_responses() + [response]
    )
    c = make_client(tr)
    start(c)

    try:
        activate(c)

        with c.lock:
            down = c.submit_hid(H.DOWN, usage=4)
            up = c.submit_hid(H.UP, usage=4)

        wait(down, S.FAILED)
        assert c.closed.wait(5)
        wait(up, S.REJECTED)

        assert c.state == T.ERROR
        assert len(tr.commands) == 3
        assert tr.commands[-1] == b"H D " + TOKEN + b" 04\n"

        submit(c, H.BEGIN, expected=S.REJECTED)
        assert len(tr.commands) == 3
    finally:
        close(c)


@pytest.mark.parametrize("failure", [0, -1, True, 99999, None, "exception"])
def test_invalid_write_result(failure):
    class Broken(ScriptedTransport):
        def write(self, data):
            self.check_owner()
            self.write_calls += 1

            if failure == "exception":
                raise OSError("write failed")

            return failure

    tr = Broken()
    c = make_client(tr)
    start(c)

    try:
        ticket = submit(c, H.CAPABILITIES, expected=S.FAILED)
        assert c.closed.wait(5)
        assert ticket.result.write_attempted
        assert ticket.result.bytes_written == 0
        assert tr.write_calls == 1
        assert c.state == T.ERROR
    finally:
        close(c)


def test_partial_write_then_failure():
    class Broken(ScriptedTransport):
        def write(self, data):
            if self.write_calls:
                self.write_calls += 1
                raise OSError("partial write failure")

            return super().write(data)

    tr = Broken(max_write=1)
    c = make_client(tr)
    start(c)

    try:
        ticket = submit(c, H.CAPABILITIES, expected=S.FAILED)
        assert c.closed.wait(5)
        assert ticket.result.bytes_written == 1
        assert ticket.result.write_attempted
        assert tr.write_calls == 2
        assert tr.pending == b"H"
    finally:
        close(c)


def test_fragmented_response_and_logs():
    response = b"I (100) emu: running\nEMUHID VERSION 1 MANAGED\r\n"
    tr = ScriptedTransport([
        [bytes([byte]) for byte in response]
    ])
    c = make_client(tr)
    start(c)

    try:
        ticket = submit(c, H.CAPABILITIES)
        assert ticket.hid_response.kind is HIDResponseKind.VERSION
    finally:
        close(c)


def test_legacy_mode_does_not_fallback():
    tr = ScriptedTransport([b"EMUHID VERSION 1 LEGACY\n"])
    c = make_client(tr)
    start(c)

    try:
        submit(c, H.CAPABILITIES)
        submit(c, H.BEGIN, expected=S.FAILED)

        ticket = c.submit(
            Operation(K.KEY_TAP, b"k 04", session_generation=1)
        )
        wait(ticket, S.REJECTED)
        assert tr.commands == [b"H ?\n"]
    finally:
        close(c)


def test_managed_rejects_generic_operations():
    tr = ScriptedTransport()
    c = make_client(tr)
    start(c)

    try:
        for kind in K:
            ticket = c.submit(
                Operation(kind, b"H ?", session_generation=1)
            )
            wait(ticket, S.REJECTED)

        assert not tr.commands
    finally:
        close(c)


def test_unsolicited_idle_response_faults():
    tr = ScriptedTransport()
    tr.rx.append(b"EMUHID OK\n")

    c = make_client(tr)
    start(c)

    try:
        assert c.closed.wait(5)
        assert c.state == T.ERROR
        assert not tr.commands
    finally:
        close(c)


def test_idle_diagnostic_lines_allowed():
    tr = ScriptedTransport()
    tr.rx.append(b"I (100) emu: running\n")

    c = make_client(tr)
    start(c)

    try:
        sleep(0.1)
        assert c.state == T.CONNECTED
        assert not tr.commands
    finally:
        close(c)


def test_reserved_release_capacity():
    tr = ScriptedTransport(
        negotiated_responses() + [b"EMUHID OK\n"] * 2
    )
    c = make_client(tr, capacity=1, reserve=1)
    start(c)

    try:
        activate(c)

        with c.lock:
            down = c.submit_hid(H.DOWN, usage=4)

            wait(
                c.submit_hid(H.DOWN, usage=5),
                S.REJECTED,
            )

            up = c.submit_hid(H.UP, usage=4)

            wait(
                c.submit_hid(H.RELEASE),
                S.REJECTED,
            )

        wait(down)
        wait(up)
    finally:
        close(c)


def test_close_does_not_claim_remote_release():
    tr = ScriptedTransport(
        negotiated_responses() + [b"EMUHID OK\n"]
    )
    c = make_client(tr)
    start(c)

    activate(c)
    submit(c, H.DOWN, 4)
    close(c)

    assert len(tr.commands) == 3
    assert tr.commands[-1] == b"H D " + TOKEN + b" 04\n"


def test_idle_crlf_diagnostic_lines_allowed():
    from threading import Event

    consumed = Event()

    class ObservedTransport(ScriptedTransport):
        def read(self, size=4096):
            chunk = super().read(size)

            if not chunk and not self.rx:
                consumed.set()

            return chunk

    tr = ObservedTransport()

    tr.rx.extend([
        b"I (100) emu: running\r",
        b"\n",
        b"I (101) emu: ready\r\n",
    ])

    c = make_client(tr)
    start(c)

    try:
        assert consumed.wait(3)
        assert c.state == T.CONNECTED
        assert not c.closed.is_set()
        assert not tr.commands
    finally:
        close(c)
