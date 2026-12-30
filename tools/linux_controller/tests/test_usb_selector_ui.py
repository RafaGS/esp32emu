from dataclasses import replace
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.ui import MainWindow, NATIVE_USB
from mac3_controller.core.models import TransportState
from mac3_controller.transports.usb_discovery import discover_usb

from test_usb_discovery import make_device


class FakeCombo:

    def __init__(self, value=""):
        self.value = value
        self.values = []

    def get(self):
        return self.value

    def set(self, value):
        self.value = value

    def configure(self, **kwargs):
        self.values = kwargs.get("values", self.values)


@pytest.fixture
def rig(tmp_path):

    make_device(tmp_path)

    devices = tuple(
        discover_usb(sysfs_root=tmp_path)
    )

    assert len(devices) == 1

    app = MainWindow.__new__(MainWindow)

    app.demo = False
    app.closing = None
    app.selected_device = None
    app.selected_route = None
    app.selection_lost = False
    app.connection_resolution = None
    app.port_options = {}

    app.port = FakeCombo()
    app.profiles = FakeCombo(NATIVE_USB)

    app.config_status = Mock()
    app.keyboard = Mock()
    app.events = Mock()
    app.log = Mock()
    app.pad = Mock()

    app.manager = Mock()
    app.manager.client = None
    app.manager.worker_finished = True
    app.manager.connection_block_reason = None
    app.manager.state = TransportState.DISCONNECTED
    app.manager.discover_usb_devices.return_value = devices

    return SimpleNamespace(
        app=app,
        device=devices[0],
        devices=devices,
    )


def test_unique_native_device_selected(rig):

    app = rig.app

    app.refresh()

    assert app.selected_device == rig.device
    assert app.selected_route is None
    assert app.physical_connection_ready()

    app.manager.discover_devices.assert_not_called()


def test_explicit_native_connection_dispatch(rig):

    app = rig.app

    app.refresh()
    app.connect()

    app.manager.connect_usb_device.assert_called_once_with(
        rig.device,
        app.events.put,
    )

    app.manager.connect_device.assert_not_called()
    app.manager.connect.assert_not_called()


def test_disappeared_device_not_replaced(rig):

    app = rig.app

    app.refresh()

    app.manager.discover_usb_devices.return_value = ()

    app.refresh()

    assert app.selected_device is None
    assert app.selection_lost
    assert not app.physical_connection_ready()

    app.manager.discover_usb_devices.return_value = rig.devices

    app.refresh()

    assert app.selected_device is None
    assert app.selection_lost


def test_changed_instance_invalidates_selection(rig):

    app = rig.app

    app.refresh()

    instance = replace(
        rig.device.instance,
        address=rig.device.instance.address + 1,
    )

    changed = replace(
        rig.device,
        instance=instance,
    )

    app.manager.discover_usb_devices.return_value = (
        changed,
    )

    app.refresh()

    assert app.selected_device is None
    assert app.selection_lost
    assert not app.physical_connection_ready()


def test_duplicate_identity_not_selectable(rig):

    app = rig.app

    app.manager.discover_usb_devices.return_value = (
        rig.device,
        rig.device,
    )

    app.refresh()

    assert app.selected_device is None
    assert not app.port_options
    assert not app.physical_connection_ready()


@pytest.mark.parametrize(
    "field",
    ["compatible", "available"],
)
def test_incompatible_device_not_selectable(rig, field):

    app = rig.app

    app.manager.discover_usb_devices.return_value = (
        replace(rig.device, **{field: False}),
    )

    app.refresh()

    assert app.selected_device is None
    assert not app.physical_connection_ready()


def test_discovery_error_never_falls_back(rig):

    app = rig.app

    app.refresh()

    app.manager.discover_usb_devices.side_effect = OSError(
        "discovery failure"
    )

    app.refresh()

    assert app.selection_lost
    assert app.selected_device is None

    app.manager.discover_devices.assert_not_called()


def test_explicit_reselection_after_loss(rig):

    app = rig.app

    app.refresh()

    app.manager.discover_usb_devices.return_value = ()

    app.refresh()

    app.manager.discover_usb_devices.return_value = rig.devices

    app.refresh()

    assert app.selection_lost

    app.port.set(next(iter(app.port_options)))

    app.port_changed()

    assert not app.selection_lost
    assert app.selected_device == rig.device
    assert app.physical_connection_ready()


def test_cleanup_failure_blocks_gui_connect(rig):

    app = rig.app

    app.refresh()

    app.manager.connection_block_reason = (
        "Liberación USB anterior incompleta"
    )

    app.connect()

    app.manager.connect_usb_device.assert_not_called()
    app.manager.connect_device.assert_not_called()
    app.manager.connect.assert_not_called()


def test_live_worker_blocks_refresh(rig):

    app = rig.app

    app.manager.worker_finished = False

    app.refresh()

    app.manager.discover_usb_devices.assert_not_called()


def test_stale_combobox_value_blocks_connect(rig):

    app = rig.app

    app.refresh()
    app.port.set("stale selection")

    app.connect()

    app.manager.connect_usb_device.assert_not_called()


def test_native_connect_error_never_falls_back(rig):

    app = rig.app

    app.refresh()

    app.manager.connect_usb_device.side_effect = OSError(
        "USB acquisition failure"
    )

    with pytest.raises(OSError):

        app.connect()

    app.manager.connect_device.assert_not_called()
    app.manager.connect.assert_not_called()
