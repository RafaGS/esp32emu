"""Backend state validation with valid execution permits."""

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

from test_usb_backend_reservation import (
    make_backend,
    assert_no_usb,
    assert_reservation,
)

from test_usb_backend_authorization import (
    backend_snapshot,
    gate_snapshot,
)


STATE_OPERATIONS = (
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
    "release_data",
    "restore_cdc",
)


def make_reserved():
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

    assert gate.snapshot().state is ExecutionState.UNBOUND
    assert backend.state is BackendState.NEW
    assert_no_usb(dependencies)

    return (
        backend,
        config,
        dependencies,
        owner,
        gate,
        reservation,
    )


@pytest.mark.parametrize(
    "operation",
    STATE_OPERATIONS,
)
def test_authorized_original_state_validation(operation):

    (
        backend,
        config,
        dependencies,
        owner,
        gate,
        reservation,
    ) = make_reserved()

    with gate.operation("state-validation") as permit:

        before_backend = backend_snapshot(backend)
        before_gate = gate_snapshot(gate)

        with pytest.raises(USBBackendError) as caught:

            getattr(backend, operation)(
                owner=owner,
                permit=permit,
            )

        assert type(caught.value) is USBBackendError

        assert backend_snapshot(backend) == before_backend
        assert gate_snapshot(gate) == before_gate

        assert backend.state is BackendState.NEW
        assert backend.instance is None
        assert not backend.has_local_reference
        assert backend._reservation is reservation

        assert_no_usb(dependencies)

        # The valid permit remains usable.
        backend.dispose(
            owner=owner,
            permit=permit,
        )

        assert backend.state is BackendState.DISPOSED
        assert gate_snapshot(gate) == before_gate

    assert gate.snapshot().state is ExecutionState.IDLE
    assert_no_usb(dependencies)

    print(
        f"AUTHORIZED_STATE_VALIDATION_PASS={operation}"
    )


def test_new_valid_permit_idempotent_disposal():

    (
        backend,
        config,
        dependencies,
        owner,
        gate,
        reservation,
    ) = make_reserved()

    with gate.operation("first-disposal") as first:

        backend.dispose(
            owner=owner,
            permit=first,
        )

        assert backend.state is BackendState.DISPOSED

    terminal = backend_snapshot(backend)

    assert gate.snapshot().state is ExecutionState.IDLE

    with gate.operation("second-disposal") as second:

        assert second is not first

        before_gate = gate_snapshot(gate)

        # The expired permit must still be rejected.
        with pytest.raises(USBExecutionError) as caught:

            backend.dispose(
                owner=owner,
                permit=first,
            )

        assert type(caught.value) is USBExecutionError

        assert backend_snapshot(backend) == terminal
        assert gate_snapshot(gate) == before_gate

        # A new valid permit authorizes idempotent disposal.
        backend.dispose(
            owner=owner,
            permit=second,
        )

        assert backend_snapshot(backend) == terminal
        assert gate_snapshot(gate) == before_gate

        assert backend._reservation is reservation
        assert backend.state is BackendState.DISPOSED
        assert not backend.has_local_reference

    assert gate.snapshot().state is ExecutionState.IDLE
    assert_no_usb(dependencies)

    print("NEW_VALID_PERMIT_IDEMPOTENT_DISPOSAL_PASS")
