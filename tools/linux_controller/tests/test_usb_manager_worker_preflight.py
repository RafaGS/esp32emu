from dataclasses import replace
from threading import current_thread
from unittest.mock import Mock

import pytest

from mac3_controller.connection import ConnectionManager
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportState
from mac3_controller.transports.usb_configuration import LibUSBConfig
from mac3_controller.transports.usb_discovery import discover_usb
from mac3_controller.transports.usb_backend import PyUSBBackend

from test_usb_discovery import make_device


@pytest.mark.parametrize(
    "scenario",
    [
        "disappeared",
        "replacement",
        "duplicate",
        "unavailable",
        "discovery_error",
    ],
)
def test_worker_rejects_changed_usb_selection(
    tmp_path, monkeypatch, scenario
):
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

    caller = current_thread()
    worker_calls = []
    dispose_calls = []

    monkeypatch.setattr(
        manager,
        "discover_usb_devices",
        Mock(return_value=devices),
    )

    def worker_discovery(cfg, **kwargs):
        worker_calls.append(current_thread())

        assert cfg is config
        assert current_thread() is not caller

        if scenario == "disappeared":
            return ()

        if scenario == "replacement":
            instance = replace(
                device.instance,
                address=device.instance.address + 1,
            )
            return (
                replace(device, instance=instance),
            )

        if scenario == "duplicate":
            return (device, device)

        if scenario == "unavailable":
            return (
                replace(device, available=False),
            )

        if scenario == "discovery_error":
            raise OSError("Injected discovery failure")

        raise AssertionError(scenario)

    monkeypatch.setattr(
        "mac3_controller.transports.usb_discovery.discover_usb",
        worker_discovery,
    )

    forbidden = {}

    for name in (
        "select",
        "open_handle",
        "verify_descriptors",
        "detach_cdc",
        "claim_data",
        "release_data",
        "restore_cdc",
        "bulk_read",
        "bulk_write",
    ):
        operation = Mock(
            side_effect=AssertionError(
                f"Forbidden USB operation: {name}"
            )
        )

        monkeypatch.setattr(
            PyUSBBackend, name, operation
        )

        forbidden[name] = operation

    original_dispose = PyUSBBackend.dispose

    def audited_dispose(self, **kwargs):
        dispose_calls.append(current_thread())

        assert current_thread() is not caller
        assert not self.has_local_reference

        return original_dispose(self, **kwargs)

    monkeypatch.setattr(
        PyUSBBackend,
        "dispose",
        audited_dispose,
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

    observer = Mock()

    manager.connect_usb_device(
        device,
        observer,
        usb_config=config,
    )

    client = manager.client

    assert isinstance(client, SerialClient)

    try:
        assert client.closed.wait(5)
    finally:
        if client.thread.is_alive():
            client.stop()

        client.thread.join(5)

    assert not client.thread.is_alive()

    assert worker_calls == [client.thread]
    assert dispose_calls == [client.thread]

    assert client.state is TransportState.ERROR
    assert client.error

    assert manager.worker_finished
    assert not manager.usb_cleanup_pending
    assert manager.connection_block_reason is None

    assert manager._native_usb_session.cleanup_complete
    assert manager._native_usb_session.ledger is None

    assert not client.transport.is_open

    for operation in forbidden.values():
        operation.assert_not_called()

    serial_factory.assert_not_called()

    manager.discover_usb_devices.assert_called_once_with(
        config
    )
