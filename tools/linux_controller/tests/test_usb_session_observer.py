"""Independent self-tests for session authorization instrumentation.

No real USB operations. The production session and gate remain
unchanged. Negative cases exercise the test observer directly.
"""

from threading import Thread
from unittest.mock import DEFAULT, Mock

import pytest

from mac3_controller.transports.usb_execution import (
    USBExecutionGate,
)

from test_usb_session import (
    _AuthorizationAudit,
    _AuditedBackendMock,
    rig,
)


ACQUISITION = (
    "select",
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
)

CLEANUP = (
    "release_data",
    "restore_cdc",
    "dispose",
)

OPERATIONS = ACQUISITION + CLEANUP


def make_observer(session):
    audit = _AuthorizationAudit(session)
    backend = _AuditedBackendMock()

    object.__setattr__(
        backend,
        "_authorization_audit",
        audit,
    )

    return audit, backend


def arguments(name):
    if name == "select":
        return (object(),)

    return ()


def invoke(backend, name, owner, permit):
    return getattr(backend, name)(
        *arguments(name),
        owner=owner,
        permit=permit,
    )


def assert_detected(audit, backend, message):
    assert any(
        message in violation
        for violation in audit.violations
    ), audit.violations

    with pytest.raises(AssertionError) as caught:
        audit.verify(backend)

    assert message in str(caught.value)


@pytest.mark.parametrize("operation", OPERATIONS)
def test_valid_authorization(rig, operation):
    audit, backend = make_observer(rig.session)

    lifecycle = (
        "open" if operation in ACQUISITION else "close"
    )

    with audit.gate.operation(lifecycle) as permit:
        invoke(
            backend,
            operation,
            audit.owner,
            permit,
        )

    assert len(audit.records) == 1
    assert audit.records[0][2] is permit
    assert not audit.violations

    audit.verify(backend)


