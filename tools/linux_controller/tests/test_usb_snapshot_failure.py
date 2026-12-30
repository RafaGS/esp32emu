"""Snapshot diagnostics must not replace primary failures."""

import pytest

from mac3_controller.transports.usb_ownership import (
    OwnershipSnapshot,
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


def inject_snapshot_failure(monkeypatch, error):

    def fail(cls, ledger):
        raise error

    monkeypatch.setattr(
        OwnershipSnapshot,
        "capture",
        classmethod(fail),
    )


@pytest.mark.parametrize(
    "primary_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
@pytest.mark.parametrize(
    "secondary_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_open_primary_preserved(
    integrated,
    monkeypatch,
    primary_type,
    secondary_type,
):
    rig = integrated

    primary = primary_type("primary open failure")
    secondary = secondary_type("snapshot failure")

    def fail():
        raise primary

    rig.external.hooks["claim_data"] = fail

    inject_snapshot_failure(monkeypatch, secondary)

    with pytest.raises(primary_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert rig.session.ledger is None

    assert rig.session.ledger_snapshot_error == (
        secondary_type.__name__
    )

    assert rig.session.state is SessionState.FAULTED

    assert rig.external.disposed


@pytest.mark.parametrize(
    "primary_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
@pytest.mark.parametrize(
    "secondary_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_close_primary_preserved(
    integrated,
    monkeypatch,
    primary_type,
    secondary_type,
):
    rig = integrated

    rig.session.open()

    primary = primary_type("primary close failure")
    secondary = secondary_type("snapshot failure")

    def fail():
        raise primary

    rig.external.hooks["release_data"] = fail

    inject_snapshot_failure(monkeypatch, secondary)

    expected = (
        USBSessionError
        if primary_type is RuntimeError
        else primary_type
    )

    with pytest.raises(expected) as caught:
        rig.session.close()

    if primary_type is RuntimeError:
        assert caught.value.__cause__ is primary
    else:
        assert caught.value is primary

    assert rig.session.ledger is None

    assert rig.session.ledger_snapshot_error == (
        secondary_type.__name__
    )

    assert rig.external.disposed


@pytest.mark.parametrize(
    "error_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_successful_acquisition_snapshot_failure_rolls_back(
    integrated, monkeypatch, error_type
):
    rig = integrated

    primary = error_type("snapshot publication failed")

    inject_snapshot_failure(monkeypatch, primary)

    with pytest.raises(error_type) as caught:
        rig.session.open()

    assert caught.value is primary

    assert rig.session.state is SessionState.FAULTED
    assert rig.session.ledger is None

    assert rig.session.cleanup_complete

    assert rig.external.names() == (
        OPEN_EVENTS + CLOSE_EVENTS
    )

    assert rig.external.disposed
    assert not rig.external.handle_open
    assert not rig.external.claimed

    rig.external.assert_drivers("cdc_acm", "cdc_acm")


@pytest.mark.parametrize(
    "error_type",
    [RuntimeError, KeyboardInterrupt, SystemExit],
)
def test_close_snapshot_failure_does_not_repeat_cleanup(
    integrated, monkeypatch, error_type
):
    rig = integrated

    rig.session.open()

    primary = error_type("snapshot publication failed")

    inject_snapshot_failure(monkeypatch, primary)

    with pytest.raises(error_type) as caught:
        rig.session.close()

    assert caught.value is primary

    assert rig.session.cleanup_complete
    assert rig.session.ledger is None

    assert rig.external.names() == (
        OPEN_EVENTS + CLOSE_EVENTS
    )

    assert rig.external.disposed

    rig.external.util.dispose_resources.assert_called_once()
