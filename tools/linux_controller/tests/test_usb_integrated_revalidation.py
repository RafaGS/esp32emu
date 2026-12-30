"""Integrated revalidation failures against simulated sysfs."""

from pathlib import Path

import pytest

from mac3_controller.transports.usb_backend import BackendState
from mac3_controller.transports.usb_execution import ExecutionState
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
)


SCENARIOS = (
    "missing-device",
    "changed-address",
    "changed-serial",
    "unauthorized",
    "changed-configuration",
    "changed-endpoint",
    "changed-control-driver",
    "missing-data-driver",
)


def mutate(external, scenario):
    path = Path(external.instance.sysfs_path)

    assert path.is_dir()

    if scenario == "missing-device":
        destination = path.parent / "_removed_device"
        assert not destination.exists()
        path.rename(destination)
        assert not path.exists()

    elif scenario == "changed-address":
        target = path / "devnum"
        old = int(target.read_text().strip())
        new = 31 if old != 31 else 32
        target.write_text(f"{new}\n")
        assert int(target.read_text().strip()) != old

    elif scenario == "changed-serial":
        target = path / "serial"
        old = target.read_text().strip()
        target.write_text("DIFFERENT-SERIAL\n")
        assert target.read_text().strip() != old

    elif scenario == "unauthorized":
        target = path / "authorized"
        assert target.read_text().strip() == "1"
        target.write_text("0\n")

    elif scenario == "changed-configuration":
        target = path / "bConfigurationValue"
        assert target.read_text().strip() == "1"
        target.write_text("2\n")

    elif scenario == "changed-endpoint":
        candidates = list(
            path.rglob("ep_81/wMaxPacketSize")
        )
        assert len(candidates) == 1

        target = candidates[0]
        old = target.read_text().strip()
        assert int(old, 16) == 64

        target.write_text("0020\n")
        assert int(target.read_text().strip(), 16) == 32

    elif scenario == "changed-control-driver":
        target = external.links[0]
        assert not target.is_symlink()

        target.symlink_to(external.cdc)
        assert target.is_symlink()

    elif scenario == "missing-data-driver":
        target = external.links[1]
        assert target.is_symlink()

        target.unlink()
        assert not target.is_symlink()

    else:
        raise AssertionError(scenario)

    print(f"EXTERNAL_MUTATION_VERIFIED={scenario}")


def assert_rejected_cleanup(rig):
    session = rig.session
    backend = rig.backend
    external = rig.external
    ledger = session.ledger

    assert session.state is SessionState.FAULTED
    assert backend.state is BackendState.DISPOSED

    assert not session.cleanup_complete
    assert not ledger.cleanup_complete

    assert ledger.finished
    assert ledger.errors
    assert session.errors

    assert not ledger.ready_candidate

    assert ledger.state(
        USBResource.HANDLE
    ) is ResourceState.NOT_ACQUIRED

    assert ledger.state(
        USBResource.CDC_DETACH
    ) is ResourceState.UNCERTAIN

    assert ledger.state(
        USBResource.DATA_INTERFACE
    ) is ResourceState.UNCERTAIN

    assert session._dispose_attempted
    assert session._dispose_succeeded

    assert not backend.has_local_reference

    assert external.disposed
    assert not external.handle_open

    assert external.names() == OPEN_EVENTS + ["dispose"]

    external.util.release_interface.assert_not_called()
    external.device.attach_kernel_driver.assert_not_called()
    external.util.dispose_resources.assert_called_once_with(
        external.device
    )

    assert rig.gate.snapshot().state is ExecutionState.IDLE

    print("NO_EXPLICIT_RELEASE_OR_RESTORE")
    print("LOCAL_HANDLE_DISPOSED_ONCE")
    print("UNCERTAIN_INTERFACE_OWNERSHIP_PRESERVED")


def assert_no_recovery_retry(rig):
    session = rig.session
    ledger = session.ledger
    external = rig.external

    before = (
        tuple(external.names()),
        ledger.events,
        ledger.errors,
        session.errors,
        tuple(external.device.mock_calls),
        tuple(external.util.mock_calls),
        tuple(external.core.mock_calls),
        tuple(external.libusb1.mock_calls),
    )

    for _ in range(3):
        with pytest.raises(USBSessionError):
            session.close()

        with pytest.raises(USBSessionError):
            session.open()

        after = (
            tuple(external.names()),
            ledger.events,
            ledger.errors,
            session.errors,
            tuple(external.device.mock_calls),
            tuple(external.util.mock_calls),
            tuple(external.core.mock_calls),
            tuple(external.libusb1.mock_calls),
        )

        assert after == before

        assert session.state is SessionState.FAULTED
        assert not session.cleanup_complete

        assert rig.gate.snapshot().state is ExecutionState.IDLE

    print("NO_REOPEN_OR_CLEANUP_RETRY")


@pytest.mark.parametrize("scenario", SCENARIOS)
def test_revalidation_failure_before_cleanup(
    integrated,
    scenario,
):
    rig = integrated

    rig.session.open()
    assert_acquired(rig)

    assert rig.external.names() == OPEN_EVENTS

    mutate(rig.external, scenario)

    with pytest.raises(USBSessionError):
        rig.session.close()

    assert_rejected_cleanup(rig)
    assert_no_recovery_retry(rig)

    print(
        f"REVALIDATION_CASE_VERIFIED={scenario} "
        f"session={rig.session.state.name} "
        f"backend={rig.backend.state.name} "
        f"cleanup_complete={rig.session.cleanup_complete}"
    )
