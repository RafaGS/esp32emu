from mac3_controller.transports.usb_ownership import USBOwnership

from types import SimpleNamespace
from threading import current_thread
from unittest.mock import Mock

import pytest

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSession,
    USBSessionError,
)

from mac3_controller.transports.usb_discovery import (
    discover_usb,
)

from mac3_controller.transports.usb_revalidation import (
    USBDriverState,
    USBRevalidationError,
)

from mac3_controller.transports.usb_ownership import (
    USBResource,
    ResourceState,
)

from test_usb_discovery import make_device

from mac3_controller.transports.usb_execution import (
    ExecutionState,
)


INITIAL = USBDriverState.INITIAL
DETACHED = USBDriverState.DETACHED
CLAIMED = USBDriverState.CLAIMED
RESTORED = USBDriverState.RESTORED



# R.4-C.3-C.4.2-C.2:
# Observational authorization instrumentation.
#
# The real session owns the execution gate and creates
# every public permit. The observer never enters a gate
# context and never changes the gate state.

_ACQUISITION_OPERATIONS = frozenset({
    "select",
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
})

_CLEANUP_OPERATIONS = frozenset({
    "release_data",
    "restore_cdc",
    "dispose",
})

_LIFECYCLE_OPERATIONS = (
    _ACQUISITION_OPERATIONS | _CLEANUP_OPERATIONS
)


class _AuthorizationAudit:

    def __init__(self, session):
        self.session = session
        self.gate = session._execution_gate
        self.owner = session._owner
        self.records = []
        self.violations = []
        self.permits = {}

    def require(self, condition, message):
        if not condition:
            self.violations.append(message)

    def observe(self, name, args, kwargs):
        gate = self.gate

        # Controlled white-box inspection.
        # Read all relevant fields under the existing lock.
        # Never hold the lock while executing a mock callback.
        with gate._lock:
            active_permit = gate._permit
            owner_thread = gate._owner_thread
            public_operation = gate._operation
            backend_token = gate._backend_token
            backend_operation = gate._backend_operation

        supplied_owner = kwargs.get("owner")
        supplied_permit = kwargs.get("permit")
        thread = current_thread()

        self.records.append((
            name,
            public_operation,
            supplied_permit,
            thread,
        ))

        self.require(
            set(kwargs) == {"owner", "permit"},
            f"{name}: incorrect keyword arguments",
        )

        self.require(
            supplied_owner is self.owner,
            f"{name}: incorrect owner identity",
        )

        self.require(
            supplied_permit is not None,
            f"{name}: missing or null permit",
        )

        self.require(
            active_permit is not None
            and supplied_permit is active_permit,
            f"{name}: permit is not the active public permit",
        )

        self.require(
            owner_thread is thread,
            f"{name}: incorrect execution thread",
        )

        self.require(
            public_operation in {"open", "close"},
            f"{name}: no valid public lifecycle operation",
        )

        # The mocked backend does not enter a backend
        # context. These fields must therefore remain clear.
        self.require(
            backend_token is None
            and backend_operation is None,
            f"{name}: unexpected backend context",
        )

        if name == "select":
            self.require(
                len(args) == 1,
                "select: incorrect positional argument count",
            )
        else:
            self.require(
                not args,
                f"{name}: unexpected positional arguments",
            )

        if name in _ACQUISITION_OPERATIONS:
            self.require(
                public_operation == "open",
                f"{name}: acquisition outside open",
            )

        if public_operation in {"open", "close"}:
            if public_operation not in self.permits:
                self.permits[public_operation] = supplied_permit
            else:
                self.require(
                    supplied_permit
                    is self.permits[public_operation],
                    f"{name}: public permit changed within lifecycle",
                )

        if {"open", "close"} <= self.permits.keys():
            self.require(
                self.permits["open"]
                is not self.permits["close"],
                "open and close reused the same permit",
            )

    def verify(self, backend):
        # Independent finalization: failures cannot be
        # hidden by USBSession exception handling.
        observed_names = [
            record[0] for record in self.records
        ]

        actual_names = [
            item[0]
            for item in backend.mock_calls
            if item[0] in _LIFECYCLE_OPERATIONS
        ]

        self.require(
            observed_names == actual_names,
            "instrumentation did not observe every lifecycle call",
        )

        self.require(
            all(
                item[0] in _LIFECYCLE_OPERATIONS
                for item in backend.mock_calls
            ),
            "unexpected backend operation",
        )

        for item, record in zip(
            (
                item for item in backend.mock_calls
                if item[0] in _LIFECYCLE_OPERATIONS
            ),
            self.records,
        ):
            self.require(
                item.kwargs.get("permit") is record[2],
                "recorded permit differs from mock call",
            )

        with self.gate._lock:
            self.require(
                self.gate._permit is None,
                "public permit still active after lifecycle",
            )

            self.require(
                self.gate._operation is None,
                "public operation still active",
            )

            self.require(
                self.gate._backend_token is None
                and self.gate._backend_operation is None,
                "backend context still active",
            )

        assert not self.violations, "\\n".join(
            self.violations
        )


