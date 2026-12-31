from dataclasses import replace
from types import SimpleNamespace
from unittest.mock import Mock
from threading import Event
import tkinter as tk
import pytest
from mac3_controller import managed_usb_combined as combined
from mac3_controller.automatic_window import AutomaticCombinedWindow, SessionOptions
from mac3_controller.inputs import InputEngine
from mac3_controller.profile import Mac3Profile
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY
from test_lc8c3_manager import prepare, SyntheticOther

class Other(SyntheticOther):
    name="Synthetic independent"
    version="9"
    keyboard_geometry="rows"
    supported_keyboard_layouts=("US",)
    def keyboard_rows(self,layout):
        return (("A","F1"),("Shift",))

@pytest.fixture
def window(prepare):
    windows=[]
    def create(fault=None,other=False):
        reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
            ProfileEntry("test_other","Other",Other,"esp32ami"))) if other else None
        m,w,d,engine,_=prepare("project" if other else fault,registry=reg)
        engine.side_effect=InputEngine
        m.discover_usb_devices=lambda config=None:()
        root=tk.Tk();root.withdraw()
        app=AutomaticCombinedWindow(root,manager_factory=lambda:m)
        app.preferences=replace(app.preferences,layout="ES")
        app.selected_device=d
        app.port_options={"fixture":(d,None)}
        app.port.set("fixture")
        windows.append(app)
        return app,m,w
    yield create
    for app in windows:
        app.monitor.stop()
        for callback in app.root.tk.splitlist(app.root.tk.call("after","info")):
            app.root.after_cancel(callback)
        app.root.destroy()

def frame(machine):
    return SimpleNamespace(machine_id=machine,width=2,height=2,pixels=b"\x00"*12)

def test_idle_window_no_placeholder(window):
    app,m,w=window()
    assert app.session_view is None and not app.enabled
    assert app.keyboard.profile is None and not app.keyboard.boxes
    assert app.options.machine_label.cget("text")=="Sin emulador conectado"
    assert all(str(b.cget("state"))=="disabled" for b in app.options.layout_buttons.values())
    assert not app.capture_controls_enabled and not app.managed_capture_mode
    assert not w.writes

@pytest.mark.parametrize("other",[False,True])
def test_connect_populates_real_session(window,other):
    app,m,w=window(other=other)
    app.connect()
    v=app.session_view
    assert v is m.active_profile_view and v is not None
    assert app.keyboard.profile is v.profile
    assert v.profile.name in app.options.machine_label.cget("text")
    assert app.keyboard.active_layout==("US" if other else "ES")
    assert app.preferences.layout=="ES"
    assert app.enabled and app.managed_capture_mode
    assert str(app.options.layout_buttons["US"].cget("state"))=="normal"
    assert str(app.options.layout_buttons["ES"].cget("state"))==("disabled" if other else "normal")
    if other:assert set(app.keyboard.boxes)=={"A","F1","Shift"}

def test_rejected_identity_keeps_ui_empty(window):
    app,m,w=window(fault="project")
    with pytest.raises((ValueError,RuntimeError)):
        app.connect()
    assert app.session_view is None and not app.enabled
    assert not app.keyboard.boxes and app.viewer.image is None
    assert "Sin emulador" in app.options.machine_label.cget("text")
    assert b"H B\n" not in w.writes

def test_capture_profile_and_retirement(window):
    app,m,w=window();app.connect()
    app.viewer.show(frame("wrong"))
    assert app.viewer.image is None
    app.viewer.show(frame("mac3"))
    assert app.viewer.image is not None
    ticket=Mock()
    app.ticket=ticket;app._managed_capture_owner=m.inputs
    m.disconnect()
    app.poll_capture_view()
    ticket.cancel.assert_called_once()
    assert app.ticket is None and app._managed_capture_owner is None
    assert app.session_view is None and app.viewer.image is None and not app.viewer.canvas.find_all()
    assert not app.keyboard.boxes and not app.enabled
    app.viewer.show(frame("mac3"));assert app.viewer.image is None

def test_layout_barrier_commits_preference(window,monkeypatch):
    app,m,w=window();app.connect()
    v=app.session_view;e=v.engine
    token=object()
    monkeypatch.setattr(e,"begin_layout_change",Mock(return_value=token))
    monkeypatch.setattr(e,"layout_ready",Mock(return_value=True))
    monkeypatch.setattr(e,"finish_layout_change",Mock())
    monkeypatch.setattr(app.options,"save",Mock(side_effect=lambda **changes:setattr(app,"preferences",replace(app.preferences,**changes))))
    app.options.layout.set("US");app.options.change_layout()
    assert app.keyboard.active_layout=="US" and app.preferences.layout=="US"
    e.finish_layout_change.assert_called_once_with(token)
    assert app.options._pending is None and not app.switching

def test_retired_layout_callback_no_effect(window,monkeypatch):
    app,m,w=window();app.connect()
    e=m.inputs;token=object()
    monkeypatch.setattr(e,"begin_layout_change",Mock(return_value=token))
    monkeypatch.setattr(e,"layout_ready",Mock(return_value=False))
    monkeypatch.setattr(e,"finish_layout_change",Mock())
    monkeypatch.setattr(app.options,"after",Mock())
    app.options.layout.set("US");app.options.change_layout()
    pending=app.options._pending
    assert pending is not None and app.switching
    m.disconnect();app.sync_session()
    app.options._finish(pending)
    assert app.options._pending is None and not app.switching
    e.finish_layout_change.assert_not_called()
    assert app.preferences.layout=="ES" and not app.keyboard.boxes

def test_temporary_suspension_retains_widgets(window):
    app,m,w=window();app.connect();v=app.session_view
    app.switching=True;app.sync_session()
    assert not app.enabled and app.session_view is v and app.keyboard.boxes
    assert all(str(b.cget("state"))=="disabled" for b in app.options.layout_buttons.values())
    app.switching=False;app.sync_session()
    assert app.enabled and app.session_view is v
