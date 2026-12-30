"""Tk integration, always with demo transport and temporary preferences."""

import os
import tkinter as tk
from pathlib import Path
from time import monotonic
from unittest.mock import patch

import pytest

from mac3_controller.preferences import Preferences
from mac3_controller.ui import MainWindow


def until(root, predicate):
    end = monotonic() + 3
    while not predicate() and monotonic() < end:
        root.update()
    assert predicate()


def test_appearance_in_session(tmp_path, monkeypatch):
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    Preferences("ES", "dark").save()
    try:
        root = tk.Tk()
    except tk.TclError as exc:
        pytest.skip(str(exc))
    errors = []
    root.report_callback_exception = lambda *args: errors.append(args)
    with patch("mac3_controller.footer.webbrowser.open") as browser:
        app = MainWindow(root, True)
        try:
            root.update()
            root.focus_force()
            root.update()
            client = app.manager.client
            assert client.ready.wait(1)
            engine = app.manager.inputs
            app.capture()
            until(root, lambda: app.viewer.image is not None and not engine.transaction)
            pixels = app.viewer.image.tobytes()
            assert "ISO" in app.keyboard.boxes

            def snapshot(name):
                folder = os.environ.get("MAC3_DEMO_SCREENSHOTS")
                if not folder:
                    return
                from PIL import ImageGrab

                root.update()
                x, y = root.winfo_rootx(), root.winfo_rooty()
                image = ImageGrab.grab(
                    (x, y, x + root.winfo_width(), y + root.winfo_height()),
                    xdisplay=os.environ["DISPLAY"],
                )
                image.save(Path(folder) / name)

            snapshot("demo-es-dark.png")

            def gesture(key, event):
                x, y, r, b, _ = app.keyboard.boxes[key]
                app.keyboard.event_generate(event, x=(x + r) // 2, y=(y + b) // 2)

            gesture("Shift", "<Motion>")
            gesture("Shift", "<ButtonPress-1>")
            gesture("Shift", "<ButtonRelease-1>")
            assert engine.pending[0][0].done.wait(1)
            before = client.transport.writes
            app.options.mode.set("light")
            app.options.change_mode()
            root.update()
            assert app.manager.client is client and engine.keyboard.leases
            assert (
                client.transport.writes == before
                and pixels == app.viewer.image.tobytes()
            )
            app.options.layout.set("US")
            app.options.change_layout()
            until(root, lambda: not app.switching)
            assert "ISO" not in app.keyboard.boxes and not engine.keyboard.leases
            assert client.transport.writes[-1] == b"K 38 0\n"
            assert Preferences.load() == Preferences("US", "light")
            snapshot("demo-us-light.png")
            gesture("A", "<ButtonPress-3>")
            assert app.keyboard.held == "A" and "A" in engine.keyboard.leases
            assert engine.presses["A"].done.wait(1)
            with patch.object(root, "focus_displayof", return_value=None):
                app.focus()
            assert app.keyboard.held is None and not engine.keyboard.leases
            app.focus()
            assert engine.pending[-1][0].done.wait(1)
            assert client.transport.writes[-2:] == (b"K 00 1\n", b"K 00 0\n")
            gesture("A", "<ButtonRelease-3>")
            assert not engine.keyboard.leases
            root.geometry("920x700")
            root.update()
            assert app.footer.winfo_ismapped()
            browser.assert_not_called()
            app.footer.logo.event_generate("<Button-1>", x=60, y=12)
            browser.assert_called_once_with("https://minibots.wordpress.com")
            assert not errors
        finally:
            app.close()
            root.after(3500, root.quit)
            root.mainloop()
            assert app.manager.client.closed.is_set()


def test_theme_with_capture_in_progress(tmp_path, monkeypatch):
    from threading import Event

    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    Preferences("ES", "light").save()
    try:
        root = tk.Tk()
    except tk.TclError as exc:
        pytest.skip(str(exc))
    app = MainWindow(root, True)
    client = app.manager.client
    gate = Event()
    entered = Event()
    original = client.transport.read

    def read(size=4096):
        if size == 65536:
            entered.set()
            assert gate.wait(3)
        return original(size)

    monkeypatch.setattr(client.transport, "read", read)
    try:
        assert client.ready.wait(1)
        root.update()
        root.focus_force()
        root.update()
        app.capture()
        ticket = app.ticket
        assert entered.wait(1)
        app.options.layout.set("US")
        app.options.change_layout()
        assert app.preferences.layout == "ES"
        app.options.mode.set("dark")
        app.options.change_mode()
        root.update()
        assert app.ticket is ticket and not ticket.cancelled.is_set()
        assert app.manager.client is client
        assert client.transport.writes == (b"s\n",)
        gate.set()
        until(root, lambda: app.viewer.image is not None)
        assert app.viewer.image.size == (320, 200)
    finally:
        gate.set()
        app.close()
        root.after(3500, root.quit)
        root.mainloop()