class _AuditedBackendMock(Mock):

    def _execute_mock_call(self, /, *args, **kwargs):
        parent = self._mock_parent
        name = self._mock_name

        if (
            parent is not None
            and name in _LIFECYCLE_OPERATIONS
        ):
            audit = parent.__dict__.get(
                "_authorization_audit"
            )

            if audit is not None:
                try:
                    audit.observe(name, args, kwargs)
                except BaseException as exc:
                    audit.violations.append(
                        "observer failure: "
                        + type(exc).__name__
                    )

        # Preserve the original Mock implementation,
        # including DEFAULT, side_effect, wraps,
        # return_value and injected BaseException.
        return super()._execute_mock_call(
            *args, **kwargs
        )


@pytest.fixture
def rig(tmp_path):
    make_device(tmp_path)

    original, = discover_usb(
        sysfs_root=tmp_path
    )

    backend = _AuditedBackendMock()
    backend.open_handle.return_value = True

    discover = Mock(return_value=(original,))
    revalidate = Mock(return_value=original)

    session = USBSession(
        original.instance.identity,
        sysfs_root=tmp_path,
        backend_factory=lambda config: backend,
        discover=discover,
        revalidate=revalidate,
    )
    backend.reserve.assert_called_once()
    assert backend.reserve.call_args.kwargs['config'] is session.config
    reservation = backend.reserve.call_args

    assert len(reservation.args) == 1
    assert reservation.args[0] is session._owner

    assert set(reservation.kwargs) == {
        "config",
        "execution_gate",
    }

    assert (
        reservation.kwargs["execution_gate"]
        is session._execution_gate
    )

    assert (
        session._execution_gate.snapshot().state
        is ExecutionState.UNBOUND
    )

    audit = _AuthorizationAudit(session)

    object.__setattr__(
        backend,
        "_authorization_audit",
        audit,
    )

    backend.reset_mock()

    yield SimpleNamespace(
        session=session,
        original=original,
        backend=backend,
        discover=discover,
        revalidate=revalidate,
        audit=audit,
    )

    audit.verify(backend)


def calls(rig):
    return [
        item.args[2]
        for item in rig.revalidate.call_args_list
    ]


def test_initial_session(rig):
    assert rig.session.state is SessionState.NEW
    assert rig.session.ledger is None
    assert not rig.session.cleanup_complete

    rig.discover.assert_not_called()
    assert not rig.backend.mock_calls


def test_complete_acquisition(rig):
    rig.session.open()

    assert rig.session.state is SessionState.ACQUIRED
    assert rig.session.ledger.ready_candidate

    assert calls(rig) == [
        INITIAL,
        INITIAL,
        DETACHED,
        CLAIMED,
    ]

    assert [
        call[0]
        for call in rig.backend.mock_calls
    ] == [
        "select",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
    ]


def test_complete_close(rig):
    rig.session.open()
    rig.session.close()

    assert rig.session.state is SessionState.CLOSED
    assert rig.session.cleanup_complete

    assert calls(rig)[-3:] == [
        CLAIMED,
        DETACHED,
        RESTORED,
    ]

    assert [
        call[0]
        for call in rig.backend.mock_calls
    ][-3:] == [
        "release_data",
        "restore_cdc",
        "dispose",
    ]


