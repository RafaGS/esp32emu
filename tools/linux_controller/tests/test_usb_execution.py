"""Hardware-free tests for USB execution authorization."""

from dataclasses import FrozenInstanceError
from queue import Queue
from threading import Barrier, Event, Thread

import pytest

from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionError,
    USBExecutionGate,
)


TIMEOUT = 5


def run_thread(operation):
    results = Queue()

    def worker():
        try:
            results.put(("ok", operation()))
        except BaseException as exc:
            results.put(("error", exc))

    thread = Thread(target=worker, daemon=True)
    thread.start()
    thread.join(TIMEOUT)

    assert not thread.is_alive(), "Worker did not terminate"

    return results.get(timeout=TIMEOUT)


def test_initial_state():
    gate = USBExecutionGate()
    snapshot = gate.snapshot()

    assert snapshot.state is ExecutionState.UNBOUND
    assert snapshot.operation is None
    assert snapshot.backend_operation is None


def test_snapshot_is_immutable():
    snapshot = USBExecutionGate().snapshot()

    with pytest.raises(FrozenInstanceError):
        snapshot.operation = "modified"


@pytest.mark.parametrize(
    "name",
    [None, "", " ", 0, True, [], object()],
)
def test_invalid_public_operation_name(name):
    gate = USBExecutionGate()

    with pytest.raises(ValueError):
        with gate.operation(name):
            pytest.fail("Invalid operation admitted")

    assert gate.snapshot().state is ExecutionState.UNBOUND


def test_context_creation_does_not_bind_thread():
    gate = USBExecutionGate()

    context = gate.operation("open")

    assert gate.snapshot().state is ExecutionState.UNBOUND

    with context:
        assert gate.snapshot().state is ExecutionState.BUSY


def test_normal_public_operation():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        assert permit is not None
        assert gate.snapshot().state is ExecutionState.BUSY
        assert gate.snapshot().operation == "open"

    assert gate.snapshot().state is ExecutionState.IDLE
    assert gate.snapshot().operation is None


def test_sequential_operations_have_distinct_permits():
    gate = USBExecutionGate()

    with gate.operation("open") as first:
        pass

    with gate.operation("close") as second:
        assert first is not second


def test_construction_and_execution_on_different_threads():
    gate = USBExecutionGate()

    def worker():
        with gate.operation("open"):
            assert gate.snapshot().state is ExecutionState.BUSY

        with gate.operation("close"):
            pass

    status, result = run_thread(worker)

    assert status == "ok", result
    assert gate.snapshot().state is ExecutionState.IDLE

    with pytest.raises(USBExecutionError):
        with gate.operation("foreign"):
            pytest.fail("Affinity transferred")


@pytest.mark.parametrize("outer", ["open", "close"])
@pytest.mark.parametrize("inner", ["open", "close"])
def test_public_reentrancy(outer, inner):
    gate = USBExecutionGate()

    with gate.operation(outer) as permit:
        before = gate.snapshot()

        with pytest.raises(USBExecutionError):
            with gate.operation(inner):
                pytest.fail("Reentrant operation admitted")

        assert gate.snapshot() == before

        with gate.backend_operation(permit, "authorized"):
            pass

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, ValueError, KeyboardInterrupt, SystemExit],
)
def test_public_exception_preserves_identity(exception_type):
    gate = USBExecutionGate()
    primary = exception_type("primary")

    with pytest.raises(exception_type) as caught:
        with gate.operation("open"):
            raise primary

    assert caught.value is primary
    assert gate.snapshot().state is ExecutionState.IDLE

    with gate.operation("close"):
        pass


def test_backend_operation_requires_public_operation():
    gate = USBExecutionGate()

    with pytest.raises(USBExecutionError):
        with gate.backend_operation(object(), "select"):
            pytest.fail("Backend admitted without lifecycle")

    assert gate.snapshot().state is ExecutionState.UNBOUND


