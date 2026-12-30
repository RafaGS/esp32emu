"""Integrated concurrency tests with simulated external USB.

Real USBSession, PyUSBBackend, USBExecutionGate,
ownership ledger, discovery and revalidation.

No sleeps, real USB, serial ports or hardware access.
"""

from queue import Queue
from threading import Barrier, Event, Thread, current_thread

import pytest

from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionError,
)
from mac3_controller.transports.usb_session import (
    SessionState,
)
from mac3_controller.transports.usb_ownership import (
    USBResource,
)

from test_usb_integrated_session import (
    integrated,
    assert_acquired,
    assert_closed,
    OPEN_EVENTS,
    CLOSE_EVENTS,
)


WAIT = 5

OPERATIONS = (
    "select",
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
    "release_data",
    "restore_cdc",
    "dispose",
)

PUBLIC_OPERATIONS = ("open", "close")

ALL_EVENTS = OPEN_EVENTS + CLOSE_EVENTS


def start_worker(function):
    results = Queue()

    def run():
        try:
            results.put(("return", function()))
        except BaseException as exc:
            results.put(("exception", exc))

    thread = Thread(target=run, daemon=True)
    thread.start()

    return thread, results


def finish_worker(worker):
    thread, results = worker

    thread.join(WAIT)

    assert not thread.is_alive(), "worker did not terminate"

    return results.get(timeout=WAIT)


def require_success(worker):
    kind, value = finish_worker(worker)

    if kind == "exception":
        raise value

    assert kind == "return"

    return value


def require_rejection(worker):
    kind, value = finish_worker(worker)

    assert kind == "exception", (kind, value)
    assert type(value) is USBExecutionError, repr(value)

    return value


def lifecycle(rig):
    rig.session.open()
    assert_acquired(rig)

    rig.session.close()
    assert_closed(rig)


def active_permit(rig):
    with rig.gate._lock:
        permit = rig.gate._permit

    assert permit is not None

    return permit


def backend_call(rig, operation, permit):
    args = (
        (rig.external.instance,)
        if operation == "select"
        else ()
    )

    return getattr(rig.backend, operation)(
        *args,
        owner=rig.owner,
        permit=permit,
    )


def snapshot(rig):
    """Read only while the owner is paused or has terminated."""

    ledger = rig.session.ledger

    ledger_state = (
        None
        if ledger is None
        else (
            tuple(
                (resource, ledger.state(resource))
                for resource in USBResource
            ),
            ledger.events,
            ledger.errors,
            ledger.faulted,
            ledger.closing,
            ledger.finished,
            ledger.cleanup_complete,
        )
    )

    with rig.gate._lock:
        gate_state = (
            rig.gate._owner_thread,
            rig.gate._permit,
            rig.gate._operation,
            rig.gate._backend_token,
            rig.gate._backend_operation,
        )

    external = rig.external

    return (
        rig.session.state,
        rig.session.errors,
        rig.session.cleanup_complete,
        rig.session._cleanup_attempted,
        rig.session._dispose_attempted,
        rig.backend.state,
        rig.backend.instance,
        rig.backend.has_local_reference,
        rig.backend._dispose_attempted,
        ledger_state,
        gate_state,
        tuple(external.events),
        tuple(sorted(external.drivers().items())),
        external.handle_open,
        external.claimed,
        external.disposed,
        tuple(external.core.mock_calls),
        tuple(external.device.mock_calls),
        tuple(external.util.mock_calls),
        tuple(external.libusb1.mock_calls),
    )


def paused_owner(rig, stage):
    entered = Event()
    resume = Event()

    def pause():
        entered.set()
        assert resume.wait(WAIT), "owner resume timeout"

    rig.external.hooks[stage] = pause

    worker = start_worker(lambda: lifecycle(rig))

    return worker, entered, resume


def verify_foreign_rejection(rig, stage, operation):
    worker, entered, resume = paused_owner(rig, stage)

    try:
        assert entered.wait(WAIT), "owner did not reach hook"

        assert rig.gate.snapshot().state is ExecutionState.BUSY

        before = snapshot(rig)

        rejected = start_worker(operation)

        require_rejection(rejected)

        assert snapshot(rig) == before

    finally:
        resume.set()
        require_success(worker)

    assert_closed(rig)

    assert rig.external.names() == ALL_EVENTS

    assert all(
        thread is worker[0]
        for _, thread in rig.external.events
    )


def test_lifecycle_on_worker(integrated):
    rig = integrated

    constructor_thread = current_thread()

    assert rig.gate.snapshot().state is ExecutionState.UNBOUND

    worker = start_worker(lambda: lifecycle(rig))

    require_success(worker)

    assert worker[0] is not constructor_thread

    assert_closed(rig)

    assert rig.external.names() == ALL_EVENTS

    assert all(
        thread is worker[0]
        for _, thread in rig.external.events
    )

    with rig.gate._lock:
        assert rig.gate._owner_thread is worker[0]