def test_all_resources_released(rig):
    rig.session.open()
    rig.session.close()

    for resource in USBResource:
        assert (
            rig.session.ledger.state(resource)
            is ResourceState.NOT_ACQUIRED
        )


def test_close_twice(rig):
    rig.session.open()
    rig.session.close()

    previous = list(rig.backend.mock_calls)

    rig.session.close()

    assert rig.backend.mock_calls == previous


def test_reopen_rejected(rig):
    rig.session.open()
    rig.session.close()

    with pytest.raises(USBSessionError):
        rig.session.open()


def test_second_open_rejected(rig):
    rig.session.open()

    with pytest.raises(USBSessionError):
        rig.session.open()

    rig.backend.open_handle.assert_called_once()


def test_close_unused_session(rig):
    rig.session.close()

    assert rig.session.state is SessionState.CLOSED
    rig.backend.dispose.assert_called_once()
    rig.discover.assert_not_called()


def test_discovery_failure(rig):
    rig.discover.side_effect = RuntimeError(
        "discovery failure"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    assert rig.session.state is SessionState.FAULTED
    rig.backend.open_handle.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_selection_failure(rig):
    rig.backend.select.side_effect = RuntimeError(
        "selection failure"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    rig.backend.open_handle.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_partial_open_failure(rig):
    rig.backend.open_handle.side_effect = RuntimeError(
        "partial handle open"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    assert rig.session.state is SessionState.FAULTED
    rig.backend.dispose.assert_called_once()
    rig.backend.detach_cdc.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()


def test_driver_inactive(rig):
    rig.backend.open_handle.return_value = False

    with pytest.raises(USBSessionError):
        rig.session.open()

    rig.backend.verify_descriptors.assert_not_called()
    rig.backend.detach_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_descriptor_failure(rig):
    rig.backend.verify_descriptors.side_effect = (
        RuntimeError("descriptor mismatch")
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    rig.backend.detach_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_uncertain_detach(rig):
    rig.backend.detach_cdc.side_effect = RuntimeError(
        "detach uncertain"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    rig.backend.claim_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_uncertain_claim(rig):
    rig.backend.claim_data.side_effect = RuntimeError(
        "claim uncertain"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


@pytest.mark.parametrize("index", [0, 1, 2, 3])
def test_open_revalidation_failure(rig, index):
    count = 0

    def check(*args, **kwargs):
        nonlocal count

        current = count
        count += 1

        if current == index:
            raise USBRevalidationError(
                "injected observation failure"
            )

        return rig.original

    rig.revalidate.side_effect = check

    with pytest.raises(USBRevalidationError):
        rig.session.open()

    assert rig.session.state is SessionState.FAULTED

    rig.backend.dispose.assert_called_once()

    if index <= 1:
        rig.backend.detach_cdc.assert_not_called()

    if index == 2:
        rig.backend.claim_data.assert_not_called()
        rig.backend.restore_cdc.assert_called_once()

    if index == 3:
        rig.backend.release_data.assert_called_once()
        rig.backend.restore_cdc.assert_called_once()


def test_replacement_during_close(rig):
    rig.session.open()

    rig.revalidate.side_effect = USBRevalidationError(
        "device replaced"
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_release_failure(rig):
    rig.session.open()

    rig.backend.release_data.side_effect = RuntimeError(
        "release uncertain"
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_restore_failure(rig):
    rig.session.open()

    rig.backend.restore_cdc.side_effect = RuntimeError(
        "restore uncertain"
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.release_data.assert_called_once()
    rig.backend.dispose.assert_called_once()


def test_dispose_failure(rig):
    rig.session.open()

    rig.backend.dispose.side_effect = RuntimeError(
        "dispose failed"
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.dispose.assert_called_once()


def test_restore_not_verified(rig):
    rig.session.open()

    def check(original, config, state, **kwargs):
        if state is RESTORED:
            raise USBRevalidationError(
                "CDC not restored"
            )

        return original

    rig.revalidate.side_effect = check

    with pytest.raises(USBSessionError):
        rig.session.close()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_interfaces_not_free_after_release(rig):
    rig.session.open()

    def check(original, config, state, **kwargs):
        if state is DETACHED:
            raise USBRevalidationError(
                "foreign interface owner"
            )

        return original

    rig.revalidate.side_effect = check

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.release_data.assert_called_once()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()


def test_original_open_error_preserved(rig):
    rig.backend.claim_data.side_effect = ValueError(
        "original acquisition error"
    )

    rig.backend.dispose.side_effect = RuntimeError(
        "secondary cleanup error"
    )

    with pytest.raises(
        ValueError,
        match="original acquisition error",
    ):
        rig.session.open()

    assert rig.session.errors
    assert not rig.session.cleanup_complete


def test_no_ordinary_bulk_traffic(rig):
    rig.session.open()
    rig.session.close()

    rig.backend.read.assert_not_called()
    rig.backend.write.assert_not_called()


# D.2-B.2-B: exception-safe cleanup regression tests.


def test_mark_fault_failure_does_not_skip_dispose(
    rig, monkeypatch
):
    from mac3_controller.transports.usb_ownership import (
        USBOwnership,
    )

    primary = ValueError("primary open failure")

    rig.backend.verify_descriptors.side_effect = primary

    monkeypatch.setattr(
        USBOwnership,
        "mark_fault",
        Mock(side_effect=RuntimeError("ledger fault")),
    )

    with pytest.raises(ValueError) as caught:
        rig.session.open()

    assert caught.value is primary

    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_begin_cleanup_failure_does_not_skip_dispose(
    rig, monkeypatch
):
    rig.session.open()

    monkeypatch.setattr(
        USBOwnership,
        "begin_cleanup",
        Mock(side_effect=RuntimeError("cleanup ledger")),
    )

    with pytest.raises(RuntimeError, match="cleanup ledger"):
        rig.session.close()

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_acquire_failed_preserves_primary(
    rig, monkeypatch
):
    from mac3_controller.transports.usb_ownership import (
        USBOwnership,
    )

    primary = ValueError("claim primary")

    rig.backend.claim_data.side_effect = primary

    monkeypatch.setattr(
        USBOwnership,
        "acquire_failed",
        Mock(side_effect=RuntimeError("accounting failure")),
    )

    with pytest.raises(ValueError) as caught:
        rig.session.open()

    assert caught.value is primary

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_begin_release_failure_still_disposes(
    rig, monkeypatch
):
    rig.session.open()

    monkeypatch.setattr(
        USBOwnership,
        "begin_release",
        Mock(side_effect=RuntimeError("release ledger")),
    )

    with pytest.raises(RuntimeError, match="release ledger"):
        rig.session.close()

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_handle_release_accounting_failure(
    rig, monkeypatch
):
    rig.session.open()

    ledger_type = USBOwnership
    original = ledger_type.begin_release

    def fail_handle(self, resource, **kwargs):
        if resource is USBResource.HANDLE:
            raise RuntimeError("handle accounting")

        return original(self, resource, **kwargs)

    monkeypatch.setattr(
        ledger_type,
        "begin_release",
        fail_handle,
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.release_data.assert_called_once()
    rig.backend.restore_cdc.assert_called_once()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_release_failed_accounting_failure(
    rig, monkeypatch
):
    rig.session.open()

    rig.backend.release_data.side_effect = RuntimeError(
        "release primary"
    )

    monkeypatch.setattr(
        USBOwnership,
        "release_failed",
        Mock(side_effect=RuntimeError("release accounting")),
    )

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert any(
        "release primary" in error
        for error in rig.session.errors
    )

    assert any(
        "release accounting" in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete


def test_keyboard_interrupt_during_claim(rig):
    primary = KeyboardInterrupt("claim interrupted")

    rig.backend.claim_data.side_effect = primary

    with pytest.raises(KeyboardInterrupt) as caught:
        rig.session.open()

    assert caught.value is primary

    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED


def test_keyboard_interrupt_during_release(rig):
    rig.session.open()

    primary = KeyboardInterrupt("release interrupted")

    rig.backend.release_data.side_effect = primary

    with pytest.raises(KeyboardInterrupt) as caught:
        rig.session.close()

    assert caught.value is primary

    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_keyboard_interrupt_during_dispose_no_retry(rig):
    rig.session.open()

    rig.backend.dispose.side_effect = KeyboardInterrupt(
        "dispose interrupted"
    )

    with pytest.raises(KeyboardInterrupt):
        rig.session.close()

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_primary_survives_secondary_interrupt(rig):
    primary = ValueError("original error")

    rig.backend.verify_descriptors.side_effect = primary

    rig.backend.dispose.side_effect = KeyboardInterrupt(
        "secondary interrupt"
    )

    with pytest.raises(ValueError) as caught:
        rig.session.open()

    assert caught.value is primary

    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_success_accounting_failure_no_explicit_cleanup(
    rig, monkeypatch
):
    from mac3_controller.transports.usb_ownership import (
        USBOwnership,
    )

    original = USBOwnership.acquire_succeeded

    def fail_claim(self, resource):
        if resource is USBResource.DATA_INTERFACE:
            raise RuntimeError("claim accounting")

        return original(self, resource)

    monkeypatch.setattr(
        USBOwnership,
        "acquire_succeeded",
        fail_claim,
    )

    with pytest.raises(RuntimeError, match="claim accounting"):
        rig.session.open()

    rig.backend.claim_data.assert_called_once()
    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_finish_cleanup_failure_is_terminal(
    rig, monkeypatch
):
    rig.session.open()

    monkeypatch.setattr(
        USBOwnership,
        "finish_cleanup",
        Mock(side_effect=RuntimeError("finish accounting")),
    )

    with pytest.raises(RuntimeError, match="finish accounting"):
        rig.session.close()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete

    with pytest.raises(USBSessionError):
        rig.session.close()

    rig.backend.dispose.assert_called_once()


# D.2-B.2-B-R.1: primary cleanup exception preservation.


@pytest.mark.parametrize(
    "operation",
    ["release_data", "restore_cdc", "dispose"],
)
def test_cleanup_operation_error_is_chained(
    rig, operation
):
    rig.session.open()

    primary = RuntimeError(
        f"primary {operation} failure"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    with pytest.raises(USBSessionError) as caught:
        rig.session.close()

    assert caught.value.__cause__ is primary

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete

    rig.backend.dispose.assert_called_once()


def test_release_error_precedes_finish_accounting_error(
    rig, monkeypatch
):
    rig.session.open()

    primary = RuntimeError("original release error")

    rig.backend.release_data.side_effect = primary

    monkeypatch.setattr(
        USBOwnership,
        "release_failed",
        Mock(
            side_effect=RuntimeError(
                "secondary accounting error"
            )
        ),
    )

    with pytest.raises(USBSessionError) as caught:
        rig.session.close()

    assert caught.value.__cause__ is primary

    assert any(
        "secondary accounting error" in error
        for error in rig.session.errors
    )

    assert any(
        "ledger_finish_cleanup" in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete


def test_first_release_error_precedes_dispose_error(rig):
    rig.session.open()

    primary = RuntimeError("first release error")
    secondary = RuntimeError("secondary dispose error")

    rig.backend.release_data.side_effect = primary
    rig.backend.dispose.side_effect = secondary

    with pytest.raises(USBSessionError) as caught:
        rig.session.close()

    assert caught.value.__cause__ is primary

    assert any(
        "secondary dispose error" in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()
    rig.backend.dispose.assert_called_once()

    assert not rig.session.cleanup_complete


def test_unused_session_dispose_error_is_chained(rig):
    primary = RuntimeError("unused session dispose")

    rig.backend.dispose.side_effect = primary

    with pytest.raises(USBSessionError) as caught:
        rig.session.close()

    assert caught.value.__cause__ is primary

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete

    rig.backend.dispose.assert_called_once()


def test_open_error_precedes_cleanup_operation_error(rig):
    primary = ValueError("primary descriptor failure")

    rig.backend.verify_descriptors.side_effect = primary

    rig.backend.dispose.side_effect = RuntimeError(
        "secondary disposal failure"
    )

    with pytest.raises(ValueError) as caught:
        rig.session.open()

    assert caught.value is primary

    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED
    assert not rig.session.cleanup_complete
