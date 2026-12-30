"""USBSession thread affinity and admission integration tests.

All backend operations are simulated.
"""

from threading import Event, Thread

import pytest

from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionError,
)

from mac3_controller.transports.usb_session import (
    SessionState,
)

from test_usb_session import rig


def run_thread(function):
    result = []

    def target():
        try:
            result.append(("ok", function()))
        except BaseException as exc:
            result.append(("error", exc))

    thread = Thread(target=target, daemon=True)
    thread.start()
    thread.join(timeout=5)

    assert not thread.is_alive(), "Worker did not terminate"
    assert len(result) == 1

    return result[0]


def gate_snapshot(session):
    # Controlled white-box inspection.
    # No public mutable gate accessor is introduced.
    return session._execution_gate.snapshot()


def assert_rejected(function):
    status, result = run_thread(function)

    assert status == "error"
    assert isinstance(result, USBExecutionError)


def test_construction_does_not_bind_session(rig):
    assert rig.session.state is SessionState.NEW

    assert (
        gate_snapshot(rig.session).state
        is ExecutionState.UNBOUND
    )

    assert not rig.backend.mock_calls


def test_construct_in_main_open_and_close_in_worker(rig):
    def worker():
        rig.session.open()

        assert rig.session.state is SessionState.ACQUIRED

        rig.session.close()

        assert rig.session.state is SessionState.CLOSED

    status, result = run_thread(worker)

    assert status == "ok", result
    assert rig.session.cleanup_complete

    assert (
        gate_snapshot(rig.session).state
        is ExecutionState.IDLE
    )


@pytest.mark.parametrize("operation", ["open", "close"])
def test_foreign_operation_after_open_has_no_effect(
    rig,
    operation,
):
    rig.session.open()

    before = gate_snapshot(rig.session)
    backend_calls = list(rig.backend.mock_calls)
    discovery_calls = list(rig.discover.mock_calls)
    validation_calls = list(rig.revalidate.mock_calls)
    errors = rig.session.errors

    assert_rejected(
        getattr(rig.session, operation)
    )

    assert rig.session.state is SessionState.ACQUIRED
    assert rig.session.errors == errors
    assert gate_snapshot(rig.session) == before

    assert rig.backend.mock_calls == backend_calls
    assert rig.discover.mock_calls == discovery_calls
    assert rig.revalidate.mock_calls == validation_calls

    rig.session.close()

    assert rig.session.cleanup_complete


@pytest.mark.parametrize("operation", ["open", "close"])
def test_foreign_operation_after_close_has_no_effect(
    rig,
    operation,
):
    rig.session.open()
    rig.session.close()

    before = gate_snapshot(rig.session)
    backend_calls = list(rig.backend.mock_calls)
    errors = rig.session.errors

    assert_rejected(
        getattr(rig.session, operation)
    )

    assert rig.session.state is SessionState.CLOSED
    assert rig.session.cleanup_complete
    assert rig.session.errors == errors
    assert rig.backend.mock_calls == backend_calls
    assert gate_snapshot(rig.session) == before


def test_owner_can_close_idempotently(rig):
    rig.session.open()
    rig.session.close()

    calls = list(rig.backend.mock_calls)

    for _ in range(3):
        rig.session.close()

    assert rig.backend.mock_calls == calls
    assert rig.session.cleanup_complete

    assert (
        gate_snapshot(rig.session).state
        is ExecutionState.IDLE
    )


@pytest.mark.parametrize("operation", ["open", "close"])
def test_close_before_open_binds_owner(rig, operation):
    rig.session.close()

    calls = list(rig.backend.mock_calls)
    state = rig.session.state

    assert_rejected(
        getattr(rig.session, operation)
    )

    assert rig.session.state is state
    assert rig.backend.mock_calls == calls


