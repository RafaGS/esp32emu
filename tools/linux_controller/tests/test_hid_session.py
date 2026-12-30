import pytest

from mac3_controller.core.hid_protocol import (
    HIDErrorCode,
    HIDOperation as OP,
    HIDProtocolError,
    HIDToken,
)

from mac3_controller.core.hid_session import (
    HIDSession,
    HIDSessionError,
    HIDSessionState as STATE,
)


TOKEN = HIDToken(1, 2)
SESSION = f"EMUHID SESSION {TOKEN.wire}\n".encode()
OK = b"EMUHID OK\n"
MANAGED = b"EMUHID VERSION 1 MANAGED\n"
LEGACY = b"EMUHID VERSION 1 LEGACY\n"


def negotiate():
    s = HIDSession()
    assert s.request(OP.CAPABILITIES, 0) == b"H ?\n"
    s.complete(MANAGED, 0)
    assert s.state is STATE.NEGOTIATED
    return s


def active():
    s = negotiate()
    assert s.request(OP.BEGIN, 0) == b"H B\n"
    s.complete(SESSION, 0)
    assert s.state is STATE.ACTIVE
    assert s.token == TOKEN
    return s


def operation(s, op, now=0, usage=None, reply=OK):
    wire = s.request(op, now, usage=usage)
    s.complete(reply, now)
    return wire


def assert_faulted(s):
    assert s.state is STATE.FAULTED
    assert s.token is None
    assert s.pending is None
    assert not s.held
    assert s.fault is not None

    with pytest.raises(HIDSessionError):
        s.request(OP.CAPABILITIES, 100)


def test_initial_state():
    s = HIDSession()
    assert s.state is STATE.DISCONNECTED
    assert s.pending is None
    assert s.token is None
    assert not s.held


def test_managed():
    negotiate()


def test_legacy():
    s = HIDSession()
    s.request(OP.CAPABILITIES, 0)
    s.complete(LEGACY, 0)
    assert s.state is STATE.DISABLED

    with pytest.raises(HIDSessionError):
        s.request(OP.BEGIN, 0)


def test_begin():
    active()


def test_single_pending():
    s = active()
    s.request(OP.DOWN, 0, usage=4)

    with pytest.raises(HIDSessionError):
        s.request(OP.UP, 0, usage=4)

    assert s.pending == (OP.DOWN, 4)
    assert not s.held

    s.complete(OK, 0)
    assert s.held == {4}


def test_down_up():
    s = active()

    wire = operation(s, OP.DOWN, usage=4)
    assert wire == f"H D {TOKEN.wire} 04\n".encode()
    assert s.held == {4}

    operation(s, OP.UP, usage=4)
    assert not s.held


def test_duplicate_down():
    s = active()
    operation(s, OP.DOWN, usage=4)
    operation(s, OP.DOWN, usage=4)
    assert s.held == {4}


def test_duplicate_up():
    s = active()
    operation(s, OP.UP, usage=4)
    assert not s.held


def test_release():
    s = active()
    operation(s, OP.DOWN, usage=4)
    operation(s, OP.DOWN, usage=0xE1)
    operation(s, OP.RELEASE)
    assert not s.held
    assert s.token == TOKEN
    assert s.state is STATE.ACTIVE


def test_end():
    s = active()
    operation(s, OP.DOWN, usage=4)
    operation(s, OP.END)

    assert s.state is STATE.NEGOTIATED
    assert s.token is None
    assert not s.held


def test_renewal_schedule():
    s = active()

    assert not s.renewal_due(0.999)
    assert s.renewal_due(1.0)

    operation(s, OP.RENEW, now=1.0)

    assert not s.renewal_due(1.999)
    assert s.renewal_due(2.0)


def test_pending_suppresses_renewal():
    s = active()
    s.request(OP.DOWN, 0, usage=4)
    assert not s.renewal_due(1)


def test_conservative_renewal_timestamp():
    s = active()
    s.request(OP.RENEW, 1)
    s.complete(OK, 1.8)
    assert s.renewal_due(2)


def test_keys_do_not_extend_local_lease():
    s = active()
    operation(s, OP.DOWN, now=14, usage=4)

    with pytest.raises(HIDSessionError):
        s.renewal_due(15)

    assert_faulted(s)


def test_lease_boundary():
    s = active()
    assert s.renewal_due(14.999)

    with pytest.raises(HIDSessionError):
        s.renewal_due(15)

    assert_faulted(s)


def test_expiry_with_pending():
    s = active()
    s.request(OP.DOWN, 14, usage=4)

    with pytest.raises(HIDSessionError):
        s.complete(OK, 15)

    assert_faulted(s)