@pytest.mark.parametrize(
    "name",
    [None, "", " ", 0, True, [], object()],
)
def test_invalid_backend_operation_name(name):
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        before = gate.snapshot()

        with pytest.raises(ValueError):
            with gate.backend_operation(permit, name):
                pytest.fail("Invalid backend name admitted")

        assert gate.snapshot() == before


def test_sequential_backend_operations():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        for name in ("select", "open_handle", "claim_data"):
            with gate.backend_operation(permit, name):
                snapshot = gate.snapshot()

                assert snapshot.state is ExecutionState.BUSY
                assert snapshot.operation == "open"
                assert snapshot.backend_operation == name

            assert gate.snapshot().backend_operation is None

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize("permit", [None, object(), 0, "fake"])
def test_invalid_backend_permit(permit):
    gate = USBExecutionGate()

    with gate.operation("open"):
        before = gate.snapshot()

        with pytest.raises(USBExecutionError):
            with gate.backend_operation(permit, "select"):
                pytest.fail("Invalid permit admitted")

        assert gate.snapshot() == before


def test_expired_permit():
    gate = USBExecutionGate()

    with gate.operation("open") as old:
        pass

    with pytest.raises(USBExecutionError):
        with gate.backend_operation(old, "select"):
            pytest.fail("Expired permit admitted")

    with gate.operation("close") as new:
        assert new is not old

        with pytest.raises(USBExecutionError):
            with gate.backend_operation(old, "dispose"):
                pytest.fail("Old permit reused")

        with gate.backend_operation(new, "dispose"):
            pass


def test_permit_from_another_gate():
    first = USBExecutionGate()
    second = USBExecutionGate()

    with first.operation("open") as foreign:
        with second.operation("open") as local:
            with pytest.raises(USBExecutionError):
                with second.backend_operation(foreign, "select"):
                    pytest.fail("Foreign permit admitted")

            with second.backend_operation(local, "select"):
                pass


@pytest.mark.parametrize(
    "inner",
    ["select", "dispose", "release_data"],
)
def test_backend_reentrancy(inner):
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        with gate.backend_operation(permit, "outer"):
            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                with gate.backend_operation(permit, inner):
                    pytest.fail("Nested backend operation admitted")

            assert gate.snapshot() == before

        with gate.backend_operation(permit, "next"):
            pass


def test_public_reentrancy_during_backend_operation():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        with gate.backend_operation(permit, "select"):
            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                with gate.operation("close"):
                    pytest.fail("Nested close admitted")

            assert gate.snapshot() == before


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, ValueError, KeyboardInterrupt, SystemExit],
)
def test_backend_exception_preserves_identity(exception_type):
    gate = USBExecutionGate()
    primary = exception_type("primary")

    with gate.operation("open") as permit:
        with pytest.raises(exception_type) as caught:
            with gate.backend_operation(permit, "select"):
                raise primary

        assert caught.value is primary
        assert gate.snapshot().state is ExecutionState.BUSY
        assert gate.snapshot().backend_operation is None

        # Internal rollback remains authorized.
        with gate.backend_operation(permit, "dispose"):
            pass

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_exception_unwinds_both_levels(exception_type):
    gate = USBExecutionGate()
    primary = exception_type("primary")

    with pytest.raises(exception_type) as caught:
        with gate.operation("open") as permit:
            with gate.backend_operation(permit, "select"):
                raise primary

    assert caught.value is primary
    assert gate.snapshot().state is ExecutionState.IDLE
    assert gate.snapshot().backend_operation is None


@pytest.mark.parametrize("name", ["open", "close"])
def test_foreign_public_call_while_busy(name):
    gate = USBExecutionGate()

    def foreign():
        with gate.operation(name):
            pytest.fail("Foreign operation admitted")

    with gate.operation("open") as permit:
        before = gate.snapshot()

        status, result = run_thread(foreign)

        assert status == "error"
        assert isinstance(result, USBExecutionError)
        assert gate.snapshot() == before

        with gate.backend_operation(permit, "select"):
            pass


