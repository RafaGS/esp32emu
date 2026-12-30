import pytest

from mac3_controller.core.hid_protocol import (
    HIDOperation as OP,
    HIDToken,
)

from mac3_controller.core.hid_session import (
    HIDSession,
    HIDSessionError,
    HIDSessionState as STATE,
    MAX_MONOTONIC_SECONDS,
)


OK = b"EMUHID OK\n"
MANAGED = b"EMUHID VERSION 1 MANAGED\n"
LEGACY = b"EMUHID VERSION 1 LEGACY\n"


def reply(boot=1, session=1):
    token = HIDToken(boot, session)
    return f"EMUHID SESSION {token.wire}\n".encode()


def negotiated(now=0):
    s = HIDSession()
    s.request(OP.CAPABILITIES, now)
    s.complete(MANAGED, now)
    assert s.state is STATE.NEGOTIATED
    return s


def active(now=0, boot=1, session=1):
    s = negotiated(now)
    s.request(OP.BEGIN, now)
    s.complete(reply(boot, session), now)
    assert s.state is STATE.ACTIVE
    return s


def ended(boot=1, session=1):
    s = active(boot=boot, session=session)
    s.request(OP.END, 0)
    s.complete(OK, 0)
    assert s.state is STATE.NEGOTIATED
    return s


def assert_terminal(s, reason):
    assert s.state is STATE.FAULTED
    assert s.fault == reason
    assert s.pending is None
    assert s.token is None
    assert not s.held


@pytest.mark.parametrize(
    "now",
    [
        10 ** 400,
        -(10 ** 400),
        2 ** 10000,
        MAX_MONOTONIC_SECONDS + 1,
        float("nan"),
        float("inf"),
        float("-inf"),
        True,
        False,
        None,
        "0",
        complex(0),
    ],
    ids=[
        "huge-positive",
        "huge-negative",
        "huge-binary",
        "above-bound",
        "nan",
        "positive-inf",
        "negative-inf",
        "true",
        "false",
        "none",
        "string",
        "complex",
    ],
)
@pytest.mark.parametrize(
    "entry",
    ["request", "complete", "renewal"],
)
def test_invalid_clock_is_controlled(now, entry):
    s = active()

    with pytest.raises(HIDSessionError):
        if entry == "request":
            s.request(OP.DOWN, now, usage=4)
        elif entry == "complete":
            s.request(OP.DOWN, 0, usage=4)
            s.complete(OK, now)
        else:
            s.renewal_due(now)

    assert_terminal(s, "CLOCK_ERROR")


@pytest.mark.parametrize(
    "entry",
    ["request", "complete", "renewal"],
)
def test_clock_rollback(entry):
    s = active(now=10)

    with pytest.raises(HIDSessionError):
        if entry == "request":
            s.request(OP.DOWN, 9, usage=4)
        elif entry == "complete":
            s.request(OP.DOWN, 10, usage=4)
            s.complete(OK, 9)
        else:
            s.renewal_due(9)

    assert_terminal(s, "CLOCK_ERROR")


def test_clock_upper_bound():
    s = negotiated(MAX_MONOTONIC_SECONDS)
    assert not s.renewal_due(MAX_MONOTONIC_SECONDS)


def test_large_clock_lease_precision():
    now = float(MAX_MONOTONIC_SECONDS - 100)
    s = active(now=now)

    assert not s.renewal_due(now + 0.5)
    assert s.renewal_due(now + 1)

    with pytest.raises(HIDSessionError):
        s.renewal_due(now + 15)

    assert_terminal(s, "LOCAL_LEASE_EXPIRED")


@pytest.mark.parametrize(
    "first",
    [
        "transport",
        "disconnect",
        "clock",
        "lease",
        "protocol",
        "unsolicited",
    ],
)
def test_first_terminal_fault_preserved(first):
    s = active()

    if first == "transport":
        s.transport_failed()
    elif first == "disconnect":
        s.disconnected()
    elif first == "clock":
        with pytest.raises(HIDSessionError):
            s.renewal_due(-1)
    elif first == "lease":
        with pytest.raises(HIDSessionError):
            s.renewal_due(15)
    elif first == "protocol":
        s.request(OP.DOWN, 0, usage=4)
        with pytest.raises(ValueError):
            s.complete(b"invalid\n", 0)
    else:
        with pytest.raises(HIDSessionError):
            s.complete(OK, 0)

    original = s.fault
    assert original is not None

    for _ in range(10):
        s.disconnected()
        s.transport_failed()

        with pytest.raises(HIDSessionError):
            s.complete(OK, 0)

        with pytest.raises(HIDSessionError):
            s.request(OP.CAPABILITIES, 0)

        with pytest.raises(HIDSessionError):
            s.renewal_due(10 ** 400)

        assert_terminal(s, original)


