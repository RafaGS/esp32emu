"""Integrated CDC failures with incomplete external effects.

All external USB operations are simulated.
Only one CDC interface changes before the injected failure.
"""

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
)

from mac3_controller.transports.usb_execution import (
    ExecutionState,
)

from mac3_controller.transports.usb_ownership import (
    ResourceState,
    USBResource,
)

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSessionError,
)

from test_usb_integrated_session import (
    integrated,
    assert_acquired,
    OPEN_EVENTS,
    CLOSE_EVENTS,
)

from test_usb_integrated_concurrency import (
    snapshot,
)


EXCEPTIONS = (
    RuntimeError,
    KeyboardInterrupt,
    SystemExit,
)

H = USBResource.HANDLE
D = USBResource.CDC_DETACH
I = USBResource.DATA_INTERFACE

N = ResourceState.NOT_ACQUIRED
U = ResourceState.UNCERTAIN


def install_partial_effect(
    rig,
    operation,
    interface,
    primary,
):
    external = rig.external
    affected = external.links[interface]
    unaffected = external.links[1 - interface]

    observations = []

    def partial(number):
        external.record(operation)

        assert number == 0
        assert external.handle_open
        assert not external.disposed

        assert (
            rig.gate.snapshot().state
            is ExecutionState.BUSY
        )

        assert (
            rig.gate.snapshot().backend_operation
            == operation
        )

        if operation == "detach_cdc":
            external.assert_drivers(
                "cdc_acm",
                "cdc_acm",
            )

            assert affected.is_symlink()
            assert unaffected.is_symlink()

            affected.unlink()

            assert not affected.is_symlink()
            assert unaffected.is_symlink()

        elif operation == "restore_cdc":
            external.assert_drivers(None, None)

            assert not external.claimed
            assert not affected.is_symlink()
            assert not unaffected.is_symlink()

            affected.symlink_to(
                external.cdc,
                target_is_directory=True,
            )

            assert affected.is_symlink()
            assert not unaffected.is_symlink()

        else:
            raise AssertionError(operation)

        observations.append(
            (
                operation,
                interface,
                affected.is_symlink(),
                unaffected.is_symlink(),
            )
        )

        raise primary

    if operation == "detach_cdc":
        external.device.detach_kernel_driver.side_effect = (
            partial
        )
    else:
        external.device.attach_kernel_driver.side_effect = (
            partial
        )

    return observations


def assert_terminal_uncertainty(rig):
    session = rig.session
    backend = rig.backend
    external = rig.external
    ledger = session.ledger

    assert session.state is SessionState.FAULTED
    assert backend.state is BackendState.DISPOSED

    assert not session.cleanup_complete
    assert not ledger.cleanup_complete

    assert ledger.finished
    assert ledger.faulted
    assert ledger.errors
    assert session.errors

    assert ledger.state(H) is N
    assert ledger.state(D) is U
    assert ledger.state(I) is N

    assert not backend.has_local_reference

    assert external.disposed
    assert not external.handle_open
    assert not external.claimed

    external.util.dispose_resources.assert_called_once_with(
        external.device
    )

    gate = rig.gate.snapshot()

    assert gate.state is ExecutionState.IDLE
    assert gate.operation is None
    assert gate.backend_operation is None

    with rig.gate._lock:
        assert rig.gate._permit is None
        assert rig.gate._backend_token is None


def assert_no_unsafe_retry(rig):
    before = snapshot(rig)

    for _ in range(3):
        with pytest.raises(USBSessionError):
            rig.session.close()

        assert snapshot(rig) == before

        with pytest.raises(USBSessionError):
            rig.session.open()

        assert snapshot(rig) == before


@pytest.mark.parametrize(
    "interface",
    (0, 1),
    ids=("control", "data"),
)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_incomplete_cdc_detach(
    integrated,
    interface,
    exception_type,
):
    rig = integrated
    external = rig.external

    primary = exception_type(
        "partial detach failure"
    )

    observations = install_partial_effect(
        rig,
        "detach_cdc",
        interface,
        primary,
    )

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert observations == [
        (
            "detach_cdc",
            interface,
            False,
            True,
        )
    ]

    expected = ["cdc_acm", "cdc_acm"]
    expected[interface] = None

    external.assert_drivers(*expected)

    assert external.names() == [
        "find",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "dispose",
    ]

    external.device.detach_kernel_driver.assert_called_once_with(
        0
    )

    external.util.claim_interface.assert_not_called()
    external.util.release_interface.assert_not_called()
    external.device.attach_kernel_driver.assert_not_called()

    assert_terminal_uncertainty(rig)
    assert_no_unsafe_retry(rig)

    print(
        f"PARTIAL_CDC_DETACH_PASS "
        f"interface={interface} "
        f"exception={exception_type.__name__} "
        f"drivers={expected}"
    )


@pytest.mark.parametrize(
    "interface",
    (0, 1),
    ids=("control", "data"),
)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_incomplete_cdc_restore(
    integrated,
    interface,
    exception_type,
):
    rig = integrated
    external = rig.external

    rig.session.open()
    assert_acquired(rig)

    primary = exception_type(
        "partial restore failure"
    )

    observations = install_partial_effect(
        rig,
        "restore_cdc",
        interface,
        primary,
    )

    if exception_type is RuntimeError:
        with pytest.raises(USBSessionError) as caught:
            rig.session.close()

        assert caught.value.__cause__ is primary

    else:
        with pytest.raises(exception_type) as caught:
            rig.session.close()

        assert caught.value is primary

    assert observations == [
        (
            "restore_cdc",
            interface,
            True,
            False,
        )
    ]

    expected = [None, None]
    expected[interface] = "cdc_acm"

    external.assert_drivers(*expected)

    assert external.names() == (
        OPEN_EVENTS + CLOSE_EVENTS
    )

    external.device.detach_kernel_driver.assert_called_once_with(
        0
    )

    external.device.attach_kernel_driver.assert_called_once_with(
        0
    )

    external.util.claim_interface.assert_called_once_with(
        external.device,
        1,
    )

    external.util.release_interface.assert_called_once_with(
        external.device,
        1,
    )

    assert_terminal_uncertainty(rig)
    assert_no_unsafe_retry(rig)

    print(
        f"PARTIAL_CDC_RESTORE_PASS "
        f"interface={interface} "
        f"exception={exception_type.__name__} "
        f"drivers={expected}"
    )