@pytest.mark.parametrize("operation", ["open", "close"])
@pytest.mark.parametrize(
    "stage",
    [
        "select",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
    ],
)
def test_reentrant_public_operation_during_open(
    rig,
    operation,
    stage,
):
    method = getattr(rig.backend, stage)
    previous_return = method.return_value

    observed = []

    def callback(*args, **kwargs):
        before = gate_snapshot(rig.session)
        calls = list(rig.backend.mock_calls)
        errors = rig.session.errors

        assert before.state is ExecutionState.BUSY
        assert before.operation == "open"

        with pytest.raises(USBExecutionError):
            getattr(rig.session, operation)()

        assert rig.backend.mock_calls == calls
        assert rig.session.errors == errors
        assert gate_snapshot(rig.session) == before

        observed.append(stage)

        return previous_return

    method.side_effect = callback

    rig.session.open()

    assert observed == [stage]
    assert rig.session.state is SessionState.ACQUIRED

    rig.session.close()

    assert rig.session.cleanup_complete


@pytest.mark.parametrize("operation", ["open", "close"])
@pytest.mark.parametrize(
    "stage",
    [
        "release_data",
        "restore_cdc",
        "dispose",
    ],
)
def test_reentrant_public_operation_during_close(
    rig,
    operation,
    stage,
):
    rig.session.open()

    method = getattr(rig.backend, stage)
    previous_return = method.return_value

    observed = []

    def callback(*args, **kwargs):
        before = gate_snapshot(rig.session)
        calls = list(rig.backend.mock_calls)
        errors = rig.session.errors

        assert before.state is ExecutionState.BUSY
        assert before.operation == "close"

        with pytest.raises(USBExecutionError):
            getattr(rig.session, operation)()

        assert rig.backend.mock_calls == calls
        assert rig.session.errors == errors
        assert gate_snapshot(rig.session) == before

        observed.append(stage)

        return previous_return

    method.side_effect = callback

    rig.session.close()

    assert observed == [stage]
    assert rig.session.cleanup_complete


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_rollback_retains_original_open_permit(
    rig,
    exception_type,
):
    primary = exception_type("primary acquisition failure")

    rig.backend.claim_data.side_effect = primary

    observed = []

    def dispose(*args, **kwargs):
        snapshot = gate_snapshot(rig.session)

        assert snapshot.state is ExecutionState.BUSY
        assert snapshot.operation == "open"

        with pytest.raises(USBExecutionError):
            rig.session.close()

        observed.append(snapshot)

    rig.backend.dispose.side_effect = dispose

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    assert caught.value is primary
    assert len(observed) == 1
    assert rig.backend.dispose.call_count == 1

    assert rig.session.state is SessionState.FAULTED

    assert (
        gate_snapshot(rig.session).state
        is ExecutionState.IDLE
    )


@pytest.mark.parametrize("operation", ["open", "close"])
def test_foreign_operation_during_active_open(
    rig,
    operation,
):
    entered = Event()
    release = Event()
    result = []

    def select(*args, **kwargs):
        entered.set()

        assert release.wait(timeout=5)

    rig.backend.select.side_effect = select

    def worker():
        try:
            rig.session.open()
            rig.session.close()
            result.append(("ok", None))
        except BaseException as exc:
            result.append(("error", exc))

    thread = Thread(target=worker, daemon=True)
    thread.start()

    try:
        assert entered.wait(timeout=5)

        before = gate_snapshot(rig.session)
        calls = list(rig.backend.mock_calls)
        errors = rig.session.errors

        assert before.state is ExecutionState.BUSY
        assert before.operation == "open"

        with pytest.raises(USBExecutionError):
            getattr(rig.session, operation)()

        assert rig.backend.mock_calls == calls
        assert rig.session.errors == errors
        assert gate_snapshot(rig.session) == before

    finally:
        release.set()
        thread.join(timeout=5)

    assert not thread.is_alive()
    assert result == [("ok", None)]
    assert rig.session.cleanup_complete


def test_owner_thread_termination_does_not_transfer_affinity(
    rig,
):
    status, result = run_thread(rig.session.close)

    assert status == "ok", result

    calls = list(rig.backend.mock_calls)

    with pytest.raises(USBExecutionError):
        rig.session.close()

    assert rig.backend.mock_calls == calls
