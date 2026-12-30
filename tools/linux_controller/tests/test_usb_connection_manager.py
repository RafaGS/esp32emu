from dataclasses import replace
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.connection import ConnectionManager
from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
)
from mac3_controller.transports.usb_discovery import (
    discover_usb,
)
from mac3_controller.transports.usb_transport import (
    LibUSBTransport,
)

from test_usb_discovery import make_device


@pytest.fixture
def selection(tmp_path, monkeypatch):

    make_device(tmp_path)

    config = LibUSBConfig()

    devices = discover_usb(
        config,
        sysfs_root=tmp_path,
    )

    assert len(devices) == 1

    device = devices[0]

    assert device.available
    assert device.compatible

    manager = ConnectionManager()

    discovery = Mock(return_value=devices)

    monkeypatch.setattr(
        manager,
        "discover_usb_devices",
        discovery,
    )

    client = Mock()

    client_factory = Mock(return_value=client)

    monkeypatch.setattr(
        "mac3_controller.connection.SerialClient",
        client_factory,
    )

    monkeypatch.setattr(
        "mac3_controller.inputs.InputEngine",
        Mock(),
    )

    serial_factory = Mock(
        side_effect=AssertionError(
            "Unexpected serial fallback"
        )
    )

    monkeypatch.setattr(
        "mac3_controller.connection.PySerialTransport",
        serial_factory,
    )

    yield SimpleNamespace(
        manager=manager,
        config=config,
        device=device,
        devices=devices,
        discovery=discovery,
        client=client,
        client_factory=client_factory,
        serial_factory=serial_factory,
        root=tmp_path,
    )

    serial_factory.assert_not_called()


def test_explicit_usb_connection(selection):

    s = selection
    observer = Mock()

    s.manager.connect_usb_device(
        s.device,
        observer,
        usb_config=s.config,
    )

    args = s.client_factory.call_args.args

    assert isinstance(args[0], LibUSBTransport)
    assert args[1].dtr is False
    assert args[1].rts is False
    assert args[2] == 1

    assert s.manager.generation == 1
    assert s.manager.client is s.client

    assert not args[0].is_open

    s.client.bus.subscribe.assert_called_once_with(
        observer
    )

    s.client.start.assert_called_once_with()

    s.discovery.assert_called_once_with(s.config)


@pytest.mark.parametrize(
    "field",
    ["compatible", "available"],
)
def test_unavailable_selection_rejected(
    selection, field
):

    s = selection

    device = replace(
        s.device,
        **{field: False},
    )

    with pytest.raises(ValueError):

        s.manager.connect_usb_device(
            device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()

    assert s.manager.generation == 0


def test_disappeared_device_rejected(selection):

    s = selection
    s.discovery.return_value = []

    with pytest.raises(Exception):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()


def test_duplicate_identity_rejected(selection):

    s = selection

    s.discovery.return_value = [
        s.device,
        s.device,
    ]

    with pytest.raises(Exception):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()


def test_changed_instance_rejected(selection):

    s = selection

    instance = replace(
        s.device.instance,
        address=s.device.instance.address + 1,
    )

    s.discovery.return_value = [
        replace(s.device, instance=instance)
    ]

    with pytest.raises(ValueError):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()


def test_active_worker_rejected(selection):

    s = selection

    previous = Mock()
    previous.closed.is_set.return_value = False

    s.manager.client = previous

    with pytest.raises(ValueError, match="Sesión activa"):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.discovery.assert_not_called()
    s.client_factory.assert_not_called()


def test_closed_event_not_worker_termination(selection):

    s = selection

    previous = Mock()
    previous.closed.is_set.return_value = True
    previous.thread.is_alive.return_value = True

    s.manager.client = previous

    with pytest.raises(ValueError, match="Worker"):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()


@pytest.mark.parametrize(
    "entrypoint",
    ["usb", "serial", "serial_device"],
)
def test_incomplete_usb_cleanup_blocks_connection(
    selection, entrypoint
):

    s = selection

    s.manager._native_usb_session = SimpleNamespace(
        cleanup_complete=False
    )

    with pytest.raises(ValueError, match="incompleta"):

        if entrypoint == "usb":

            s.manager.connect_usb_device(
                s.device,
                Mock(),
                usb_config=s.config,
            )

        elif entrypoint == "serial":

            s.manager.connect(
                "/dev/ttyACM1",
                Mock(),
            )

        else:

            s.manager.connect_device(
                None,
                None,
                Mock(),
            )

    s.client_factory.assert_not_called()


def test_invalid_usb_configuration_rejected(selection):

    s = selection

    with pytest.raises(TypeError):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=object(),
        )

    s.discovery.assert_not_called()
    s.client_factory.assert_not_called()


def test_discovery_failure_does_not_fallback(selection):

    s = selection

    s.discovery.side_effect = OSError(
        "USB discovery failure"
    )

    with pytest.raises(OSError, match="USB discovery"):

        s.manager.connect_usb_device(
            s.device,
            Mock(),
            usb_config=s.config,
        )

    s.client_factory.assert_not_called()
