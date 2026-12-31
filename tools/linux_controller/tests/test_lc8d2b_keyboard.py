from types import SimpleNamespace
from unittest.mock import Mock
import tkinter as tk
import pytest
from mac3_controller.profile import Mac3Profile
from mac3_controller.core.hid_keyboard import LOGICAL_USAGES
from mac3_controller.managed_usb_keyboard import qualified_positions
from mac3_controller.session_keyboard import SessionKeyboardPanel, keyboard_plan
from mac3_controller.keyboard import positions
from mac3_controller.layouts import rows
from test_lc8d1_policy import IndependentProfile

class Other(IndependentProfile):
    keyboard_geometry="rows"

class SingleLayout(Other):
    supported_keyboard_layouts=("US",)

def view(profile,allowed=None):
    k=Mock()
    k.leases={}
    k.canonical.side_effect=lambda name:profile.modifiers.get(name,name)
    def hold(name,owner):
        k.leases.setdefault(k.canonical(name),set()).add((name,owner))
    def release(name,owner):
        owners=k.leases.get(k.canonical(name),set())
        owners.discard((name,owner))
        if not owners:k.leases.pop(k.canonical(name),None)
    k.hold.side_effect=hold;k.release.side_effect=release
    e=SimpleNamespace(keyboard=k,profile=profile,ordered_keyboard=True,stopped=False,
                      layout_ready=Mock(return_value=True))
    usages=frozenset(LOGICAL_USAGES[n] for n in qualified_positions(profile)) if allowed is None else allowed
    return SimpleNamespace(profile=profile,engine=e,binding=SimpleNamespace(usages=usages))

@pytest.fixture
def gui():
    root=tk.Tk();root.withdraw()
    manager=SimpleNamespace(profile=Mac3Profile(),inputs=None,active_profile_view=None)
    app=SimpleNamespace(manager=manager,preferences=SimpleNamespace(layout="ES"),enabled=True,
                        call=lambda fn,*a:fn(*a))
    panel=SessionKeyboardPanel(root,app);panel.winfo_width=lambda:1100
    panel.palette=SimpleNamespace(shadow="#555555",accent="#0099ff",panel="#eeeeee")
    try:
        yield panel,app
    finally:
        root.destroy()

def publish(app,v):
    app.manager.active_profile_view=v
    app.manager.inputs=v.engine if v else None
    if v:app.manager.profile=v.profile

def hit(panel,name):
    x,y,r,b,_=panel.boxes[name]
    return SimpleNamespace(x=(x+r)/2,y=(y+b)/2)

def test_placeholder_never_drawn(gui):
    p,app=gui
    p.draw();p.update_keys();p.click(SimpleNamespace(x=1,y=1))
    assert p.profile is None and not p.boxes and not p.find_all()
    assert not p.allowed("A") and not p.sync_session("ES")

@pytest.mark.parametrize("layout",["US","ES"])
def test_mac3_exact_render_geometry(gui,layout):
    p,app=gui;v=view(Mac3Profile());publish(app,v)
    assert p.sync_session(layout)
    assert p.profile is v.profile and p.active_layout==layout
    expected={k.name:(round(x)+8,y+3,round(r)+4,b-3,k)
              for k,x,y,r,b in positions(rows(v.profile,layout),1088)}
    assert p.boxes==expected and p.find_all()
    assert not p.sync_session(layout)

def test_other_geometry_and_qualification(gui):
    p,app=gui;v=view(Other());publish(app,v);p.sync_session("ES")
    assert set(p.boxes)=={"F1","Shift","A"} and p.active_layout=="ES"
    assert p.allowed("A") and p.allowed("Shift") and not p.allowed("F1")
    assert p.hit(hit(p,"A"))=="A" and p.hit(hit(p,"F1")) is None

def test_policy_is_also_fenced_by_admitted_usages(gui):
    p,app=gui;v=view(Other(),frozenset({LOGICAL_USAGES["A"]}));publish(app,v);p.sync_session("US")
    assert p.allowed("A") and not p.allowed("Shift")

