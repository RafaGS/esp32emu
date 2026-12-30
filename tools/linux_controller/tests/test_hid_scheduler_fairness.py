import time

import pytest

from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import OperationState as S
from mac3_controller.core.models import TransportState as T

from test_hid_automatic_renewal import (
    rig,
    advance,
    eventually,
    wait_renewal,
)


def idle(client):
    eventually(
        lambda: client.active is None
        and client._hid_session.pending is None
    )


def acknowledged(client, ticket):
    assert ticket.done.wait(3.0)
    assert ticket.result.state is S.ACKNOWLEDGED
    idle(client)


def activate_delayed(client, clock, delay):
    ticket = client.submit_hid(H.CAPABILITIES)
    acknowledged(client, ticket)

    advance(client, clock, delay)

    ticket = client.submit_hid(H.BEGIN)
    acknowledged(client, ticket)


def step(client, transport, clock, delta):
    before = len(transport.history())

    advance(client, clock, delta)

    eventually(
        lambda: len(transport.history()) > before
        or client.closed.is_set()
    )

    assert not client.closed.is_set()

    idle(client)

    history = transport.history()

    assert len(history) == before + 1, history

    return history[-1]


@pytest.mark.parametrize(
    "delay",
    [1.0, 1.5, 2.0, 3.0, 5.0, 7.0],
)
def test_sustained_fifo_and_bounded_renewal(rig, delay):
    client, transport, clock = rig(
        capacity=64,
        reserve=64,
        delay=delay,
    )

    activate_delayed(client, clock, delay)

    requests = []

    for usage in range(4, 20):
        requests.append((H.DOWN, usage, b"D"))
        requests.append((H.UP, usage, b"U"))

    requests.append((H.END, None, b"E"))

    tickets = [
        client.submit_hid(operation, usage=usage)
        for operation, usage, _ in requests
    ]

    assert all(t.result.state is S.QUEUED for t in tickets)

    expected = [wire for _, _, wire in requests]

    external = []
    previous_renewal = False
    renewals = 0

    for _ in range(2 * len(requests) + 2):
        operation = step(
            client,
            transport,
            clock,
            delay,
        )

        if operation == b"P":
            assert not previous_renewal
            previous_renewal = True
            renewals += 1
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
    assert renewals > 0
    assert all(t.done.is_set() for t in tickets)
    assert not transport.held
    assert not transport.active_session
    assert client.state is T.CONNECTED
    assert len(transport.threads) == 1

    before = transport.history()

    advance(client, clock, 30.0)
    time.sleep(0.08)

    assert transport.history() == before


@pytest.mark.parametrize("delay", [8.0, 10.0, 14.0])
def test_long_delay_fails_closed_before_next_renewal(rig, delay):
    client, transport, clock = rig(delay=delay)

    activate_delayed(client, clock, delay)

    down = client.submit_hid(H.DOWN, usage=4)
    up = client.submit_hid(H.UP, usage=4)

    assert step(client, transport, clock, delay) == b"P"
    assert step(client, transport, clock, delay) == b"D"

    assert down.result.state is S.ACKNOWLEDGED

    before = transport.history()

    advance(client, clock, delay)

    assert client.closed.wait(3.0)
    assert client.state is T.ERROR

    assert up.done.is_set()
    assert up.result.state is S.REJECTED

    assert transport.history() == before

    # This simulated transport does not implement remote lease
    # expiry. Remote release must be tested with the C runtime.


@pytest.mark.parametrize(
    "elapsed",
    [15.0, 15.000001, 16.0, 30.0],
)
def test_expiry_overrides_fairness(rig, elapsed):
    client, transport, clock = rig(delay=1.0)

    activate_delayed(client, clock, 1.0)

    ticket = client.submit_hid(H.DOWN, usage=4)

    assert step(client, transport, clock, 1.0) == b"P"

    assert ticket.result.state is S.QUEUED

    before = transport.history()

    advance(client, clock, elapsed)

    assert client.closed.wait(3.0)
    assert client.state is T.ERROR

    assert ticket.done.is_set()
    assert ticket.result.state is S.REJECTED

    assert transport.history() == before
    assert not transport.held


def test_fairness_just_before_expiry(rig):
    client, transport, clock = rig(delay=1.0)

    activate_delayed(client, clock, 1.0)

    ticket = client.submit_hid(H.DOWN, usage=4)

    assert step(client, transport, clock, 1.0) == b"P"

    assert step(
        client,
        transport,
        clock,
        14.999999,
    ) == b"D"

    assert ticket.result.state is S.ACKNOWLEDGED
    assert client.state is T.CONNECTED

    before = transport.history()

    advance(client, clock, 1.0)

    assert client.closed.wait(3.0)
    assert client.state is T.ERROR
    assert transport.history() == before


def test_idle_renewals_remain_unrestricted(rig):
    client, transport, clock = rig(delay=2.0)

    activate_delayed(client, clock, 2.0)

    for count in range(1, 21):
        advance(client, clock, 2.0)
        wait_renewal(client, transport, count)

    assert transport.history() == (
        b"?", b"B",
    ) + (b"P",) * 20

    ticket = client.submit_hid(H.END)

    assert step(client, transport, clock, 2.0) == b"E"

    assert ticket.result.state is S.ACKNOWLEDGED
    assert not transport.active_session


def test_queue_reserve_preserves_fifo_under_renewal(rig):
    client, transport, clock = rig(
        capacity=2,
        reserve=2,
        delay=2.0,
    )

    activate_delayed(client, clock, 2.0)

    down1 = client.submit_hid(H.DOWN, usage=4)
    down2 = client.submit_hid(H.DOWN, usage=5)
    rejected = client.submit_hid(H.DOWN, usage=6)
    up = client.submit_hid(H.UP, usage=4)
    end = client.submit_hid(H.END)

    assert rejected.result.state is S.REJECTED

    with client.lock:
        assert len(client.queue) == 4

    expected = [
        b"P", b"D",
        b"P", b"D",
        b"P", b"U",
        b"P", b"E",
    ]

    for operation in expected:
        assert step(
            client,
            transport,
            clock,
            2.0,
        ) == operation

    for ticket in (down1, down2, up, end):
        assert ticket.result.state is S.ACKNOWLEDGED

    assert not transport.held
    assert not transport.active_session
    assert len(transport.threads) == 1
