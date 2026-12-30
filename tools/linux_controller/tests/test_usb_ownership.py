import pytest

from mac3_controller.transports.usb_discovery import (
    discover_usb,
)

from mac3_controller.transports.usb_ownership import (
    CleanupAction,
    ResourceState,
    USBOwnership,
    USBOwnershipError,
    USBResource,
)

from test_usb_discovery import make_device


H = USBResource.HANDLE
D = USBResource.CDC_DETACH
I = USBResource.DATA_INTERFACE

NONE = ResourceState.NOT_ACQUIRED
OWNED = ResourceState.ACQUIRED
UNKNOWN = ResourceState.UNCERTAIN


@pytest.fixture
def ledger(tmp_path):
    make_device(tmp_path)

    device, = discover_usb(sysfs_root=tmp_path)

    return USBOwnership(device.instance)


def acquire(ledger, resource):
    ledger.begin_acquire(resource)
    ledger.acquire_succeeded(resource)


def release(
    ledger,
    resource,
    *,
    same_instance=True,
    interfaces_free=True,
):
    ledger.begin_release(
        resource,
        same_instance=same_instance,
        interfaces_free=interfaces_free,
    )

    ledger.release_succeeded(resource)


def acquire_all(ledger):
    for resource in (H, D, I):
        acquire(ledger, resource)


def test_initial(ledger):
    assert not ledger.ready_candidate
    assert not ledger.cleanup_complete
    assert not ledger.faulted

    for resource in USBResource:
        assert ledger.state(resource) is NONE


def test_complete_lifecycle(ledger):
    acquire_all(ledger)

    assert ledger.ready_candidate

    ledger.begin_cleanup()

    assert not ledger.ready_candidate

    for resource in (I, D, H):
        release(ledger, resource)

    assert ledger.finish_cleanup(
        restored_verified=True
    )

    assert ledger.cleanup_complete
    assert ledger.finished
    assert not ledger.faulted
    assert len(ledger.events) == 12


@pytest.mark.parametrize("resource", [D, I])
def test_acquire_requires_handle(ledger, resource):
    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(resource)


def test_claim_requires_detach(ledger):
    acquire(ledger, H)

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(I)


def test_duplicate_acquisition(ledger):
    acquire(ledger, H)

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(H)


def test_success_without_attempt(ledger):
    with pytest.raises(USBOwnershipError):
        ledger.acquire_succeeded(H)


def test_release_without_attempt(ledger):
    with pytest.raises(USBOwnershipError):
        ledger.release_succeeded(H)


def test_acquisition_failure_without_effect(ledger):
    ledger.begin_acquire(H)

    ledger.acquire_failed(
        H,
        "confirmed failure",
        confirmed_no_effect=True,
    )

    assert ledger.state(H) is NONE
    assert ledger.faulted

    ledger.begin_cleanup()

    assert ledger.cleanup_actions() == ()

    assert ledger.finish_cleanup(
        restored_verified=True
    )


def test_uncertain_handle_acquisition(ledger):
    ledger.begin_acquire(H)
    ledger.acquire_failed(H, "unknown outcome")

    assert ledger.state(H) is UNKNOWN
    assert ledger.faulted

    ledger.begin_cleanup()

    assert ledger.cleanup_actions() == (
        CleanupAction.DISPOSE_HANDLE,
    )

    release(ledger, H)

    assert ledger.state(H) is NONE
    assert ledger.errors
    assert ledger.faulted

    assert not ledger.finish_cleanup(
        restored_verified=True
    )


def test_uncertain_detach_no_attach(ledger):
    acquire(ledger, H)

    ledger.begin_acquire(D)
    ledger.acquire_failed(D, "detach error")

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=True,
    ) == (CleanupAction.DISPOSE_HANDLE,)

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(
            D,
            same_instance=True,
            interfaces_free=True,
        )


def test_uncertain_claim_no_release(ledger):
    acquire(ledger, H)
    acquire(ledger, D)

    ledger.begin_acquire(I)
    ledger.acquire_failed(I, "claim error")

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=False,
    ) == (CleanupAction.DISPOSE_HANDLE,)

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(
            I,
            same_instance=True,
        )


def test_uncertain_claim_not_cleared_by_observation(ledger):
    acquire(ledger, H)
    acquire(ledger, D)

    ledger.begin_acquire(I)
    ledger.acquire_failed(I, "claim error")

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=True,
    ) == (CleanupAction.DISPOSE_HANDLE,)

    assert ledger.state(I) is UNKNOWN