def test_layout_fallback_keeps_preferences(gui):
    p,app=gui;v=view(SingleLayout());publish(app,v);p.sync_session("ES")
    assert p.active_layout=="US" and app.preferences.layout=="ES"

def test_suspend_without_retiring(gui):
    p,app=gui;v=view(Other());publish(app,v);p.sync_session("US")
    app.enabled=False;p.update_keys()
    assert p.profile is v.profile and p.boxes and not p.allowed("A")
    app.enabled=True;p.update_keys();assert p.allowed("A")

@pytest.mark.parametrize("gesture",["left","right","modifier"])
def test_rebind_cancels_stale_gesture(gui,gesture):
    p,app=gui;v1=view(Other());publish(app,v1);p.sync_session("US")
    ev=hit(p,"Shift" if gesture=="modifier" else "A")
    (p.hold if gesture=="right" else p.press)(ev)
    v2=view(Other());publish(app,v2);p.sync_session("US")
    assert p.profile is v2.profile and p.pressed is None and p.held is None
    assert p._left_lease is None and p._modifier_versions=={}
    (p.release if gesture=="right" else p.click)(ev)
    for action in ("hold","release","toggle","tap"):
        getattr(v2.engine.keyboard,action).assert_not_called()

def test_stale_before_sync_blocks_events(gui):
    p,app=gui;v1=view(Other());publish(app,v1);p.sync_session("US")
    ev=hit(p,"A");p.press(ev)
    v2=view(Other());publish(app,v2)
    assert not p.allowed("A") and p.hit(ev) is None
    p.click(ev)
    assert not v2.engine.keyboard.method_calls and not p.boxes and p.profile is None
    p.sync_session("US");assert p.profile is v2.profile

def test_disconnect_blanks_and_clears(gui):
    p,app=gui;v=view(Other());publish(app,v);p.sync_session("US")
    publish(app,None);p.update_keys()
    assert p.profile is None and p.active_layout is None and not p.boxes and not p.find_all()

def test_normal_press_release(gui):
    p,app=gui;v=view(Other());publish(app,v);p.sync_session("US")
    ev=hit(p,"A");p.press(ev);p.click(ev)
    v.engine.keyboard.hold.assert_called_once_with("A","panel-left")
    v.engine.keyboard.release.assert_called_once_with("A","panel-left")
    assert not v.engine.keyboard.leases

def test_layout_change_requires_barrier(gui):
    p,app=gui;v=view(Other());publish(app,v);p.sync_session("US")
    with pytest.raises(ValueError,match="barrera"):
        p.rebuild("ES")
    v.engine.layout_ready.return_value=False
    token=object()
    with pytest.raises(ValueError,match="pendientes"):
        p.apply_layout("ES",token)
    assert p.active_layout=="US"
    v.engine.layout_ready.return_value=True
    p.apply_layout("ES",token)
    assert p.active_layout=="ES"
    v.engine.layout_ready.assert_called_with(token)

@pytest.mark.parametrize("bad",["missing","unknown","duplicate","empty"])
def test_invalid_geometry_is_not_installed(gui,bad):
    p,app=gui;profile=Other()
    if bad=="missing":profile=IndependentProfile()
    elif bad=="unknown":profile.keyboard_geometry="unknown"
    elif bad=="duplicate":profile.keyboard_rows=lambda layout:(("A","A"),)
    else:profile.keyboard_rows=lambda layout:()
    v=view(profile);publish(app,v)
    with pytest.raises(ValueError):
        p.sync_session("US")
    assert p.profile is None and not p.boxes and not p.allowed("A")

def test_unknown_layout_rejected(gui):
    p,app=gui;profile=Other();profile.supported_keyboard_layouts=("XX",)
    publish(app,view(profile))
    with pytest.raises(ValueError,match="compatible"):
        p.sync_session("US")
    assert p.profile is None and not p.boxes
