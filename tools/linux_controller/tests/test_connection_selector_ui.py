from types import SimpleNamespace

import pytest

from mac3_controller.core.models import TransportState as T
from unittest.mock import Mock, patch

from mac3_controller.ui import MainWindow
from mac3_controller.transports.discovery import discover_serial_devices
from mac3_controller.transports.configuration import (
    ConnectionProfile,
    ResolutionStatus,
    resolve_transport_configuration,
)


class Combo:
    def __init__(self, value=""):
        self.value = value
        self.values = []

    def get(self):
        return self.value

    def set(self, value):
        self.value = value

    def configure(self, **kwargs):
        if "values" in kwargs:
            self.values = kwargs["values"]

    config = configure


def device(route, vid=0x1A86, pid=0x55D3):
    raw = SimpleNamespace(
        device=route,
        vid=vid,
        pid=pid,
        serial_number="test-serial",
        description="Simulated adapter",
    )

    devices = discover_serial_devices(
        lambda: [raw],
        lambda path: path,
        lambda: (),
        lambda: (),
    )
    return devices[0]


def app_with_devices(devices, demo=False):
    app = MainWindow.__new__(MainWindow)

    app.demo = demo
    app.manager = Mock()
    app.manager.worker_finished = True
    app.manager.usb_cleanup_pending = False
    app.manager.connection_block_reason = None
    app.manager.client = None
    app.manager.state = T.DISCONNECTED
    app.manager.inputs = None
    app.manager.warnings = []
    app.manager.discover_devices.return_value = devices
    app.manager.resolve_device_config.side_effect = (
        resolve_transport_configuration
    )

    app.port = Combo()
    app.profiles = Combo("Waveshare UART")
    app.port_options = {}

    app.selected_device = None
    app.selected_route = None
    app.selection_lost = False
    app.connection_resolution = None

    app.config_status = Mock()
    app.log = Mock()
    app.keyboard = Mock()
    app.events = Mock()
    app.events.empty.return_value = True
    app.closing = None
    app.ticket = None
    app.switching = False
    app.pad = Mock()
    app.pad.pointer = None
    app.link = Mock()
    app.status = Mock()
    app.snap = Mock()
    app.send = Mock()
    app.root = Mock()

    return app


def test_waveshare_selected_with_both_adapters():
    qinheng = device("/dev/ttyACM0")
    native = device("/dev/ttyACM1", 0x303A, 0x1001)

    app = app_with_devices([native, qinheng])
    app.refresh()

    assert app.selected_device == qinheng
    assert app.selected_route == "/dev/ttyACM0"
    assert app.connection_resolution.status is ResolutionStatus.VALID
    assert app.connection_resolution.config.baudrate == 921600
    assert app.connection_resolution.config.dtr is False

    app.manager.ports.assert_not_called()
    app.manager.connect.assert_not_called()
    app.manager.connect_device.assert_not_called()


def test_explicit_profile_change():
    qinheng = device("/dev/ttyACM0")
    native = device("/dev/ttyACM1", 0x303A, 0x1001)

    app = app_with_devices([qinheng, native])
    app.refresh()

    app.profiles.set("USB Serial/JTAG")
    app.profile_changed()

    assert app.selected_device == native
    assert app.connection_resolution.config.baudrate == 115200
    assert app.connection_resolution.config.dtr is True


def test_multiple_candidates_are_not_preselected():
    app = app_with_devices([
        device("/dev/ttyACM0"),
        device("/dev/ttyACM1"),
    ])

    app.refresh()

    assert app.selected_device is None
    assert app.port.get() == ""
    assert len(app.port_options) == 2


def test_manual_selection_maps_exact_device():
    first = device("/dev/ttyACM0")
    second = device("/dev/ttyACM1")

    app = app_with_devices([first, second])
    app.refresh()

    label = next(
        text
        for text, value in app.port_options.items()
        if value[0] == second
    )

    app.port.set(label)
    app.port_changed()

    assert app.selected_device == second
    assert app.selected_route == "/dev/ttyACM1"


def test_invalidated_selection_is_not_replaced():
    old = device("/dev/ttyACM0")
    other = device("/dev/ttyACM1")

    app = app_with_devices([old])
    app.refresh()

    app.manager.discover_devices.return_value = [other]
    app.refresh()

    assert app.selected_device is None
    assert app.selection_lost

    # Otra actualización tampoco sustituye el dispositivo perdido.
    app.refresh()

    assert app.selected_device is None
    assert app.port.get() == ""


