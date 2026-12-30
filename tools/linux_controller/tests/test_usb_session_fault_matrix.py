"""USBSession fault injection matrix.

No physical USB device is accessed.
Reuse the existing mocked backend fixture.
"""

from unittest.mock import Mock

import pytest

from test_usb_session import rig

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSessionError,
)

from mac3_controller.transports.usb_ownership import (
    USBOwnership,
    USBResource,
)


EXCEPTIONS = (RuntimeError, KeyboardInterrupt)

H = USBResource.HANDLE
D = USBResource.CDC_DETACH
I = USBResource.DATA_INTERFACE


def assert_terminal(rig):
    assert rig.session.state is SessionState.FAULTED

    calls_before = list(rig.backend.mock_calls)
    cleanup_complete = rig.session.cleanup_complete

    with pytest.raises(USBSessionError):
        rig.session.open()

    if cleanup_complete:
        rig.session.close()
    else:
        with pytest.raises(USBSessionError):
            rig.session.close()

    assert rig.session.state is SessionState.FAULTED
    assert rig.session.cleanup_complete is cleanup_complete
    assert rig.backend.mock_calls == calls_before

    rig.backend.dispose.assert_called_once()


def assert_no_explicit_cleanup(rig):
    rig.backend.release_data.assert_not_called()
    rig.backend.restore_cdc.assert_not_called()


def inject_transition(
    monkeypatch,
    method,
    error,
    timing,
    resource=None,
):
    """Inject before or after a real ledger transition."""

    original = getattr(USBOwnership, method)

    def injected(self, *args, **kwargs):
        selected = (
            resource is None
            or (args and args[0] is resource)
        )

        if not selected:
            return original(self, *args, **kwargs)

        if timing == "before":
            raise error

        result = original(self, *args, **kwargs)

        if timing == "after":
            raise error

        return result

    monkeypatch.setattr(
        USBOwnership,
        method,
        injected,
    )


# ==================================================
# C.1: Backend acquisition failures
# ==================================================