def test_confirmed_claim_failure_allows_restore(ledger):
    acquire(ledger, H)
    acquire(ledger, D)

    ledger.begin_acquire(I)

    ledger.acquire_failed(
        I,
        "confirmed no claim",
        confirmed_no_effect=True,
    )

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=True,
    ) == (CleanupAction.RESTORE_CDC,)

    release(ledger, D)
    release(ledger, H)

    assert ledger.finish_cleanup(
        restored_verified=True
    )


def test_fault_prevents_acquisition(ledger):
    acquire(ledger, H)

    ledger.mark_fault()

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(D)


def test_fault_prevents_ready(ledger):
    acquire_all(ledger)

    ledger.mark_fault()

    assert not ledger.ready_candidate


def test_fault_does_not_prevent_cleanup(ledger):
    acquire_all(ledger)

    ledger.mark_fault()
    ledger.begin_cleanup()

    for resource in (I, D, H):
        release(ledger, resource)

    assert ledger.finish_cleanup(
        restored_verified=True
    )

    assert ledger.faulted


def test_cleanup_forbidden_during_acquisition(ledger):
    ledger.begin_acquire(H)

    with pytest.raises(USBOwnershipError):
        ledger.begin_cleanup()


def test_acquisition_forbidden_during_cleanup(ledger):
    ledger.begin_cleanup()

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(H)


def test_release_forbidden_before_cleanup(ledger):
    acquire_all(ledger)

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(
            I,
            same_instance=True,
        )


def test_release_order(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(
            D,
            same_instance=True,
            interfaces_free=True,
        )

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=True,
    ) == (CleanupAction.RELEASE_DATA,)


def test_no_restore_if_interfaces_busy(ledger):
    acquire(ledger, H)
    acquire(ledger, D)

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=False,
    ) == (CleanupAction.DISPOSE_HANDLE,)


def test_no_restore_on_replacement(ledger):
    acquire(ledger, H)
    acquire(ledger, D)

    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=False,
        interfaces_free=True,
    ) == (CleanupAction.DISPOSE_HANDLE,)


