import json
import subprocess
from unittest.mock import Mock, patch

import pytest

from mac3_controller import desktop
from mac3_controller.controls import preferred_port
from mac3_controller.desktop import CINNAMON, GNOME, ThemeMonitor, detect, setting
from mac3_controller.preferences import Preferences, config_path
from mac3_controller.styles import PALETTES
from mac3_controller.ui import MainWindow


@pytest.mark.parametrize(
    "ports,current,expected",
    [
        (["/dev/ttyACM0", "/dev/ttyACM1"], "", "/dev/ttyACM1"),
        (["/dev/ttyUSB2", "/dev/ttyUSB3"], "", "/dev/ttyUSB2"),
        ([], "/dev/ttyACM1", ""),
        (["/dev/ttyACM1", "/dev/ttyUSB0"], "/dev/ttyUSB0", "/dev/ttyUSB0"),
        (["/dev/ttyACM1"], "/dev/ttyUSB0", "/dev/ttyACM1"),
    ],
)
def test_preferred_port(ports, current, expected):
    assert preferred_port(ports, current) == expected


def test_refresh_active():
    app = Mock()
    app.demo = False
    app.manager.worker_finished = False
    app.manager.usb_cleanup_pending = False
    app.manager.connection_block_reason = "Worker anterior todavía activo"
    app.manager.client.closed.is_set.return_value = False
    MainWindow.refresh(app)
    app.manager.ports.assert_not_called()
    app.port.set.assert_not_called()
    app.manager.connect.assert_not_called()


@pytest.mark.parametrize(
    "prefs,expected",
    [
        ({}, "dark"),
        ({(CINNAMON, "gtk-theme"): "Materia-dark-compact"}, "dark"),
        ({(CINNAMON, "gtk-theme"): "Mint-Y-Light"}, "light"),
        ({(CINNAMON, "gtk-theme"): "Unrecognized"}, "dark"),
        (
            {
                (GNOME, "color-scheme"): "prefer-light",
                (CINNAMON, "gtk-theme"): "Mint-Y-Dark",
            },
            "dark",
        ),
        (
            {
                (CINNAMON, "color-scheme"): "prefer-dark",
                (GNOME, "color-scheme"): "prefer-light",
            },
            "dark",
        ),
    ],
)
def test_theme_detection(prefs, expected):
    assert detect(lambda *key: prefs.get(key, ""), "X-Cinnamon") == expected


@pytest.mark.parametrize(
    "exc",
    [
        FileNotFoundError(),
        subprocess.TimeoutExpired("gsettings", 0.6),
        subprocess.CalledProcessError(1, "gsettings"),
    ],
)
def test_gsettings_failure(exc):
    with patch.object(desktop.subprocess, "run", side_effect=exc) as run:
        assert setting(CINNAMON, "gtk-theme") == ""
        assert 0 < run.call_args.kwargs["timeout"] <= 1
        assert run.call_args.args[0] == ["gsettings", "get", CINNAMON, "gtk-theme"]


def test_theme_monitor_lifecycle():
    root = Mock()
    show = Mock()
    monitor = ThemeMonitor(root, show)
    with patch.object(desktop, "Thread") as thread:
        monitor.select("light")
        thread.assert_not_called()
        monitor.select("system")
        thread.return_value.start.assert_called_once()
        stop = monitor.stop_event
        old_poll = root.after.call_args.args[1]
        monitor.select("dark")
        assert stop.is_set()
        root.after_cancel.assert_called_once()
        old_poll()
        assert monitor.timer is None and monitor.current == "dark"
    assert PALETTES["dark"].panel == "#2D2D2D"
    assert PALETTES["light"].pad == "#D7DADD"
    assert PALETTES["light"].accent == PALETTES["dark"].accent == "#00BFA5"


@pytest.fixture
def config(tmp_path, monkeypatch):
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    return tmp_path / "mac3-controller" / "settings.json"


def test_first_run_and_roundtrip(config):
    assert config_path() == config and Preferences.load() == Preferences("ES", "system")
    assert not config.exists()
    p = Preferences("US", "light")
    p.save()
    assert Preferences.load() == p
    assert json.loads(config.read_text()) == {
        "version": 1,
        "layout": "US",
        "mode": "light",
    }


@pytest.mark.parametrize(
    "invalid",
    [
        "{",
        "null",
        "[]",
        '{"version":2,"layout":"US"}',
        '{"version":1,"mode":[],"layout":"xx"}',
    ],
)
def test_bad_file(config, invalid):
    config.parent.mkdir()
    config.write_text(invalid)
    assert Preferences.load() == Preferences()


def test_atomic_replace(config):
    Preferences().save()
    with (
        patch(
            "mac3_controller.preferences.os.replace", side_effect=PermissionError
        ) as replace,
        pytest.raises(PermissionError),
    ):
        Preferences("US", "dark").save()
    temp, dest = replace.call_args.args
    assert temp.parent == config.parent and dest == config
    assert not temp.exists() and Preferences.load() == Preferences()


def test_default_config(monkeypatch, tmp_path):
    monkeypatch.delenv("XDG_CONFIG_HOME", raising=False)
    monkeypatch.setenv("HOME", str(tmp_path))
    assert config_path() == tmp_path / ".config" / "mac3-controller" / "settings.json"