def test_foreign_public_call_while_idle():
    gate = USBExecutionGate()

    with gate.operation("open"):
        pass

    def foreign():
        with gate.operation("close"):
            pytest.fail("Foreign close admitted")

    before = gate.snapshot()
    status, result = run_thread(foreign)

    assert status == "error"
    assert isinstance(result, USBExecutionError)
    assert gate.snapshot() == before


def test_foreign_backend_call_with_valid_permit():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        before = gate.snapshot()

        def foreign():
            with gate.backend_operation(permit, "select"):
                pytest.fail("Foreign backend operation admitted")

        status, result = run_thread(foreign)

        assert status == "error"
        assert isinstance(result, USBExecutionError)
        assert gate.snapshot() == before


def test_snapshot_available_during_backend_operation():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        with gate.backend_operation(permit, "select"):
            status, result = run_thread(gate.snapshot)

            assert status == "ok", result
            assert result.state is ExecutionState.BUSY
            assert result.operation == "open"
            assert result.backend_operation == "select"


@pytest.mark.parametrize("round_number", range(10))
def test_concurrent_first_admission(round_number):
    gate = USBExecutionGate()

    count = 8
    barrier = Barrier(count, timeout=TIMEOUT)
    release = Event()
    results = Queue()

    def contender(index):
        try:
            barrier.wait()

            with gate.operation(f"operation-{index}"):
                results.put(("admitted", index))

                if not release.wait(TIMEOUT):
                    raise AssertionError("Release timeout")

        except USBExecutionError:
            results.put(("rejected", index))

        except BaseException as exc:
            results.put(("unexpected", exc))

    threads = [
        Thread(
            target=contender,
            args=(index,),
            daemon=True,
        )
        for index in range(count)
    ]

    for thread in threads:
        thread.start()

    try:
        observed = [
            results.get(timeout=TIMEOUT)
            for _ in range(count)
        ]

        assert sum(
            status == "admitted"
            for status, _ in observed
        ) == 1

        assert sum(
            status == "rejected"
            for status, _ in observed
        ) == count - 1

        assert gate.snapshot().state is ExecutionState.BUSY

    finally:
        release.set()

        for thread in threads:
            thread.join(TIMEOUT)

    assert all(not thread.is_alive() for thread in threads)
    assert gate.snapshot().state is ExecutionState.IDLE
    assert results.empty()


def test_terminated_owner_cannot_be_replaced():
    gate = USBExecutionGate()

    def first():
        with gate.operation("open"):
            pass

    status, result = run_thread(first)
    assert status == "ok", result

    def replacement():
        with gate.operation("close"):
            pytest.fail("Terminated owner replaced")

    for _ in range(10):
        status, result = run_thread(replacement)

        assert status == "error"
        assert isinstance(result, USBExecutionError)

    assert gate.snapshot().state is ExecutionState.IDLE


def test_thread_identity_not_numeric_identifier(monkeypatch):
    from mac3_controller.transports import usb_execution

    class SimulatedThread:
        ident = 123
        native_id = 456

        def __eq__(self, other):
            return True

    first = SimulatedThread()
    second = SimulatedThread()

    gate = USBExecutionGate()

    monkeypatch.setattr(
        usb_execution,
        "current_thread",
        lambda: first,
    )

    with gate.operation("open"):
        pass

    monkeypatch.setattr(
        usb_execution,
        "current_thread",
        lambda: second,
    )

    with pytest.raises(USBExecutionError):
        with gate.operation("close"):
            pytest.fail("Thread identity confused")

    assert gate.snapshot().state is ExecutionState.IDLE


def test_independent_gates_on_same_thread():
    first = USBExecutionGate()
    second = USBExecutionGate()

    with first.operation("open") as first_permit:
        with second.operation("open") as second_permit:
            assert first_permit is not second_permit

            with first.backend_operation(first_permit, "select"):
                with second.backend_operation(second_permit, "select"):
                    pass

    assert first.snapshot().state is ExecutionState.IDLE
    assert second.snapshot().state is ExecutionState.IDLE