@pytest.mark.parametrize(
    "previous,current",
    [
        (1, 1),
        (2, 1),
        (10, 9),
        (100, 1),
        (0xFFFFFFFFFFFFFFFF, 1),
        (0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF),
    ],
)
def test_old_session_rejected(previous, current):
    s = ended(session=previous)

    s.request(OP.BEGIN, 1)

    with pytest.raises(HIDSessionError):
        s.complete(reply(session=current), 1)

    assert_terminal(s, "NON_MONOTONIC_SESSION")


@pytest.mark.parametrize(
    "previous,current",
    [
        (1, 2),
        (1, 100),
        (100, 101),
        (1, 0xFFFFFFFFFFFFFFFF),
    ],
)
def test_advancing_session_accepted(previous, current):
    s = ended(session=previous)
    s.request(OP.BEGIN, 1)
    s.complete(reply(session=current), 1)

    assert s.state is STATE.ACTIVE
    assert s.token == HIDToken(1, current)


@pytest.mark.parametrize(
    "boot",
    [2, 100, 0xFFFFFFFFFFFFFFFF],
)
def test_boot_change_requires_external_recovery(boot):
    s = ended()

    s.request(OP.BEGIN, 1)

    with pytest.raises(HIDSessionError):
        s.complete(reply(boot=boot), 1)

    assert_terminal(s, "BOOT_ID_CHANGED")


def test_admission_error_preserves_token_history():
    s = ended(session=10)

    s.request(OP.BEGIN, 1)
    s.complete(b"EMUHID ERROR BUSY\n", 1)

    assert s.state is STATE.NEGOTIATED

    s.request(OP.BEGIN, 2)

    with pytest.raises(HIDSessionError):
        s.complete(reply(session=10), 2)

    assert_terminal(s, "NON_MONOTONIC_SESSION")


@pytest.mark.parametrize("operation", list(OP))
@pytest.mark.parametrize("separator", [b"\n", b"\r\n"])
def test_payload_framing(operation, separator):
    if operation is OP.CAPABILITIES:
        first = HIDSession()
        second = HIDSession()
        response = MANAGED

    elif operation is OP.BEGIN:
        first = negotiated()
        second = negotiated()
        response = reply()

    else:
        first = active()
        second = active()
        response = OK

    kwargs = (
        {"usage": 4}
        if operation in (OP.DOWN, OP.UP)
        else {}
    )

    wire = first.request(operation, 0, **kwargs)
    payload = second.request_payload(operation, 0, **kwargs)

    assert type(payload) is bytes
    assert payload == wire[:-1]
    assert b"\n" not in payload
    assert b"\r" not in payload

    framed = payload + separator

    assert framed.count(b"\n") == 1
    assert framed.rstrip(b"\r\n") == wire[:-1]
    assert first.pending == second.pending

    first.complete(response, 0)
    second.complete(response, 0)

    assert first.state == second.state
    assert first.token == second.token
    assert first.held == second.held
    assert first.pending == second.pending


def test_payload_does_not_bypass_pending_gate():
    s = active()
    s.request_payload(OP.DOWN, 0, usage=4)

    with pytest.raises(HIDSessionError):
        s.request_payload(OP.UP, 0, usage=4)

    assert s.pending == (OP.DOWN, 4)
    assert not s.held


def test_legacy_payload():
    s = HIDSession()

    assert s.request_payload(OP.CAPABILITIES, 0) == b"H ?"

    s.complete(LEGACY, 0)

    assert s.state is STATE.DISABLED

    with pytest.raises(HIDSessionError):
        s.request_payload(OP.BEGIN, 0)


def test_late_renewal_remains_conservative():
    s = active()

    s.request(OP.RENEW, 14)

    with pytest.raises(HIDSessionError):
        s.complete(OK, 15)

    assert_terminal(s, "LOCAL_LEASE_EXPIRED")


def test_terminal_session_cannot_be_reopened():
    s = active()
    s.transport_failed()

    with pytest.raises(HIDSessionError):
        s.request_payload(OP.BEGIN, 100)

    assert_terminal(s, "TRANSPORT_UNCERTAIN")


def test_no_claim_of_remote_release_after_failure():
    s = active()
    s.request(OP.DOWN, 0, usage=4)
    s.complete(OK, 0)

    assert s.held == {4}

    s.request(OP.UP, 1, usage=4)
    s.transport_failed()

    assert_terminal(s, "TRANSPORT_UNCERTAIN")

    # Clearing local confirmed state does not establish
    # that the remote UP operation was executed.
