"""Integrated failures after simulated external side effects."""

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
    OPEN_EVENTS,
    CLOSE_EVENTS,
)


H = USBResource.HANDLE
D = USBResource.CDC_DETACH
I = USBResource.DATA_INTERFACE

N = ResourceState.NOT_ACQUIRED
U = ResourceState.UNCERTAIN

OPEN_STAGES = (
    "open_handle",
    "detach_cdc",
    "claim_data",
)

CLOSE_STAGES = (
    "release_data",
    "restore_cdc",
    "dispose",
)

EXCEPTIONS = (
    RuntimeError,
    KeyboardInterrupt,
    SystemExit,
)


def target_mock(external, stage):
    return {
        "open_handle":
            external.device.is_kernel_driver_active,
        "detach_cdc":
            external.device.detach_kernel_driver,
        "claim_data":
            external.util.claim_interface,
        "release_data":
            external.util.release_interface,
        "restore_cdc":
            external.device.attach_kernel_driver,
        "dispose":
            external.util.dispose_resources,
    }[stage]


def external_snapshot(external):
    return (
        external.handle_open,
        external.claimed,
        external.disposed,
        tuple(sorted(external.drivers().items())),
    )


def install_post_effect_failure(
    external,
    stage,
    primary,
):
    target = target_mock(external, stage)
    original = target.side_effect

    assert callable(original)

    observations = []

    def fail_after_effect(*args, **kwargs):
        before = external_snapshot(external)

        original(*args, **kwargs)

        after = external_snapshot(external)

        observations.append((before, after))

        raise primary

    target.side_effect = fail_after_effect

    return observations


def assert_effect(stage, observations):
    assert len(observations) == 1

    before, after = observations[0]

    assert before != after

    before_handle, before_claim, before_dispose, bd = before
    after_handle, after_claim, after_dispose, ad = after

    bd = dict(bd)
    ad = dict(ad)

    if stage == "open_handle":
        assert not before_handle
        assert after_handle

    elif stage == "detach_cdc":
        assert bd[0] == bd[1] == "cdc_acm"
        assert ad[0] is ad[1] is None

    elif stage == "claim_data":
        assert not before_claim
        assert after_claim
        assert ad[1] == "usbfs"

    elif stage == "release_data":
        assert before_claim
        assert not after_claim
        assert ad[1] is None

    elif stage == "restore_cdc":
        assert bd[0] is bd[1] is None
        assert ad[0] == ad[1] == "cdc_acm"

    elif stage == "dispose":
        assert before_handle
        assert not after_handle
        assert not before_dispose
        assert after_dispose

    print(
        f"EXTERNAL_EFFECT_VERIFIED stage={stage} "
        f"before={before} after={after}"
    )


def assert_uncertainty_history(ledger, resource):
    assert any(
        event.resource is resource
        and event.current is U
        for event in ledger.events
    )


def assert_terminal(rig, stage):
    ledger = rig.session.ledger

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete

    assert ledger.finished
    assert ledger.faulted
    assert ledger.errors
    assert not ledger.cleanup_complete

    assert rig.gate.snapshot().state is ExecutionState.IDLE
    assert rig.external.names().count("dispose") == 1

    assert rig.session._dispose_attempted

    if stage == "dispose":
        assert rig.backend.state is BackendState.DISPOSE_FAILED
        assert rig.backend.has_local_reference
        assert not rig.session._dispose_succeeded
        assert ledger.state(H) is U
    else:
        assert rig.backend.state is BackendState.DISPOSED
        assert not rig.backend.has_local_reference
        assert rig.session._dispose_succeeded
        assert ledger.state(H) is N

    expected = {
        "open_handle": (N, N, N),
        "detach_cdc": (N, U, N),
        "claim_data": (N, U, U),
        "release_data": (N, U, U),
        "restore_cdc": (N, U, N),
        "dispose": (U, N, N),
    }[stage]

    actual = tuple(
        ledger.state(resource)
        for resource in (H, D, I)
    )

    assert actual == expected

    uncertain_resource = {
        "open_handle": H,
        "detach_cdc": D,
        "claim_data": I,
        "release_data": I,
        "restore_cdc": D,
        "dispose": H,
    }[stage]

    assert_uncertainty_history(
        ledger,
        uncertain_resource,
    )

    assert rig.external.disposed
    assert not rig.external.handle_open

    # Physical observations must not promote uncertain
    # ownership into confirmed successful cleanup.
    expected_drivers = {
        "open_handle": ("cdc_acm", "cdc_acm"),
        "detach_cdc": (None, None),
        "claim_data": (None, "usbfs"),
        "release_data": (None, None),
        "restore_cdc": ("cdc_acm", "cdc_acm"),
        "dispose": ("cdc_acm", "cdc_acm"),
    }[stage]

    rig.external.assert_drivers(*expected_drivers)

    print(
        f"PARTIAL_EFFECT_RESULT stage={stage} "
        f"session={rig.session.state.name} "
        f"backend={rig.backend.state.name} "
        f"resources={[state.name for state in actual]} "
        f"cleanup_complete={rig.session.cleanup_complete} "
        f"events={rig.external.names()}"
    )


def assert_no_retry(rig):
    names = rig.external.names()
    ledger_events = rig.session.ledger.events
    ledger_errors = rig.session.ledger.errors
    session_errors = rig.session.errors
    external = external_snapshot(rig.external)

    for _ in range(3):
        with pytest.raises(USBSessionError):
            rig.session.close()

        assert rig.external.names() == names
        assert rig.session.ledger.events == ledger_events
        assert rig.session.ledger.errors == ledger_errors
        assert rig.session.errors == session_errors
        assert external_snapshot(rig.external) == external
        assert not rig.session.cleanup_complete

    assert rig.external.names().count("dispose") == 1


@pytest.mark.parametrize(
    "stage",
    OPEN_STAGES,
)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_open_failure_after_external_effect(
    integrated,
    stage,
    exception_type,
):
    rig = integrated

    primary = exception_type(
        f"post-effect failure: {stage}"
    )

    observations = install_post_effect_failure(
        rig.external,
        stage,
        primary,
    )

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert_effect(stage, observations)

    expected_events = (
        OPEN_EVENTS[:OPEN_EVENTS.index(stage) + 1]
        + ["dispose"]
    )

    assert rig.external.names() == expected_events

    assert_terminal(rig, stage)
    assert_no_retry(rig)


@pytest.mark.parametrize(
    "stage",
    CLOSE_STAGES,
)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_close_failure_after_external_effect(
    integrated,
    stage,
    exception_type,
):
    rig = integrated

    rig.session.open()

    assert rig.session.state is SessionState.ACQUIRED

    primary = exception_type(
        f"post-effect failure: {stage}"
    )

    observations = install_post_effect_failure(
        rig.external,
        stage,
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

    assert_effect(stage, observations)

    expected_cleanup = {
        "release_data": [
            "release_data",
            "dispose",
        ],
        "restore_cdc": CLOSE_EVENTS,
        "dispose": CLOSE_EVENTS,
    }[stage]

    assert rig.external.names() == (
        OPEN_EVENTS + expected_cleanup
    )

    assert_terminal(rig, stage)
    assert_no_retry(rig)