# R.4-C.3-A-R.1: explicit context lifecycle hardening.


def finish_context(context):
    return context.__exit__(None, None, None)


@pytest.mark.parametrize("level", ["public", "backend"])
@pytest.mark.parametrize("attempts", [1, 3])
def test_foreign_context_finalization(level, attempts):
    gate = USBExecutionGate()

    public = gate.operation("open")
    permit = public.__enter__()

    backend = None

    if level == "backend":
        backend = gate.backend_operation(permit, "select")
        backend.__enter__()

    target = public if backend is None else backend

    try:
        before = gate.snapshot()

        for _ in range(attempts):
            status, result = run_thread(
                lambda: finish_context(target)
            )

            assert status == "error"
            assert isinstance(result, USBExecutionError)
            assert "Foreign" in str(result)
            assert gate.snapshot() == before

    finally:
        if backend is not None:
            assert finish_context(backend) is False

        assert finish_context(public) is False

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize("attempts", [1, 3])
def test_public_exit_rejected_while_backend_active(attempts):
    gate = USBExecutionGate()

    public = gate.operation("open")
    permit = public.__enter__()

    backend = gate.backend_operation(permit, "select")
    backend.__enter__()

    try:
        before = gate.snapshot()

        for _ in range(attempts):
            with pytest.raises(
                USBExecutionError,
                match="Backend operation still active",
            ):
                finish_context(public)

            assert gate.snapshot() == before

    finally:
        assert finish_context(backend) is False
        assert finish_context(public) is False

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize("level", ["public", "backend"])
def test_double_context_entry_rejected(level):
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        if level == "public":
            other = USBExecutionGate()
            context = other.operation("open")
            target_gate = other
        else:
            context = gate.backend_operation(permit, "select")
            target_gate = gate

        with context:
            before = target_gate.snapshot()

            with pytest.raises(
                USBExecutionError,
                match="already used",
            ):
                context.__enter__()

            assert target_gate.snapshot() == before


@pytest.mark.parametrize("level", ["public", "backend"])
def test_finished_context_cannot_be_entered_again(level):
    gate = USBExecutionGate()

    if level == "public":
        context = gate.operation("open")

        with context:
            pass

        before = gate.snapshot()

        with pytest.raises(USBExecutionError):
            context.__enter__()

        assert gate.snapshot() == before

    else:
        with gate.operation("open") as permit:
            context = gate.backend_operation(permit, "select")

            with context:
                pass

            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                context.__enter__()

            assert gate.snapshot() == before


@pytest.mark.parametrize("level", ["public", "backend"])
def test_finished_context_cannot_clear_new_authorization(level):
    gate = USBExecutionGate()

    if level == "public":
        old = gate.operation("open")

        with old:
            pass

        with gate.operation("close") as permit:
            with gate.backend_operation(permit, "dispose"):
                before = gate.snapshot()

                with pytest.raises(USBExecutionError):
                    finish_context(old)

                assert gate.snapshot() == before

    else:
        with gate.operation("open") as permit:
            old = gate.backend_operation(permit, "select")

            with old:
                pass

            # Use the same name to verify identity, not name.
            with gate.backend_operation(permit, "select"):
                before = gate.snapshot()

                with pytest.raises(USBExecutionError):
                    finish_context(old)

                assert gate.snapshot() == before

    assert gate.snapshot().state is ExecutionState.IDLE


def test_old_backend_context_cannot_clear_new_public_operation():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        old = gate.backend_operation(permit, "select")

        with old:
            pass

    with gate.operation("close") as permit:
        with gate.backend_operation(permit, "dispose"):
            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                finish_context(old)

            assert gate.snapshot() == before


@pytest.mark.parametrize("level", ["public", "backend"])
def test_unentered_context_cannot_finalize_active_context(level):
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        with gate.backend_operation(permit, "select"):
            if level == "public":
                unused = gate.operation("close")
            else:
                unused = gate.backend_operation(
                    permit,
                    "dispose",
                )

            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                finish_context(unused)

            assert gate.snapshot() == before


