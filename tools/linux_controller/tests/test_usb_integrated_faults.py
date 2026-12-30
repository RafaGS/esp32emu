"""Integrated fault injection at the simulated USB boundary.

Production session, backend, execution gate, ledger,
discovery and revalidation remain real.

Fault hooks run before the simulated external effect.
Production code must nevertheless treat failed operations
conservatively.
"""

from threading import current_thread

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
    active_permit,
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


BACKEND_NAMES = {
    "find": "select",
    "open_handle": "open_handle",
    "verify_descriptors": "verify_descriptors",
    "detach_cdc": "detach_cdc",
    "claim_data": "claim_data",
    "release_data": "release_data",
    "restore_cdc": "restore_cdc",
    "dispose": "dispose",
}


EXPECTED_EVENTS = {
    "find": [
        "find",
    ],
    "open_handle": [
        "find",
        "open_handle",
        "dispose",
    ],
    "verify_descriptors": [
        "find",
        "open_handle",
        "verify_descriptors",
        "dispose",
    ],
    "detach_cdc": [
        "find",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "dispose",
    ],
    "claim_data": [
        *OPEN_EVENTS,
        "dispose",
    ],
    "release_data": [
        *OPEN_EVENTS,
        "release_data",
        "dispose",
    ],
    "restore_cdc": [
        *OPEN_EVENTS,
        "release_data",
        "restore_cdc",
        "dispose",
    ],
    "dispose": [
        *OPEN_EVENTS,
        *CLOSE_EVENTS,
    ],
}


EXPECTED_DRIVERS = {
    "find": ("cdc_acm", "cdc_acm"),
    "open_handle": ("cdc_acm", "cdc_acm"),
    "verify_descriptors": ("cdc_acm", "cdc_acm"),
    "detach_cdc": ("cdc_acm", "cdc_acm"),
    "claim_data": (None, None),
    "release_data": (None, "usbfs"),
    "restore_cdc": (None, None),
    "dispose": ("cdc_acm", "cdc_acm"),
}


def install_fault(rig, stage, error):
    observations = []

    def observe(name):
        gate = rig.gate.snapshot()

        assert gate.state is ExecutionState.BUSY
        assert gate.backend_operation == BACKEND_NAMES[name]

        with rig.gate._lock:
            assert (
                rig.gate._owner_thread
                is current_thread()
            )

        observations.append(
            (
                name,
                gate.operation,
                active_permit(rig),
            )
        )

        if name == stage:
            raise error

    for name in OPEN_EVENTS + CLOSE_EVENTS:
        rig.external.hooks[name] = (
            lambda name=name: observe(name)
        )

    return observations


def assert_gate_idle(rig):
    gate = rig.gate.snapshot()

    assert gate.state is ExecutionState.IDLE
    assert gate.operation is None
    assert gate.backend_operation is None

    with rig.gate._lock:
        assert rig.gate._permit is None
        assert rig.gate._backend_token is None
        assert (
            rig.gate._owner_thread
            is current_thread()
        )


def assert_observations(
    rig,
    observations,
    stage,
):
    assert rig.external.names() == EXPECTED_EVENTS[stage]

    assert [
        name for name, _, _ in observations
    ] == EXPECTED_EVENTS[stage]

    assert rig.external.names().count(stage) == 1

    assert all(
        thread is current_thread()
        for _, thread in rig.external.events
    )

    open_permits = [
        permit
        for _, operation, permit in observations
        if operation == "open"
    ]

    close_permits = [
        permit
        for _, operation, permit in observations
        if operation == "close"
    ]

    assert open_permits

    assert all(
        permit is open_permits[0]
        for permit in open_permits
    )

    if stage in OPEN_EVENTS:
        # Rollback belongs to the original open context.
        assert not close_permits

        assert all(
            operation == "open"
            for _, operation, _ in observations
        )

    else:
        assert close_permits

        assert all(
            permit is close_permits[0]
            for permit in close_permits
        )

        assert open_permits[0] is not close_permits[0]


def assert_terminal_backend(rig, stage):
    assert rig.session.state is SessionState.FAULTED

    assert rig.session._cleanup_attempted
    assert rig.session._dispose_attempted

    if stage == "dispose":
        assert rig.backend.state is BackendState.DISPOSE_FAILED

        assert rig.backend.has_local_reference
        assert not rig.external.disposed

        assert rig.external.handle_open

    else:
        assert rig.backend.state is BackendState.DISPOSED

        assert not rig.backend.has_local_reference
        assert not rig.external.handle_open

        if stage != "find":
            assert rig.external.disposed

    if stage == "find":
        # No device reference was selected.
        rig.external.util.dispose_resources.assert_not_called()

    else:
        rig.external.util.dispose_resources.assert_called_once_with(
            rig.external.device
        )

    rig.external.assert_drivers(
        *EXPECTED_DRIVERS[stage]
    )

    assert_gate_idle(rig)


