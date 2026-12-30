from types import SimpleNamespace
from unittest.mock import Mock

from PIL import Image

from mac3_controller.screen import ScreenCapture
from mac3_controller.simulator import dump
from mac3_controller.ui import MainWindow, ScreenViewer


def test_local_shortcut():
    app = Mock()
    for active, inside in ((False, True), (True, False), (False, False), (True, True)):
        app.root.focus_displayof.return_value = active
        app.pad.inside.return_value = inside
        MainWindow.shortcut(app, None)
    app.capture.assert_called_once_with()


def test_png(tmp_path, monkeypatch):
    path = tmp_path / "capture.png"
    monkeypatch.setattr(
        "mac3_controller.ui.filedialog.asksaveasfilename", lambda **kw: str(path)
    )
    viewer = SimpleNamespace(
        draw=Mock(), app=SimpleNamespace(call=lambda fn, *args: fn(*args))
    )
    frame = ScreenCapture().decode(dump(49, 13, 2))
    ScreenViewer.show(viewer, frame)
    ScreenViewer.save(viewer)
    with Image.open(path) as image:
        assert image.size == (49, 26)
        assert image.tobytes() == frame.pixels


def test_close_processes_last_release_warning(capsys):
    """El worker termina justo después de consultar los resultados de entrada."""
    from queue import SimpleQueue
    from threading import Event
    from time import monotonic

    app = Mock()
    app.events = SimpleQueue()
    app.ticket = app.pad.pointer = None
    app.closing = monotonic() + 15
    app.call = lambda fn: fn()
    m = app.manager
    m.client.closed = Event()
    m.worker_finished = False
    m.usb_cleanup_pending = False
    m.connection_block_reason = "Worker anterior todavía activo"
    m.warnings = []

    def poll():
        if m.client.closed.is_set():
            m.warnings.append("Shift incierto")
        else:
            m.client.closed.set()
            m.worker_finished = True
            m.connection_block_reason = None

    m.poll.side_effect = poll
    MainWindow.tick(app)
    app.root.destroy.assert_not_called()
    MainWindow.tick(app)
    app.root.destroy.assert_called_once()
    assert "Shift incierto" in capsys.readouterr().err