def test_unentered_public_context_cannot_bind_gate():
    gate = USBExecutionGate()
    unused = gate.operation("open")

    with pytest.raises(USBExecutionError):
        finish_context(unused)

    assert gate.snapshot().state is ExecutionState.UNBOUND


def test_rejected_backend_entry_cannot_clear_active_backend():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        with gate.backend_operation(permit, "select"):
            rejected = gate.backend_operation(permit, "dispose")

            before = gate.snapshot()

            with pytest.raises(USBExecutionError):
                rejected.__enter__()

            with pytest.raises(USBExecutionError):
                finish_context(rejected)

            assert gate.snapshot() == before


def test_rejected_public_entry_cannot_clear_active_operation():
    gate = USBExecutionGate()

    with gate.operation("open"):
        rejected = gate.operation("close")
        before = gate.snapshot()

        with pytest.raises(USBExecutionError):
            rejected.__enter__()

        with pytest.raises(USBExecutionError):
            finish_context(rejected)

        assert gate.snapshot() == before


def test_foreign_entry_does_not_consume_unused_context():
    gate = USBExecutionGate()

    with gate.operation("open"):
        pass

    context = gate.operation("close")

    status, result = run_thread(context.__enter__)

    assert status == "error"
    assert isinstance(result, USBExecutionError)
    assert gate.snapshot().state is ExecutionState.IDLE

    with context:
        assert gate.snapshot().operation == "close"


def test_rejected_reentrant_entry_can_be_admitted_later():
    gate = USBExecutionGate()

    with gate.operation("open"):
        context = gate.operation("close")

        with pytest.raises(USBExecutionError):
            context.__enter__()

    with context:
        assert gate.snapshot().operation == "close"


def test_backend_context_created_under_expired_permit():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        unused = gate.backend_operation(permit, "select")

    with gate.operation("close"):
        before = gate.snapshot()

        with pytest.raises(USBExecutionError):
            unused.__enter__()

        assert gate.snapshot() == before


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, ValueError, KeyboardInterrupt, SystemExit],
)
def test_primary_exception_after_rejected_foreign_exit(
    exception_type,
):
    gate = USBExecutionGate()
    primary = exception_type("primary")

    public = gate.operation("open")

    with pytest.raises(exception_type) as caught:
        with public as permit:
            backend = gate.backend_operation(permit, "select")

            with backend:
                for target in (public, backend):
                    status, result = run_thread(
                        lambda: finish_context(target)
                    )

                    assert status == "error"
                    assert isinstance(result, USBExecutionError)

                raise primary

    assert caught.value is primary
    assert gate.snapshot().state is ExecutionState.IDLE
    assert gate.snapshot().backend_operation is None


def test_context_created_in_main_entered_in_worker():
    gate = USBExecutionGate()
    context = gate.operation("open")

    def worker():
        with context as permit:
            with gate.backend_operation(permit, "select"):
                assert gate.snapshot().state is ExecutionState.BUSY

    status, result = run_thread(worker)

    assert status == "ok", result
    assert gate.snapshot().state is ExecutionState.IDLE

    with pytest.raises(USBExecutionError):
        with gate.operation("close"):
            pytest.fail("Affinity transferred")


def test_foreign_backend_finalization_keeps_nested_gate_busy():
    gate = USBExecutionGate()

    with gate.operation("open") as permit:
        backend = gate.backend_operation(permit, "select")

        with backend:
            status, result = run_thread(
                lambda: finish_context(backend)
            )

            assert status == "error"
            assert isinstance(result, USBExecutionError)

            with pytest.raises(
                USBExecutionError,
                match="Reentrant backend operation",
            ):
                with gate.backend_operation(permit, "dispose"):
                    pytest.fail("Backend gate was cleared")

        with gate.backend_operation(permit, "dispose"):
            pass