def test_first_open_competition(integrated):
    rig = integrated

    barrier = Barrier(3, timeout=WAIT)

    entered = Event()
    resume = Event()

    rejected = Queue()

    def pause():
        entered.set()
        assert resume.wait(WAIT)

    rig.external.hooks["find"] = pause

    def contender():
        barrier.wait()

        try:
            rig.session.open()
        except USBExecutionError as exc:
            rejected.put((current_thread(), exc))
            return "rejected"

        assert_acquired(rig)

        rig.session.close()

        return "owner"

    first = start_worker(contender)
    second = start_worker(contender)

    try:
        barrier.wait()

        assert entered.wait(WAIT)

        loser, error = rejected.get(timeout=WAIT)

        assert type(error) is USBExecutionError

        with rig.gate._lock:
            owner = rig.gate._owner_thread

        assert owner is not loser
        assert owner in (first[0], second[0])

        assert rig.external.names() == ["find"]

    finally:
        resume.set()

        outcomes = [
            require_success(first),
            require_success(second),
        ]

    assert sorted(outcomes) == ["owner", "rejected"]

    assert rejected.empty()

    assert_closed(rig)

    assert rig.external.names() == ALL_EVENTS

    assert all(
        thread is owner
        for _, thread in rig.external.events
    )


@pytest.mark.parametrize("stage", OPEN_EVENTS)
@pytest.mark.parametrize("operation", PUBLIC_OPERATIONS)
def test_foreign_public_during_open(
    integrated, stage, operation
):
    rig = integrated

    verify_foreign_rejection(
        rig,
        stage,
        getattr(rig.session, operation),
    )


@pytest.mark.parametrize("stage", CLOSE_EVENTS)
@pytest.mark.parametrize("operation", PUBLIC_OPERATIONS)
def test_foreign_public_during_close(
    integrated, stage, operation
):
    rig = integrated

    verify_foreign_rejection(
        rig,
        stage,
        getattr(rig.session, operation),
    )


@pytest.mark.parametrize("stage", ALL_EVENTS)
@pytest.mark.parametrize("operation", PUBLIC_OPERATIONS)
def test_public_reentry_from_callback(
    integrated, stage, operation
):
    rig = integrated

    observed = []

    def reenter():
        before = snapshot(rig)

        with pytest.raises(USBExecutionError) as caught:
            getattr(rig.session, operation)()

        assert type(caught.value) is USBExecutionError

        assert snapshot(rig) == before

        observed.append(stage)

    rig.external.hooks[stage] = reenter

    lifecycle(rig)

    assert observed == [stage]

    assert rig.external.names() == ALL_EVENTS


@pytest.mark.parametrize("operation", OPERATIONS)
def test_foreign_direct_backend_call(
    integrated, operation
):
    rig = integrated

    def foreign():
        permit = active_permit(rig)

        return backend_call(
            rig, operation, permit
        )

    verify_foreign_rejection(
        rig,
        "claim_data",
        foreign,
    )


@pytest.mark.parametrize("operation", OPERATIONS)
def test_direct_backend_reentry(
    integrated, operation
):
    rig = integrated

    observed = []

    def reenter():
        permit = active_permit(rig)

        before = snapshot(rig)

        with pytest.raises(USBExecutionError) as caught:
            backend_call(
                rig, operation, permit
            )

        assert type(caught.value) is USBExecutionError

        assert snapshot(rig) == before

        observed.append(operation)

    rig.external.hooks["claim_data"] = reenter

    lifecycle(rig)

    assert observed == [operation]

    assert rig.external.names() == ALL_EVENTS


@pytest.mark.parametrize("operation", OPERATIONS)
def test_expired_backend_permit(
    integrated, operation
):
    rig = integrated

    permits = []

    def remember():
        permits.append(active_permit(rig))

    rig.external.hooks["claim_data"] = remember

    rig.session.open()

    assert_acquired(rig)

    assert len(permits) == 1

    expired = permits[0]

    before = snapshot(rig)

    with pytest.raises(USBExecutionError) as caught:
        backend_call(
            rig, operation, expired
        )

    assert type(caught.value) is USBExecutionError

    assert snapshot(rig) == before

    observed = []

    def during_close():
        current = active_permit(rig)

        assert current is not expired

        before = snapshot(rig)

        with pytest.raises(USBExecutionError) as caught:
            backend_call(
                rig, operation, expired
            )

        assert type(caught.value) is USBExecutionError

        assert snapshot(rig) == before

        observed.append(operation)

    rig.external.hooks["release_data"] = during_close

    rig.session.close()

    assert_closed(rig)

    assert observed == [operation]

    assert rig.external.names() == ALL_EVENTS


@pytest.mark.parametrize("terminal", ["acquired", "closed"])
def test_terminated_owner_cannot_transfer(
    integrated, terminal
):
    rig = integrated

    def owner():
        rig.session.open()

        assert_acquired(rig)

        if terminal == "closed":
            rig.session.close()
            assert_closed(rig)

    original = start_worker(owner)

    require_success(original)

    assert not original[0].is_alive()

    expected_state = (
        SessionState.ACQUIRED
        if terminal == "acquired"
        else SessionState.CLOSED
    )

    assert rig.session.state is expected_state

    before = snapshot(rig)

    for operation in PUBLIC_OPERATIONS:
        with pytest.raises(USBExecutionError) as caught:
            getattr(rig.session, operation)()

        assert type(caught.value) is USBExecutionError

        assert snapshot(rig) == before

        foreign = start_worker(
            getattr(rig.session, operation)
        )

        require_rejection(foreign)

        assert snapshot(rig) == before

    with rig.gate._lock:
        assert rig.gate._owner_thread is original[0]

    if terminal == "acquired":
        assert_acquired(rig)

        assert rig.external.names() == OPEN_EVENTS

        rig.external.util.dispose_resources.assert_not_called()

    else:
        assert_closed(rig)

        assert rig.external.names() == ALL_EVENTS

        rig.external.util.dispose_resources.assert_called_once()
