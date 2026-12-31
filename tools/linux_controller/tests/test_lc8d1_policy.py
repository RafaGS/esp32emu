from types import MappingProxyType, SimpleNamespace
import pytest
from mac3_controller.profile import Mac3Profile
from mac3_controller.layouts import rows
from mac3_controller.core.hid_keyboard import LOGICAL_USAGES
from mac3_controller.managed_usb_keyboard import ALLOWED, Panel, qualified_positions

class IndependentProfile:
    machine_id="test_independent"
    supported_keyboard_layouts=("US","ES")
    layout=(("A","F1"),("Shift",))
    keys=MappingProxyType({"A":1,"F1":2,"Shift":3})
    modifiers=MappingProxyType({"Shift":"Shift"})
    locks=frozenset()
    managed_one_shot_modifiers=("Shift",)
    managed_latched_locks=frozenset()
    def keyboard_rows(self,layout):
        return self.layout if layout=="US" else (("F1",),("Shift","A"))
    def managed_positions(self):
        return frozenset({"A","Shift"})

def names(grid):
    return tuple(tuple(k.name for k in row) for row in grid)

def test_mac3_policy_preserves_previous_exact_qualification():
    p=Mac3Profile()
    expected=frozenset(name for name,use in LOGICAL_USAGES.items()
        if p.modifiers.get(name,name) in p.keys and (0x04<=use<=0x64 or use==0x67 or 0xE0<=use<=0xE7))
    assert qualified_positions(p)==ALLOWED==expected
    assert p.managed_latched_locks==frozenset({"Caps"})
    assert p.managed_one_shot_modifiers==("Shift","RShift","Control","RControl","Option","ROption","Command","RCommand")

def test_mac3_geometry_preserved():
    p=Mac3Profile()
    expected=[list(row) for row in p.layout]
    expected[2].remove("\\")
    expected[3].insert(expected[3].index("Return"),"\\")
    expected[4].insert(1,"ISO")
    assert names(rows(p,"US"))==p.layout
    assert names(rows(p,"ES"))==tuple(tuple(row) for row in expected)

def test_independent_geometry_and_policy():
    p=IndependentProfile()
    assert names(rows(p,"US"))==(("A","F1"),("Shift",))
    assert names(rows(p,"ES"))==(("F1",),("Shift","A"))
    assert qualified_positions(p)==frozenset({"A","Shift"})

@pytest.mark.parametrize("layout",["XX","",None])
def test_unsupported_layout_rejected(layout):
    with pytest.raises(ValueError):
        rows(IndependentProfile(),layout)

@pytest.mark.parametrize("policy",[{"A"},frozenset({"missing"}),frozenset({"B"}),frozenset({1})])
def test_invalid_qualification_rejected(policy):
    p=IndependentProfile()
    p.managed_positions=lambda:policy
    with pytest.raises(ValueError):
        qualified_positions(p)

def test_no_implicit_mac3_policy():
    with pytest.raises(ValueError):
        qualified_positions(SimpleNamespace(keys={"A":1},modifiers={}))

def test_panel_uses_active_profile_policy():
    panel=Panel.__new__(Panel)
    panel.profile=IndependentProfile()
    panel.app=SimpleNamespace(enabled=True,manager=SimpleNamespace(inputs=SimpleNamespace(ordered_keyboard=True)))
    assert panel.allowed("A") and panel.allowed("Shift")
    assert not panel.allowed("F1") and not panel.allowed("B")
    panel.app.enabled=False
    assert not panel.allowed("A")

def test_one_shot_policy_only_profile_modifiers():
    panel=Panel.__new__(Panel)
    panel.profile=IndependentProfile()
    producer=SimpleNamespace(canonical=lambda name:name,leases={"Shift":{("Shift","sticky")}})
    panel._modifier_versions={"Shift":3}
    assert panel._sticky_modifier_snapshot(producer,"A")==(("Shift",3),)
    assert panel._sticky_modifier_snapshot(producer,"Shift")==()