def test_open_and_close_have_distinct_permits(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as first:
        for name in ACQUISITION:
            invoke(backend, name, audit.owner, first)

    with audit.gate.operation("close") as second:
        for name in CLEANUP:
            invoke(backend, name, audit.owner, second)

    assert first is not second
    assert audit.permits["open"] is first
    assert audit.permits["close"] is second

    audit.verify(backend)


def test_rollback_uses_open_permit(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as permit:
        for name in OPERATIONS:
            invoke(backend, name, audit.owner, permit)

    assert len(audit.records) == len(OPERATIONS)

    assert all(
        record[1] == "open" and record[2] is permit
        for record in audit.records
    )

    audit.verify(backend)


@pytest.mark.parametrize(
    "defect,message",
    [
        ("wrong_owner", "incorrect owner identity"),
        ("missing_permit", "incorrect keyword arguments"),
        ("null_permit", "missing or null permit"),
        ("invalid_permit", "not the active public permit"),
        ("extra_keyword", "incorrect keyword arguments"),
        ("unexpected_positional", "unexpected positional"),
    ],
)
def test_invalid_arguments_detected(rig, defect, message):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as permit:
        kwargs = {
            "owner": audit.owner,
            "permit": permit,
        }

        args = ()

        if defect == "wrong_owner":
            kwargs["owner"] = object()

        elif defect == "missing_permit":
            del kwargs["permit"]

        elif defect == "null_permit":
            kwargs["permit"] = None

        elif defect == "invalid_permit":
            kwargs["permit"] = object()

        elif defect == "extra_keyword":
            kwargs["unexpected"] = True

        elif defect == "unexpected_positional":
            args = (object(),)

        backend.open_handle(*args, **kwargs)

    assert_detected(audit, backend, message)


def test_select_requires_positional_instance(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as permit:
        backend.select(
            owner=audit.owner,
            permit=permit,
        )

    assert_detected(
        audit,
        backend,
        "incorrect positional argument count",
    )


def test_expired_permit_detected(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as expired:
        pass

    with audit.gate.operation("close"):
        invoke(
            backend,
            "dispose",
            audit.owner,
            expired,
        )

    assert_detected(
        audit,
        backend,
        "not the active public permit",
    )


def test_foreign_gate_permit_detected(rig):
    audit, backend = make_observer(rig.session)

    foreign_gate = USBExecutionGate()

    with audit.gate.operation("open"):
        with foreign_gate.operation("open") as foreign:
            invoke(
                backend,
                "open_handle",
                audit.owner,
                foreign,
            )

    assert_detected(
        audit,
        backend,
        "not the active public permit",
    )


def test_foreign_thread_detected(rig):
    audit, backend = make_observer(rig.session)

    results = []

    with audit.gate.operation("open") as permit:

        def worker():
            try:
                invoke(
                    backend,
                    "open_handle",
                    audit.owner,
                    permit,
                )
                results.append(None)

            except BaseException as exc:
                results.append(exc)

        thread = Thread(
            target=worker,
            daemon=True,
        )

        thread.start()
        thread.join(timeout=5)

        assert not thread.is_alive()
        assert results == [None]

    assert_detected(
        audit,
        backend,
        "incorrect execution thread",
    )


def test_acquisition_during_close_detected(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("close") as permit:
        invoke(
            backend,
            "claim_data",
            audit.owner,
            permit,
        )

    assert_detected(
        audit,
        backend,
        "acquisition outside open",
    )


def test_call_without_public_operation_detected(rig):
    audit, backend = make_observer(rig.session)

    invoke(
        backend,
        "dispose",
        audit.owner,
        object(),
    )

    assert_detected(
        audit,
        backend,
        "no valid public lifecycle operation",
    )


def test_backend_context_detected(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as permit:
        with audit.gate.backend_operation(
            permit,
            "test",
        ):
            invoke(
                backend,
                "open_handle",
                audit.owner,
                permit,
            )

    assert_detected(
        audit,
        backend,
        "unexpected backend context",
    )


def test_changed_public_permit_detected(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as first:
        invoke(
            backend,
            "open_handle",
            audit.owner,
            first,
        )

    with audit.gate.operation("open") as second:
        assert first is not second

        invoke(
            backend,
            "verify_descriptors",
            audit.owner,
            second,
        )

    assert_detected(
        audit,
        backend,
        "public permit changed within lifecycle",
    )


def test_unobserved_call_detected(rig):
    audit = _AuthorizationAudit(rig.session)
    backend = Mock()

    with audit.gate.operation("open") as permit:
        invoke(
            backend,
            "open_handle",
            audit.owner,
            permit,
        )

    with pytest.raises(
        AssertionError,
        match="did not observe every lifecycle call",
    ):
        audit.verify(backend)


def test_unexpected_operation_detected(rig):
    audit, backend = make_observer(rig.session)

    backend.unexpected_operation()

    with pytest.raises(
        AssertionError,
        match="unexpected backend operation",
    ):
        audit.verify(backend)


def test_active_permit_at_verification_detected(rig):
    audit, backend = make_observer(rig.session)

    with audit.gate.operation("open") as permit:
        invoke(
            backend,
            "open_handle",
            audit.owner,
            permit,
        )

        with pytest.raises(
            AssertionError,
            match="public permit still active",
        ):
            audit.verify(backend)


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_original_exception_identity_preserved(
    rig,
    exception_type,
):
    audit, backend = make_observer(rig.session)

    primary = exception_type("primary")
    backend.claim_data.side_effect = primary

    with audit.gate.operation("open") as permit:
        with pytest.raises(exception_type) as caught:
            invoke(
                backend,
                "claim_data",
                audit.owner,
                permit,
            )

        assert caught.value is primary

    assert len(audit.records) == 1

    audit.verify(backend)


def test_observer_failure_does_not_replace_primary(
    rig,
    monkeypatch,
):
    audit, backend = make_observer(rig.session)

    primary = RuntimeError("primary")

    def fail_observer(*args, **kwargs):
        raise KeyboardInterrupt("observer failure")

    monkeypatch.setattr(
        audit,
        "observe",
        fail_observer,
    )

    backend.claim_data.side_effect = primary

    with audit.gate.operation("open") as permit:
        with pytest.raises(RuntimeError) as caught:
            invoke(
                backend,
                "claim_data",
                audit.owner,
                permit,
            )

        assert caught.value is primary

    assert_detected(
        audit,
        backend,
        "observer failure: KeyboardInterrupt",
    )


def test_callable_default_preserved(rig):
    audit, backend = make_observer(rig.session)

    result = object()
    backend.open_handle.return_value = result

    def callback(*args, **kwargs):
        return DEFAULT

    backend.open_handle.side_effect = callback

    with audit.gate.operation("open") as permit:
        assert invoke(
            backend,
            "open_handle",
            audit.owner,
            permit,
        ) is result

    audit.verify(backend)


def test_iterable_side_effect_preserved(rig):
    audit, backend = make_observer(rig.session)

    first = object()
    second = object()

    backend.open_handle.side_effect = [
        first,
        second,
    ]

    with audit.gate.operation("open") as permit:
        assert invoke(
            backend,
            "open_handle",
            audit.owner,
            permit,
        ) is first

        assert invoke(
            backend,
            "open_handle",
            audit.owner,
            permit,
        ) is second

    audit.verify(backend)


def test_unused_observer(rig):
    audit, backend = make_observer(rig.session)

    assert not audit.records
    assert not audit.violations

    audit.verify(backend)