@pytest.mark.parametrize(
    "operation",
    [
        "select",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
    ],
)
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_acquisition_failure(
    rig,
    operation,
    exception_type,
):
    primary = exception_type(
        f"acquisition:{operation}"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert_no_explicit_cleanup(rig)
    assert_terminal(rig)

    expected_complete = operation in (
        "select",
        "verify_descriptors",
    )

    assert rig.session.cleanup_complete is expected_complete


# ==================================================
# C.2: Ledger acquisition transition failures
# ==================================================

@pytest.mark.parametrize(
    "method",
    ["begin_acquire", "acquire_succeeded"],
)
@pytest.mark.parametrize("resource", [H, D, I])
@pytest.mark.parametrize("timing", ["before", "after"])
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_acquisition_transition_failure(
    rig,
    monkeypatch,
    method,
    resource,
    timing,
    exception_type,
):
    primary = exception_type(
        f"{method}:{resource.name}:{timing}"
    )

    inject_transition(
        monkeypatch,
        method,
        primary,
        timing,
        resource,
    )

    with pytest.raises(exception_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert not rig.session.cleanup_complete

    assert_no_explicit_cleanup(rig)
    assert_terminal(rig)


@pytest.mark.parametrize(
    "operation,resource",
    [
        ("open_handle", H),
        ("detach_cdc", D),
        ("claim_data", I),
    ],
)
@pytest.mark.parametrize("timing", ["before", "after"])
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_acquire_failed_transition_failure(
    rig,
    monkeypatch,
    operation,
    resource,
    timing,
    exception_type,
):
    primary = RuntimeError(
        f"primary:{operation}"
    )

    secondary = exception_type(
        f"secondary:acquire_failed:{timing}"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    inject_transition(
        monkeypatch,
        "acquire_failed",
        secondary,
        timing,
        resource,
    )

    with pytest.raises(RuntimeError) as caught:
        rig.session.open()

    assert caught.value is primary

    assert any(
        str(secondary) in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete

    assert_no_explicit_cleanup(rig)
    assert_terminal(rig)


# ==================================================
# C.3: Backend cleanup failures
# ==================================================

@pytest.mark.parametrize(
    "operation",
    ["release_data", "restore_cdc", "dispose"],
)
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_cleanup_backend_failure(
    rig,
    operation,
    exception_type,
):
    rig.session.open()

    primary = exception_type(
        f"cleanup:{operation}"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    if exception_type is KeyboardInterrupt:
        with pytest.raises(KeyboardInterrupt) as caught:
            rig.session.close()

        assert caught.value is primary

    else:
        with pytest.raises(USBSessionError) as caught:
            rig.session.close()

        assert caught.value.__cause__ is primary

    if operation == "release_data":
        rig.backend.restore_cdc.assert_not_called()

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


# ==================================================
# C.4: Ledger cleanup transition failures
# ==================================================

@pytest.mark.parametrize(
    "method",
    ["begin_cleanup", "finish_cleanup"],
)
@pytest.mark.parametrize("timing", ["before", "after"])
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_cleanup_transition_failure(
    rig,
    monkeypatch,
    method,
    timing,
    exception_type,
):
    rig.session.open()

    primary = exception_type(
        f"{method}:{timing}"
    )

    inject_transition(
        monkeypatch,
        method,
        primary,
        timing,
    )

    with pytest.raises(exception_type) as caught:
        rig.session.close()

    assert caught.value is primary

    if method == "begin_cleanup":
        assert_no_explicit_cleanup(rig)

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


@pytest.mark.parametrize(
    "method",
    ["begin_release", "release_succeeded"],
)
@pytest.mark.parametrize("resource", [I, D, H])
@pytest.mark.parametrize("timing", ["before", "after"])
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_release_transition_failure(
    rig,
    monkeypatch,
    method,
    resource,
    timing,
    exception_type,
):
    rig.session.open()

    primary = exception_type(
        f"{method}:{resource.name}:{timing}"
    )

    inject_transition(
        monkeypatch,
        method,
        primary,
        timing,
        resource,
    )

    if exception_type is KeyboardInterrupt:
        expected = KeyboardInterrupt

    elif resource is H:
        # The independent disposal fallback can
        # report a USBSessionError instead.
        expected = (RuntimeError, USBSessionError)

    else:
        expected = RuntimeError

    with pytest.raises(expected):
        rig.session.close()

    if resource is I:
        rig.backend.restore_cdc.assert_not_called()

        if method == "begin_release":
            rig.backend.release_data.assert_not_called()

    if resource is D and method == "begin_release":
        rig.backend.restore_cdc.assert_not_called()

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


# ==================================================
# C.5: Combined failures
# ==================================================

@pytest.mark.parametrize("timing", ["before", "after"])
@pytest.mark.parametrize("exception_type", EXCEPTIONS)
def test_mark_fault_transition_failure(
    rig,
    monkeypatch,
    timing,
    exception_type,
):
    primary = RuntimeError(
        "primary descriptor failure"
    )

    secondary = exception_type(
        f"mark_fault:{timing}"
    )

    rig.backend.verify_descriptors.side_effect = primary

    inject_transition(
        monkeypatch,
        "mark_fault",
        secondary,
        timing,
    )

    with pytest.raises(RuntimeError) as caught:
        rig.session.open()

    assert caught.value is primary

    assert any(
        str(secondary) in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete

    assert_no_explicit_cleanup(rig)
    assert_terminal(rig)


@pytest.mark.parametrize(
    "operation,resource",
    [
        ("release_data", I),
        ("restore_cdc", D),
        ("dispose", H),
    ],
)
@pytest.mark.parametrize("timing", ["before", "after"])
def test_release_failed_accounting_error(
    rig,
    monkeypatch,
    operation,
    resource,
    timing,
):
    rig.session.open()

    primary = RuntimeError(
        f"primary:{operation}"
    )

    secondary = RuntimeError(
        f"secondary:release_failed:{timing}"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    inject_transition(
        monkeypatch,
        "release_failed",
        secondary,
        timing,
        resource,
    )

    with pytest.raises(USBSessionError) as caught:
        rig.session.close()

    assert caught.value.__cause__ is primary

    assert any(
        str(secondary) in error
        for error in rig.session.errors
    )

    if resource is I:
        rig.backend.restore_cdc.assert_not_called()

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


@pytest.mark.parametrize(
    "operation,resource",
    [
        ("release_data", I),
        ("restore_cdc", D),
        ("dispose", H),
    ],
)
@pytest.mark.parametrize("timing", ["before", "after"])
def test_secondary_interrupt_is_not_suppressed(
    rig,
    monkeypatch,
    operation,
    resource,
    timing,
):
    """A later process interrupt must remain visible."""

    rig.session.open()

    primary = RuntimeError(
        f"primary:{operation}"
    )

    interrupt = KeyboardInterrupt(
        f"interrupt:release_failed:{timing}"
    )

    getattr(
        rig.backend,
        operation,
    ).side_effect = primary

    inject_transition(
        monkeypatch,
        "release_failed",
        interrupt,
        timing,
        resource,
    )

    with pytest.raises(KeyboardInterrupt) as caught:
        rig.session.close()

    assert caught.value is interrupt

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


def test_release_failure_then_dispose_interrupt(rig):
    rig.session.open()

    primary = RuntimeError(
        "primary release failure"
    )

    interrupt = KeyboardInterrupt(
        "secondary dispose interrupt"
    )

    rig.backend.release_data.side_effect = primary
    rig.backend.dispose.side_effect = interrupt

    with pytest.raises(KeyboardInterrupt) as caught:
        rig.session.close()

    assert caught.value is interrupt

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


def test_open_failure_then_dispose_interrupt(rig):
    primary = RuntimeError(
        "primary open failure"
    )

    interrupt = KeyboardInterrupt(
        "rollback interrupt"
    )

    rig.backend.verify_descriptors.side_effect = primary
    rig.backend.dispose.side_effect = interrupt

    with pytest.raises(RuntimeError) as caught:
        rig.session.open()

    assert caught.value is primary

    assert any(
        str(interrupt) in error
        for error in rig.session.errors
    )

    assert not rig.session.cleanup_complete
    assert_terminal(rig)


# ==================================================
# C.6: Terminal session reuse
# ==================================================

@pytest.mark.parametrize(
    "operation",
    [
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
    ],
)
def test_failed_session_cannot_repeat_operations(
    rig,
    operation,
):
    getattr(
        rig.backend,
        operation,
    ).side_effect = RuntimeError(
        "terminal acquisition failure"
    )

    with pytest.raises(RuntimeError):
        rig.session.open()

    calls_before = list(
        rig.backend.mock_calls
    )

    cleanup_complete = rig.session.cleanup_complete

    assert cleanup_complete is (
        operation == "verify_descriptors"
    )

    for _ in range(3):
        with pytest.raises(USBSessionError):
            rig.session.open()

        if cleanup_complete:
            rig.session.close()
        else:
            with pytest.raises(USBSessionError):
                rig.session.close()

        assert rig.session.state is SessionState.FAULTED
        assert rig.session.cleanup_complete is cleanup_complete

    assert rig.backend.mock_calls == calls_before

    rig.backend.dispose.assert_called_once()

    assert rig.session.state is SessionState.FAULTED


# ==================================================
# D.2-B.2-C-R.2: F09 interruption precedence
# ==================================================

def assert_interrupt_result(rig, interrupt):
    with pytest.raises(type(interrupt)) as caught:
        rig.session.close()

    assert caught.value is interrupt

    assert not rig.session.cleanup_complete

    assert any(
        str(interrupt) in error
        for error in rig.session.errors
    )

    assert_terminal(rig)


@pytest.mark.parametrize("timing", ["before", "after"])
def test_accounting_error_then_dispose_interrupt(
    rig, monkeypatch, timing
):
    rig.session.open()

    primary = RuntimeError(
        "begin cleanup accounting failure"
    )

    interrupt = KeyboardInterrupt(
        "dispose interruption after accounting failure"
    )

    inject_transition(
        monkeypatch,
        "begin_cleanup",
        primary,
        timing,
    )

    rig.backend.dispose.side_effect = interrupt

    assert_interrupt_result(rig, interrupt)

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    assert_no_explicit_cleanup(rig)


@pytest.mark.parametrize("timing", ["before", "after"])
def test_operation_error_then_finish_interrupt(
    rig, monkeypatch, timing
):
    rig.session.open()

    primary = RuntimeError(
        "release operation failure"
    )

    interrupt = KeyboardInterrupt(
        "finish cleanup interruption"
    )

    rig.backend.release_data.side_effect = primary

    inject_transition(
        monkeypatch,
        "finish_cleanup",
        interrupt,
        timing,
    )

    assert_interrupt_result(rig, interrupt)

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()


def test_accounting_error_then_finish_interrupt(
    rig, monkeypatch
):
    rig.session.open()

    primary = RuntimeError(
        "initial cleanup accounting failure"
    )

    interrupt = KeyboardInterrupt(
        "final accounting interruption"
    )

    inject_transition(
        monkeypatch,
        "begin_cleanup",
        primary,
        "before",
    )

    inject_transition(
        monkeypatch,
        "finish_cleanup",
        interrupt,
        "before",
    )

    assert_interrupt_result(rig, interrupt)

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    assert_no_explicit_cleanup(rig)


def test_first_interrupt_precedes_second_interrupt(
    rig,
):
    rig.session.open()

    first = KeyboardInterrupt(
        "first release interruption"
    )

    second = KeyboardInterrupt(
        "second dispose interruption"
    )

    rig.backend.release_data.side_effect = first
    rig.backend.dispose.side_effect = second

    assert_interrupt_result(rig, first)

    assert any(
        str(second) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()


def test_first_interrupt_precedes_later_ordinary_error(
    rig,
):
    rig.session.open()

    interrupt = KeyboardInterrupt(
        "initial release interruption"
    )

    secondary = RuntimeError(
        "later disposal error"
    )

    rig.backend.release_data.side_effect = interrupt
    rig.backend.dispose.side_effect = secondary

    assert_interrupt_result(rig, interrupt)

    assert any(
        str(secondary) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()


def test_first_accounting_interrupt_precedes_dispose_interrupt(
    rig, monkeypatch
):
    rig.session.open()

    first = KeyboardInterrupt(
        "first accounting interruption"
    )

    second = KeyboardInterrupt(
        "second disposal interruption"
    )

    inject_transition(
        monkeypatch,
        "begin_cleanup",
        first,
        "before",
    )

    rig.backend.dispose.side_effect = second

    assert_interrupt_result(rig, first)

    assert any(
        str(second) in error
        for error in rig.session.errors
    )

    assert_no_explicit_cleanup(rig)


def test_first_secondary_interrupt_precedes_dispose_interrupt(
    rig, monkeypatch
):
    rig.session.open()

    primary = RuntimeError(
        "ordinary release failure"
    )

    first = KeyboardInterrupt(
        "first release accounting interruption"
    )

    second = KeyboardInterrupt(
        "second dispose interruption"
    )

    rig.backend.release_data.side_effect = primary
    rig.backend.dispose.side_effect = second

    inject_transition(
        monkeypatch,
        "release_failed",
        first,
        "before",
        I,
    )

    assert_interrupt_result(rig, first)

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    assert any(
        str(second) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()


def test_open_primary_precedes_multiple_rollback_interrupts(
    rig, monkeypatch
):
    primary = ValueError(
        "original opening failure"
    )

    first = KeyboardInterrupt(
        "rollback accounting interruption"
    )

    second = KeyboardInterrupt(
        "rollback disposal interruption"
    )

    rig.backend.verify_descriptors.side_effect = primary

    inject_transition(
        monkeypatch,
        "begin_cleanup",
        first,
        "before",
    )

    rig.backend.dispose.side_effect = second

    with pytest.raises(ValueError) as caught:
        rig.session.open()

    assert caught.value is primary

    for error in (first, second):
        assert any(
            str(error) in message
            for message in rig.session.errors
        )

    assert not rig.session.cleanup_complete

    assert_no_explicit_cleanup(rig)
    assert_terminal(rig)


def test_system_exit_is_not_suppressed(
    rig, monkeypatch
):
    rig.session.open()

    primary = RuntimeError(
        "ordinary release failure before SystemExit"
    )

    interrupt = SystemExit(73)

    rig.backend.release_data.side_effect = primary

    inject_transition(
        monkeypatch,
        "release_failed",
        interrupt,
        "before",
        I,
    )

    assert_interrupt_result(rig, interrupt)

    assert any(
        str(primary) in error
        for error in rig.session.errors
    )

    rig.backend.restore_cdc.assert_not_called()
