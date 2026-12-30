"""Permanent backend authorization integration matrix.

All USB dependencies are mocked.
No physical USB device or serial port is accessed.
"""

from queue import Queue
from threading import Thread

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
    USBBackendError,
)
from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionError,
    USBExecutionGate,
)
from mac3_controller.transports.usb_discovery import (
    discover_usb,
)

from test_usb_discovery import make_device

from test_usb_backend_reservation import (
    make_backend,
    assert_no_usb,
    assert_reservation,
)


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

REJECTIONS = (
    "missing-permit",
    "wrong-owner",
    "invalid-permit",
    "expired-permit",
    "foreign-gate",
    "foreign-thread",
    "backend-reentrant",
)


def backend_snapshot(backend):
    return (
        backend.state,
        backend.instance,
        backend.has_local_reference,
        backend._device,
        backend._dispose_attempted,
        backend._reservation,
    )


def gate_snapshot(gate):
    public = gate.snapshot()

    with gate._lock:
        private = (
            gate._owner_thread,
            gate._permit,
            gate._operation,
            gate._backend_token,
            gate._backend_operation,
        )

    return public, private


def invoke(backend, operation, instance, **kwargs):
    method = getattr(backend, operation)

    if operation == "select":
        return method(instance, **kwargs)

    return method(**kwargs)


def verify_rejection(
    backend,
    gate,
    owner,
    instance,
    dependencies,
    operation,
    rejection,
):
    def call(**kwargs):
        return invoke(
            backend,
            operation,
            instance,
            **kwargs,
        )

    def assert_unchanged(before_backend, before_gate):
        assert backend_snapshot(backend) == before_backend
        assert gate_snapshot(gate) == before_gate
        assert_no_usb(dependencies)

    if rejection == "expired-permit":
        with gate.operation("expired") as expired:
            pass

    with gate.operation("test") as permit:
        before_backend = backend_snapshot(backend)
        before_gate = gate_snapshot(gate)

        if rejection == "missing-permit":
            with pytest.raises(TypeError) as caught:
                call(owner=owner)

            assert type(caught.value) is TypeError
            assert "permit" in str(caught.value)

        elif rejection == "wrong-owner":
            with pytest.raises(USBBackendError) as caught:
                call(
                    owner=object(),
                    permit=permit,
                )

            assert type(caught.value) is USBBackendError

        elif rejection == "invalid-permit":
            with pytest.raises(USBExecutionError) as caught:
                call(
                    owner=owner,
                    permit=object(),
                )

            assert type(caught.value) is USBExecutionError

        elif rejection == "expired-permit":
            assert expired is not permit

            with pytest.raises(USBExecutionError) as caught:
                call(
                    owner=owner,
                    permit=expired,
                )

            assert type(caught.value) is USBExecutionError

        elif rejection == "foreign-gate":
            foreign = USBExecutionGate()

            with foreign.operation("foreign") as token:
                foreign_before = gate_snapshot(foreign)

                with pytest.raises(USBExecutionError) as caught:
                    call(
                        owner=owner,
                        permit=token,
                    )

                assert type(caught.value) is USBExecutionError

                assert (
                    gate_snapshot(foreign)
                    == foreign_before
                )

            assert (
                foreign.snapshot().state
                is ExecutionState.IDLE
            )

        elif rejection == "foreign-thread":
            results = Queue()

            def worker():
                try:
                    call(
                        owner=owner,
                        permit=permit,
                    )
                except BaseException as exc:
                    results.put(exc)
                else:
                    results.put(None)

            thread = Thread(
                target=worker,
                daemon=True,
            )

            thread.start()
            thread.join(timeout=5)

            assert not thread.is_alive()

            result = results.get(timeout=1)

            assert type(result) is USBExecutionError
            assert results.empty()

        elif rejection == "backend-reentrant":
            with gate.backend_operation(
                permit,
                "outer",
            ):
                nested_before = gate_snapshot(gate)

                with pytest.raises(USBExecutionError) as caught:
                    call(
                        owner=owner,
                        permit=permit,
                    )

                assert type(caught.value) is USBExecutionError

                assert_unchanged(
                    before_backend,
                    nested_before,
                )

        else:
            pytest.fail(
                f"Unknown rejection: {rejection}"
            )

        assert_unchanged(
            before_backend,
            before_gate,
        )

        # A rejected operation must not invalidate
        # the legitimate public permit.
        backend.dispose(
            owner=owner,
            permit=permit,
        )

        assert backend.state is BackendState.DISPOSED

        assert gate_snapshot(gate) == before_gate
        assert_no_usb(dependencies)

    assert gate.snapshot().state is ExecutionState.IDLE


@pytest.mark.parametrize(
    "operation",
    OPERATIONS,
)
@pytest.mark.parametrize(
    "rejection",
    REJECTIONS,
)
def test_backend_authorization_matrix(
    tmp_path,
    operation,
    rejection,
):
    make_device(tmp_path)

    original, = discover_usb(
        sysfs_root=tmp_path
    )

    backend, config, dependencies = make_backend()

    owner = object()
    gate = USBExecutionGate()

    backend.reserve(
        owner,
        config=config,
        execution_gate=gate,
    )

    reservation = assert_reservation(
        backend,
        owner,
        config,
        gate,
    )

    assert backend.state is BackendState.NEW
    assert_no_usb(dependencies)

    verify_rejection(
        backend,
        gate,
        owner,
        original.instance,
        dependencies,
        operation,
        rejection,
    )

    assert backend._reservation is reservation
    assert not backend.has_local_reference


@pytest.mark.parametrize(
    "rejection",
    REJECTIONS,
)
def test_disposed_backend_still_requires_authorization(
    tmp_path,
    rejection,
):
    make_device(tmp_path)

    original, = discover_usb(
        sysfs_root=tmp_path
    )

    backend, config, dependencies = make_backend()

    owner = object()
    gate = USBExecutionGate()

    backend.reserve(
        owner,
        config=config,
        execution_gate=gate,
    )

    reservation = assert_reservation(
        backend,
        owner,
        config,
        gate,
    )

    with gate.operation("initial-dispose") as permit:
        backend.dispose(
            owner=owner,
            permit=permit,
        )

    assert backend.state is BackendState.DISPOSED

    terminal = backend_snapshot(backend)

    verify_rejection(
        backend,
        gate,
        owner,
        original.instance,
        dependencies,
        "dispose",
        rejection,
    )

    assert backend_snapshot(backend) == terminal
    assert backend._reservation is reservation
    assert_no_usb(dependencies)