def assert_conservative_ledger(rig, stage):
    ledger = rig.session.ledger

    assert ledger is not None
    assert ledger.finished

    if stage == "open_handle":
        # Acquisition failed with an uncertain handle.
        # Successful local disposal must resolve that
        # uncertainty without claiming that open succeeded.
        transitions = [
            (event.previous, event.current)
            for event in ledger.events
            if event.resource is H
        ]

        print(
            "HANDLE_TRANSITIONS",
            [(a.name, b.name) for a, b in transitions],
        )

        assert transitions == [
            (
                ResourceState.NOT_ACQUIRED,
                ResourceState.ACQUIRING,
            ),
            (
                ResourceState.ACQUIRING,
                ResourceState.UNCERTAIN,
            ),
            (
                ResourceState.UNCERTAIN,
                ResourceState.RELEASING,
            ),
            (
                ResourceState.RELEASING,
                ResourceState.NOT_ACQUIRED,
            ),
        ]

        assert ledger.state(H) is ResourceState.NOT_ACQUIRED
        assert ledger.state(D) is ResourceState.NOT_ACQUIRED
        assert ledger.state(I) is ResourceState.NOT_ACQUIRED

        assert rig.session._dispose_succeeded
        assert rig.external.disposed
        assert not rig.external.handle_open
        assert not rig.backend.has_local_reference

        assert rig.session.cleanup_complete == ledger.cleanup_complete

    elif stage == "detach_cdc":
        assert ledger.state(D) is ResourceState.UNCERTAIN

    elif stage == "claim_data":
        assert ledger.state(I) is ResourceState.UNCERTAIN

    elif stage == "release_data":
        assert ledger.state(I) is ResourceState.UNCERTAIN

    elif stage == "restore_cdc":
        assert ledger.state(D) is ResourceState.UNCERTAIN

    elif stage == "dispose":
        assert ledger.state(H) is ResourceState.UNCERTAIN

    if stage in (
        "detach_cdc",
        "claim_data",
        "release_data",
        "restore_cdc",
        "dispose",
    ):
        assert not rig.session.cleanup_complete
        assert not ledger.cleanup_complete

    if rig.session.cleanup_complete:
        assert ledger.cleanup_complete

        assert all(
            ledger.state(resource)
            is ResourceState.NOT_ACQUIRED
            for resource in USBResource
        )

        rig.external.assert_drivers(
            "cdc_acm", "cdc_acm"
        )

    print(
        "FAULT_RESULT",
        f"stage={stage}",
        f"session={rig.session.state.name}",
        f"backend={rig.backend.state.name}",
        f"cleanup_complete={rig.session.cleanup_complete}",
        "resources=" + ",".join(
            f"{resource.name}:{ledger.state(resource).name}"
            for resource in USBResource
        ),
        f"drivers={rig.external.drivers()}",
        f"events={rig.external.names()}",
    )


def assert_no_unsafe_retry(rig):
    before = snapshot(rig)

    with pytest.raises(USBSessionError):
        rig.session.open()

    assert snapshot(rig) == before

    for _ in range(2):
        before = snapshot(rig)

        if rig.session.cleanup_complete:
            rig.session.close()

        else:
            with pytest.raises(USBSessionError):
                rig.session.close()

        assert snapshot(rig) == before

    assert_gate_idle(rig)


@pytest.mark.parametrize("stage", OPEN_EVENTS)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_integrated_open_fault(
    integrated,
    stage,
    exception_type,
):
    rig = integrated

    error = exception_type(
        f"injected open failure: {stage}"
    )

    observations = install_fault(
        rig,
        stage,
        error,
    )

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    # Opening must preserve the primary exception,
    # including BaseException subclasses.
    assert caught.value is error

    assert_observations(
        rig,
        observations,
        stage,
    )

    assert_terminal_backend(rig, stage)

    assert_conservative_ledger(rig, stage)

    assert_no_unsafe_retry(rig)


@pytest.mark.parametrize("stage", CLOSE_EVENTS)
@pytest.mark.parametrize(
    "exception_type",
    EXCEPTIONS,
    ids=lambda cls: cls.__name__,
)
def test_integrated_close_fault(
    integrated,
    stage,
    exception_type,
):
    rig = integrated

    error = exception_type(
        f"injected close failure: {stage}"
    )

    observations = install_fault(
        rig,
        stage,
        error,
    )

    rig.session.open()

    assert_acquired(rig)

    if exception_type is RuntimeError:
        # Ordinary cleanup errors are exposed through
        # USBSessionError, retaining the original cause.
        with pytest.raises(USBSessionError) as caught:
            rig.session.close()

        assert caught.value.__cause__ is error

    else:
        # Process interruption must retain identity.
        with pytest.raises(exception_type) as caught:
            rig.session.close()

        assert caught.value is error

    assert_observations(
        rig,
        observations,
        stage,
    )

    assert_terminal_backend(rig, stage)

    assert_conservative_ledger(rig, stage)

    assert not rig.session.cleanup_complete

    assert_no_unsafe_retry(rig)