@pytest.mark.parametrize(
    "vid,pid,label,profile",
    [
        (
            0x1A86, 0x55D3,
            "Waveshare UART",
            ConnectionProfile.WAVESHARE_UART,
        ),
        (
            0x303A, 0x1001,
            "USB Serial/JTAG",
            ConnectionProfile.USB_SERIAL_JTAG,
        ),
    ],
)
def test_physical_connection_uses_exact_selection(
    vid, pid, label, profile
):
    found = device("/dev/ttyACM0", vid, pid)
    app = app_with_devices([found])
    app.profiles.set(label)
    app.refresh()

    assert app.physical_connection_ready()

    app.connect()

    app.manager.connect_device.assert_called_once_with(
        found,
        profile,
        app.events.put,
        selected_route="/dev/ttyACM0",
    )
    app.manager.connect.assert_not_called()


def test_demo_preserves_historical_route():
    app = app_with_devices([], demo=True)
    app.refresh()

    assert app.port.get() == "DEMO"
    app.manager.discover_devices.assert_not_called()
    app.manager.ports.assert_not_called()

    with patch("mac3_controller.ui.Mac3Simulator"):
        app.connect()

    app.manager.connect.assert_called_once()
    app.manager.connect_device.assert_not_called()


@pytest.mark.parametrize(
    "problem",
    [
        "incompatible",
        "no-selection",
        "invalidated",
        "no-profile",
        "unknown",
        "conflict",
        "closing",
        "disconnecting",
        "route-mismatch",
        "label-mismatch",
    ],
)
def test_invalid_physical_connection_is_blocked(problem):
    found = device("/dev/ttyACM0")
    app = app_with_devices([found])
    app.refresh()

    if problem == "incompatible":
        app.profiles.set("USB Serial/JTAG")

    elif problem == "no-selection":
        app.selected_device = None

    elif problem == "invalidated":
        app.selection_lost = True

    elif problem == "no-profile":
        app.profiles.set("")

    elif problem == "unknown":
        unknown = device("/dev/ttyACM0", 0xFFFF, 0x1234)
        app.selected_device = unknown
        app.port_options[app.port.get()] = (
            unknown, app.selected_route
        )

    elif problem == "conflict":
        from dataclasses import replace

        conflicting = replace(
            found,
            conflicts=("VID/PID conflict",),
        )
        app.selected_device = conflicting
        app.port_options[app.port.get()] = (
            conflicting, app.selected_route
        )

    elif problem == "closing":
        app.closing = 100

    elif problem == "disconnecting":
        app.manager.state = T.DISCONNECTING

    elif problem == "route-mismatch":
        app.selected_route = "/dev/incorrect"

    elif problem == "label-mismatch":
        app.port.set("Otra selección")

    app.connect()

    app.manager.connect_device.assert_not_called()
    app.manager.connect.assert_not_called()


def test_active_session_can_disconnect():
    app = app_with_devices([device("/dev/ttyACM0")])
    app.refresh()

    app.manager.client = Mock()
    app.manager.client.closed.is_set.return_value = False
    app.manager.state = T.CONNECTED

    app.connect()

    app.pad.leave.assert_called_once()
    app.manager.disconnect.assert_called_once()
    app.manager.connect_device.assert_not_called()
    app.manager.connect.assert_not_called()


def test_initial_rejection_never_falls_back():
    app = app_with_devices([device("/dev/ttyACM0")])
    app.refresh()

    app.manager.connect_device.side_effect = ValueError(
        "Selección rechazada"
    )

    app.call(app.connect)

    app.manager.connect_device.assert_called_once()
    app.manager.connect.assert_not_called()
    app.manager.discover_devices.assert_called_once()
    app.log.assert_called_with("Selección rechazada")


def test_button_tracks_connection_and_selection():
    app = app_with_devices([device("/dev/ttyACM0")])
    app.refresh()

    app.tick()
    app.link.config.assert_called_with(
        text="Conectar", state="normal"
    )

    app.selection_lost = True
    app.tick()
    app.link.config.assert_called_with(
        text="Conectar", state="disabled"
    )

    app.manager.client = Mock()
    app.manager.client.closed.is_set.return_value = False
    app.manager.state = T.CONNECTED
    app.manager.worker_finished = False
    app.manager.connection_block_reason = "Worker anterior todavía activo"

    app.tick()
    app.link.config.assert_called_with(
        text="Desconectar", state="normal"
    )

    app.manager.state = T.DISCONNECTING
    app.tick()
    app.link.config.assert_called_with(
        text="Desconectar", state="disabled"
    )


def test_stale_resolution_cannot_enable_button():
    app = app_with_devices([device("/dev/ttyACM0")])
    app.refresh()

    app.profiles.set("USB Serial/JTAG")
    app.tick()

    app.link.config.assert_called_with(
        text="Conectar", state="disabled"
    )