def test_late_begin():
    s = negotiate()
    s.request(OP.BEGIN, 0)

    with pytest.raises(HIDSessionError):
        s.complete(SESSION, 15)

    assert_faulted(s)


def test_maximum_keys():
    s = active()

    for usage in range(4, 20):
        operation(s, OP.DOWN, usage=usage)

    assert len(s.held) == 16

    operation(s, OP.DOWN, usage=4)

    with pytest.raises(HIDSessionError):
        s.request(OP.DOWN, 0, usage=20)

    assert s.pending is None
    assert len(s.held) == 16

    operation(s, OP.UP, usage=4)
    operation(s, OP.DOWN, usage=20)

    assert len(s.held) == 16


@pytest.mark.parametrize(
    "usage",
    [True, False, -1, 0, 3, 0xA5, 0xDF, 0xE8, 256, None],
)
def test_invalid_usage(usage):
    s = active()

    with pytest.raises(HIDProtocolError):
        s.request(OP.DOWN, 0, usage=usage)

    assert s.pending is None
    assert s.state is STATE.ACTIVE


@pytest.mark.parametrize(
    "code",
    [
        HIDErrorCode.BUSY,
        HIDErrorCode.NOT_READY,
        HIDErrorCode.BLOCKED,
    ],
)
def test_begin_admission_error(code):
    s = negotiate()
    s.request(OP.BEGIN, 0)
    s.complete(f"EMUHID ERROR {code.value}\n".encode(), 0)

    assert s.state is STATE.NEGOTIATED
    assert s.pending is None
    assert s.token is None

    # A subsequent explicit caller request is permitted.
    assert s.request(OP.BEGIN, 1) == b"H B\n"


@pytest.mark.parametrize("code", list(HIDErrorCode))
def test_active_error_is_terminal(code):
    s = active()
    operation(s, OP.DOWN, usage=4)
    s.request(OP.DOWN, 0, usage=5)
    s.complete(f"EMUHID ERROR {code.value}\n".encode(), 0)

    assert s.fault == code.value
    assert_faulted(s)


@pytest.mark.parametrize(
    "wire",
    [
        b"",
        b"EMUHID OK",
        b"EMUHID OK\nEMUHID OK\n",
        b"EMUHID ERROR UNKNOWN\n",
        b"EMUHID VERSION 1 MANAGED\n",
        b"EMUHID SESSION 00000000000000010000000000000002\n",
    ],
)
def test_malformed_or_wrong_response(wire):
    s = active()
    s.request(OP.DOWN, 0, usage=4)

    with pytest.raises(HIDProtocolError):
        s.complete(wire, 0)

    assert_faulted(s)


def test_unsolicited_response():
    s = active()

    with pytest.raises(HIDSessionError):
        s.complete(OK, 0)

    assert_faulted(s)


@pytest.mark.parametrize(
    "now",
    [-1, float("nan"), float("inf"), True, None, "1"],
)
def test_invalid_clock(now):
    s = active()

    with pytest.raises(HIDSessionError):
        s.renewal_due(now)

    assert_faulted(s)


def test_clock_rollback():
    s = active()
    s.renewal_due(1)

    with pytest.raises(HIDSessionError):
        s.renewal_due(0.5)

    assert_faulted(s)


@pytest.mark.parametrize("pending", [False, True])
def test_transport_failure(pending):
    s = active()
    operation(s, OP.DOWN, usage=4)

    if pending:
        s.request(OP.UP, 0, usage=4)

    s.transport_failed()
    assert_faulted(s)


def test_disconnect():
    s = active()
    operation(s, OP.DOWN, usage=4)
    s.disconnected()
    assert_faulted(s)


def test_held_snapshot_immutable():
    s = active()
    operation(s, OP.DOWN, usage=4)
    previous = s.held

    operation(s, OP.UP, usage=4)

    assert previous == frozenset({4})
    assert not s.held


def test_repeated_sessions():
    s = negotiate()

    for index in range(1, 10001):
        now = float(index)

        token = HIDToken(1, index)
        reply = f"EMUHID SESSION {token.wire}\n".encode()

        s.request(OP.BEGIN, now)
        s.complete(reply, now)

        operation(s, OP.DOWN, now, usage=0xE1)
        operation(s, OP.DOWN, now, usage=4)
        operation(s, OP.UP, now, usage=4)
        operation(s, OP.END, now)

        assert s.state is STATE.NEGOTIATED
        assert s.pending is None
        assert s.token is None
        assert not s.held
