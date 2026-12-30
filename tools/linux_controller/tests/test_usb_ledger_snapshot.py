"""Public ownership snapshots and stable publication boundaries."""

from dataclasses import FrozenInstanceError
from threading import Thread, Event
from queue import Queue

import pytest

from mac3_controller.transports.usb_ownership import (
    OwnershipSnapshot,
    ResourceState,
    USBResource,
)

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSessionError,
)

from mac3_controller.transports.usb_execution import (
    USBExecutionError,
)

from test_usb_integrated_session import (
    integrated,
    assert_acquired,
    assert_closed,
)


def test_initial_snapshot_absent(integrated):
    assert integrated.session.ledger is None


def test_snapshot_is_immutable(integrated):
    session = integrated.session

    session.open()

    snapshot = session.ledger

    assert isinstance(snapshot, OwnershipSnapshot)

    with pytest.raises(FrozenInstanceError):
        snapshot.finished = True

    with pytest.raises(TypeError):
        snapshot.states[0] = None

    with pytest.raises(FrozenInstanceError):
        snapshot.events[0].detail = "modified"

    with pytest.raises(FrozenInstanceError):
        snapshot.instance.address = 99

    assert not hasattr(snapshot, "begin_cleanup")
    assert not hasattr(snapshot, "mark_fault")
    assert not hasattr(snapshot, "begin_release")
    assert not hasattr(snapshot, "acquire_failed")

    assert session.ledger is snapshot

    assert_acquired(integrated)

    session.close()
    assert_closed(integrated)


def test_previous_snapshot_remains_unchanged(integrated):
    session = integrated.session

    session.open()

    acquired = session.ledger
    events = acquired.events

    session.close()

    closed = session.ledger

    assert acquired is not closed

    assert acquired.ready_candidate
    assert not acquired.finished
    assert acquired.events == events

    assert closed.finished
    assert closed.cleanup_complete
    assert not closed.ready_candidate

    for resource in USBResource:

        assert acquired.state(resource) is (
            ResourceState.ACQUIRED
        )

        assert closed.state(resource) is (
            ResourceState.NOT_ACQUIRED
        )


def test_close_before_open_has_no_ledger(integrated):
    session = integrated.session

    session.close()

    assert session.ledger is None
    assert session.state is SessionState.CLOSED


@pytest.mark.parametrize(
    "stage",
    [
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
    ],
)
def test_open_does_not_publish_partial_snapshot(
    integrated,
    stage,
):
    session = integrated.session
    observations = []

    def observe():
        observations.append(session.ledger)

    integrated.external.hooks[stage] = observe

    session.open()

    assert observations == [None]

    assert session.ledger.ready_candidate

    session.close()


@pytest.mark.parametrize(
    "stage",
    [
        "release_data",
        "restore_cdc",
        "dispose",
    ],
)
def test_close_retains_previous_snapshot_until_boundary(
    integrated,
    stage,
):
    session = integrated.session

    session.open()

    acquired = session.ledger
    observations = []

    def observe():
        observations.append(session.ledger)

    integrated.external.hooks[stage] = observe

    session.close()

    assert len(observations) == 1
    assert observations[0] is acquired

    assert session.ledger is not acquired
    assert session.ledger.cleanup_complete


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_open_failure_publishes_terminal_snapshot(
    integrated,
    exception_type,
):
    session = integrated.session

    primary = exception_type("claim failure")

    def fail():
        raise primary

    integrated.external.hooks["claim_data"] = fail

    with pytest.raises(exception_type) as caught:
        session.open()

    assert caught.value is primary

    snapshot = session.ledger

    assert isinstance(snapshot, OwnershipSnapshot)
    assert snapshot.finished
    assert snapshot.faulted
    assert not snapshot.cleanup_complete

    assert session.state is SessionState.FAULTED

    assert snapshot.state(
        USBResource.DATA_INTERFACE
    ) is ResourceState.UNCERTAIN


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_close_failure_publishes_terminal_snapshot(
    integrated,
    exception_type,
):
    session = integrated.session

    session.open()

    acquired = session.ledger
    primary = exception_type("release failure")

    def fail():
        raise primary

    integrated.external.hooks["release_data"] = fail

    expected = (
        USBSessionError
        if exception_type is RuntimeError
        else exception_type
    )

    with pytest.raises(expected) as caught:
        session.close()

    if exception_type is RuntimeError:
        assert caught.value.__cause__ is primary
    else:
        assert caught.value is primary

    snapshot = session.ledger

    assert snapshot is not acquired
    assert snapshot.finished
    assert snapshot.faulted
    assert not snapshot.cleanup_complete

    assert acquired.ready_candidate
    assert not acquired.finished

    assert session.state is SessionState.FAULTED


def test_foreign_rejection_does_not_publish(integrated):
    session = integrated.session

    session.open()

    acquired = session.ledger
    results = Queue()

    def foreign():
        try:
            session.close()
        except BaseException as exc:
            results.put(exc)
        else:
            results.put(None)

    thread = Thread(target=foreign, daemon=True)

    thread.start()
    thread.join(5)

    assert not thread.is_alive()

    assert type(results.get(timeout=5)) is USBExecutionError

    assert session.ledger is acquired

    session.close()


def test_concurrent_reader_sees_stable_boundaries(
    integrated,
):
    session = integrated.session

    entered_open = Event()
    resume_open = Event()

    opened = Event()
    start_close = Event()

    entered_close = Event()
    resume_close = Event()

    results = Queue()

    def pause_open():
        entered_open.set()
        assert resume_open.wait(5)

    def pause_close():
        entered_close.set()
        assert resume_close.wait(5)

    integrated.external.hooks["claim_data"] = pause_open
    integrated.external.hooks["release_data"] = pause_close

    def owner():
        try:
            session.open()
            opened.set()

            assert start_close.wait(5)

            session.close()

        except BaseException as exc:
            results.put(exc)
        else:
            results.put(None)

    thread = Thread(target=owner, daemon=True)
    thread.start()

    try:
        assert entered_open.wait(5)

        for _ in range(100):
            assert session.ledger is None

        resume_open.set()

        assert opened.wait(5)

        acquired = session.ledger

        assert acquired.ready_candidate

        start_close.set()

        assert entered_close.wait(5)

        for _ in range(100):
            assert session.ledger is acquired

    finally:
        resume_open.set()
        start_close.set()
        resume_close.set()

        thread.join(5)

    assert not thread.is_alive()

    result = results.get(timeout=5)

    if result is not None:
        raise result

    assert session.ledger is not acquired
    assert session.ledger.cleanup_complete

    assert acquired.ready_candidate

    assert_closed(integrated)
