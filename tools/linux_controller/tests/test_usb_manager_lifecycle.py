from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.connection import ConnectionManager


def test_new_manager_has_available_slot():

    manager = ConnectionManager()

    assert manager.worker_finished
    assert not manager.usb_cleanup_pending
    assert manager.connection_block_reason is None


@pytest.mark.parametrize(
    "closed,alive,finished",
    [
        (False, True, False),
        (True, True, False),
        (False, False, False),
        (True, False, True),
    ],
)
def test_worker_termination_contract(
    closed, alive, finished
):

    manager = ConnectionManager()
    manager.client = Mock()

    manager.client.closed.is_set.return_value = closed
    manager.client.thread.is_alive.return_value = alive

    assert manager.worker_finished is finished

    if finished:
        assert manager.connection_block_reason is None
    else:
        assert manager.connection_block_reason


@pytest.mark.parametrize(
    "complete",
    [False, True],
)
def test_usb_cleanup_contract(complete):

    manager = ConnectionManager()

    manager._native_usb_session = SimpleNamespace(
        cleanup_complete=complete
    )

    assert manager.usb_cleanup_pending is not complete

    if complete:
        assert manager.connection_block_reason is None
    else:
        assert "incompleta" in manager.connection_block_reason


@pytest.mark.parametrize(
    "entrypoint",
    ["connect", "connect_device"],
)
def test_closed_event_alone_does_not_authorize_reconnect(
    entrypoint
):

    manager = ConnectionManager()

    manager.client = Mock()
    manager.client.closed.is_set.return_value = True
    manager.client.thread.is_alive.return_value = True

    with pytest.raises(ValueError, match="Worker"):

        if entrypoint == "connect":

            manager.connect(
                "/dev/ttyACM1",
                Mock(),
            )

        else:

            manager.connect_device(
                None,
                None,
                Mock(),
            )