def test_no_explicit_release_on_replacement(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    assert ledger.cleanup_actions(
        same_instance=False,
        interfaces_free=True,
    ) == (CleanupAction.DISPOSE_HANDLE,)


def test_dispose_preserves_uncertainty(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    release(
        ledger,
        H,
        same_instance=False,
    )

    assert ledger.state(H) is NONE
    assert ledger.state(D) is UNKNOWN
    assert ledger.state(I) is UNKNOWN

    assert not ledger.finish_cleanup(
        restored_verified=False
    )


def test_release_failure_blocks_attach(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    ledger.begin_release(
        I,
        same_instance=True,
    )

    ledger.release_failed(I, "release error")

    assert ledger.state(I) is UNKNOWN

    assert ledger.cleanup_actions(
        same_instance=True,
        interfaces_free=True,
    ) == (CleanupAction.DISPOSE_HANDLE,)


def test_attach_failure(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    release(ledger, I)

    ledger.begin_release(
        D,
        same_instance=True,
        interfaces_free=True,
    )

    ledger.release_failed(D, "attach error")

    release(ledger, H)

    assert ledger.state(D) is UNKNOWN

    assert not ledger.finish_cleanup(
        restored_verified=True
    )


def test_dispose_failure(ledger):
    acquire(ledger, H)
    ledger.begin_cleanup()

    ledger.begin_release(H)
    ledger.release_failed(H, "dispose error")

    assert ledger.state(H) is UNKNOWN
    assert ledger.cleanup_actions() == ()

    assert not ledger.finish_cleanup(
        restored_verified=True
    )


def test_finish_requires_external_verification(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    for resource in (I, D, H):
        release(ledger, resource)

    assert not ledger.finish_cleanup(
        restored_verified=False
    )

    assert ledger.errors


def test_finish_with_resources_outstanding(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    assert not ledger.finish_cleanup(
        restored_verified=True
    )

    assert ledger.state(H) is OWNED
    assert ledger.state(D) is OWNED
    assert ledger.state(I) is OWNED


def test_finish_during_release_rejected(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    ledger.begin_release(
        I,
        same_instance=True,
    )

    with pytest.raises(USBOwnershipError):
        ledger.finish_cleanup(
            restored_verified=True
        )


def test_finished_ledger_not_reusable(ledger):
    ledger.begin_cleanup()

    assert ledger.finish_cleanup(
        restored_verified=True
    )

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(H)


def test_finished_ledger_cannot_finish_twice(ledger):
    ledger.begin_cleanup()
    ledger.finish_cleanup(restored_verified=True)

    with pytest.raises(USBOwnershipError):
        ledger.finish_cleanup(
            restored_verified=True
        )


def test_event_history(ledger):
    acquire(ledger, H)

    events = ledger.events

    assert isinstance(events, tuple)
    assert len(events) == 2

    assert events[0].previous is NONE
    assert events[0].current is ResourceState.ACQUIRING
    assert events[1].current is OWNED


def test_default_cleanup_does_not_assume_identity(ledger):
    acquire_all(ledger)
    ledger.begin_cleanup()

    assert ledger.cleanup_actions() == (
        CleanupAction.DISPOSE_HANDLE,
    )


def test_uncertain_acquisition_records_error(ledger):
    ledger.begin_acquire(H)
    ledger.acquire_failed(H, "example error")

    assert ledger.errors
    assert "example error" in ledger.errors[0]


# D.1-B-R: local cleanup after uncertain handle acquisition.


def uncertain_handle(ledger):
    ledger.begin_acquire(H)
    ledger.acquire_failed(H, "partial open")
    ledger.begin_cleanup()


@pytest.mark.parametrize(
    "same_instance,interfaces_free",
    [
        (False, False),
        (False, True),
        (True, False),
        (True, True),
    ],
)
def test_uncertain_handle_local_dispose_authorized(
    ledger,
    same_instance,
    interfaces_free,
):
    uncertain_handle(ledger)

    assert ledger.cleanup_actions(
        same_instance=same_instance,
        interfaces_free=interfaces_free,
    ) == (CleanupAction.DISPOSE_HANDLE,)


def test_uncertain_handle_dispose_transition(ledger):
    uncertain_handle(ledger)

    ledger.begin_release(H)

    assert ledger.state(H) is ResourceState.RELEASING

    event = ledger.events[-1]

    assert event.resource is H
    assert event.previous is UNKNOWN
    assert event.current is ResourceState.RELEASING

    ledger.release_succeeded(H)

    assert ledger.state(H) is NONE


def test_uncertain_handle_dispose_preserves_errors(ledger):
    uncertain_handle(ledger)

    errors = ledger.errors

    release(ledger, H)

    assert ledger.errors == errors
    assert ledger.faulted
    assert not ledger.ready_candidate

    assert not ledger.finish_cleanup(
        restored_verified=True
    )


def test_uncertain_handle_dispose_failure(ledger):
    uncertain_handle(ledger)

    ledger.begin_release(H)
    ledger.release_failed(H, "dispose failed")

    assert ledger.state(H) is UNKNOWN
    assert ledger.faulted
    assert len(ledger.errors) == 2

    assert ledger.cleanup_actions() == ()

    assert not ledger.finish_cleanup(
        restored_verified=True
    )


def test_uncertain_handle_failed_dispose_not_retried(ledger):
    uncertain_handle(ledger)

    ledger.begin_release(H)
    ledger.release_failed(H, "dispose failed")

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(H)


def test_uncertain_handle_successful_dispose_not_repeated(
    ledger,
):
    uncertain_handle(ledger)

    release(ledger, H)

    assert ledger.cleanup_actions() == ()

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(H)


@pytest.mark.parametrize("resource", [D, I])
def test_uncertain_handle_no_interface_cleanup(
    ledger,
    resource,
):
    uncertain_handle(ledger)

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(
            resource,
            same_instance=True,
            interfaces_free=True,
        )


def test_uncertain_handle_dispose_no_reacquisition(ledger):
    uncertain_handle(ledger)

    release(ledger, H)

    with pytest.raises(USBOwnershipError):
        ledger.begin_acquire(H)


def test_uncertain_handle_dispose_requires_cleanup(ledger):
    ledger.begin_acquire(H)
    ledger.acquire_failed(H, "partial open")

    assert ledger.cleanup_actions() == ()

    with pytest.raises(USBOwnershipError):
        ledger.begin_release(H)


def test_uncertain_handle_dispose_requires_resolution(ledger):
    uncertain_handle(ledger)

    ledger.begin_release(H)

    with pytest.raises(USBOwnershipError):
        ledger.finish_cleanup(restored_verified=True)


def test_uncertain_handle_dispose_without_restore(ledger):
    uncertain_handle(ledger)

    release(ledger, H)

    assert not ledger.finish_cleanup(
        restored_verified=False
    )

    assert ledger.finished
    assert ledger.state(H) is NONE
    assert ledger.faulted
    assert ledger.errors


def test_uncertain_handle_confirmed_no_effect(ledger):
    ledger.begin_acquire(H)

    ledger.acquire_failed(
        H,
        "confirmed no effect",
        confirmed_no_effect=True,
    )

    ledger.begin_cleanup()

    assert ledger.state(H) is NONE
    assert ledger.cleanup_actions() == ()

    assert ledger.finish_cleanup(
        restored_verified=True
    )
