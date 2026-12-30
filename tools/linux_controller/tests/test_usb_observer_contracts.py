"""Permanent observer contract reinforcement.

No real USB operations. No production changes.
"""

from unittest.mock import call

import pytest

from test_usb_session_observer import (
    ACQUISITION,
    OPERATIONS,
    arguments,
    assert_detected,
    invoke,
    make_observer,
    rig,
)


@pytest.mark.parametrize("operation", OPERATIONS)
def test_return_value_identity(rig, operation):
    """OBS01: preserve return identity for all eight operations."""

    audit, backend = make_observer(rig.session)

    expected = object()

    target = getattr(backend, operation)
    target.return_value = expected

    lifecycle = (
        "open" if operation in ACQUISITION
        else "close"
    )

    with audit.gate.operation(lifecycle) as permit:
        result = invoke(
            backend,
            operation,
            audit.owner,
            permit,
        )

        assert result is expected

    assert target.call_count == 1

    assert target.call_args.kwargs["owner"] is audit.owner
    assert target.call_args.kwargs["permit"] is permit

    assert len(audit.records) == 1
    assert audit.records[0][0] == operation
    assert audit.records[0][2] is permit

    assert not audit.violations

    audit.verify(backend)


@pytest.mark.parametrize(
    "exception_type",
    (RuntimeError, KeyboardInterrupt, SystemExit),
    ids=lambda cls: cls.__name__,
)
def test_violation_survives_injected_exception(
    rig,
    exception_type,
):
    """OBS02: retain violation and original exception identity."""

    audit, backend = make_observer(rig.session)

    primary = exception_type("injected primary")
    wrong_owner = object()

    assert wrong_owner is not audit.owner

    backend.claim_data.side_effect = primary

    with audit.gate.operation("open") as permit:
        with pytest.raises(exception_type) as caught:
            invoke(
                backend,
                "claim_data",
                wrong_owner,
                permit,
            )

        assert caught.value is primary

    backend.claim_data.assert_called_once_with(
        owner=wrong_owner,
        permit=permit,
    )

    assert_detected(
        audit,
        backend,
        "incorrect owner identity",
    )


def test_explicit_mock_bookkeeping(rig):
    """OBS03: preserve complete Mock call accounting."""

    audit, backend = make_observer(rig.session)

    first = object()
    second = object()
    third = object()

    backend.open_handle.side_effect = [first, second]
    backend.verify_descriptors.return_value = third

    expected_calls = []

    with audit.gate.operation("open") as permit:

        select_args = arguments("select")

        backend.select(
            *select_args,
            owner=audit.owner,
            permit=permit,
        )

        expected_calls.append(
            call.select(
                *select_args,
                owner=audit.owner,
                permit=permit,
            )
        )

        for expected in (first, second):
            result = invoke(
                backend,
                "open_handle",
                audit.owner,
                permit,
            )

            assert result is expected

            expected_calls.append(
                call.open_handle(
                    owner=audit.owner,
                    permit=permit,
                )
            )

        assert invoke(
            backend,
            "verify_descriptors",
            audit.owner,
            permit,
        ) is third

        expected_calls.append(
            call.verify_descriptors(
                owner=audit.owner,
                permit=permit,
            )
        )

    expected_handle_call = call(
        owner=audit.owner,
        permit=permit,
    )

    assert backend.open_handle.call_count == 2

    assert backend.open_handle.call_args == (
        expected_handle_call
    )

    assert backend.open_handle.call_args_list == [
        expected_handle_call,
        expected_handle_call,
    ]

    assert backend.select.call_count == 1
    assert backend.verify_descriptors.call_count == 1

    assert backend.mock_calls == expected_calls
    assert backend.method_calls == expected_calls

    for recorded in backend.open_handle.call_args_list:
        assert recorded.kwargs["owner"] is audit.owner
        assert recorded.kwargs["permit"] is permit

    assert len(audit.records) == 4

    assert [record[0] for record in audit.records] == [
        "select",
        "open_handle",
        "open_handle",
        "verify_descriptors",
    ]

    assert all(
        record[2] is permit
        for record in audit.records
    )

    assert not audit.violations

    audit.verify(backend)
