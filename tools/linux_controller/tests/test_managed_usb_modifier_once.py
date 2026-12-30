from types import SimpleNamespace
import pytest
from mac3_controller.managed_usb_keyboard import Panel
from mac3_controller.profile import Mac3Profile

class Producer:
    def __init__(self):
        self.leases={}
        self.calls=[]
        self.edges=[]
        self.fail_release=None
    def canonical(self,name): return name
    def hold(self,name,owner):
        self.calls.append(('down',name,owner))
        owners=self.leases.setdefault(name,set())
        if not owners:self.edges.append(('D',name))
        changed=(name,owner) not in owners
        owners.add((name,owner))
        return changed
    def release(self,name,owner):
        self.calls.append(('up',name,owner))
        if self.fail_release==name:return False
        owners=self.leases.get(name)
        if not owners or (name,owner) not in owners:return False
        owners.remove((name,owner))
        if not owners:
            self.leases.pop(name)
            self.edges.append(('U',name))
        return True
    def toggle(self,name):
        if (name,'sticky') in self.leases.get(name,()):
            self.release(name,'sticky')
            return False
        self.hold(name,'sticky')
        return True
    def tap(self,name):
        self.hold(name,'tap')
        self.release(name,'tap')

def panel():
    p=object.__new__(Panel)
    k=Producer()
    p.profile=Mac3Profile()
    p.app=SimpleNamespace(manager=SimpleNamespace(inputs=SimpleNamespace(keyboard=k,ordered_keyboard=True)),call=lambda fn,*a:fn(*a))
    p.hit=lambda event:event
    p.paint=lambda name:None
    p.config=lambda **kw:None
    p.pressed=p.held=p._pressed_keyboard=p._held_keyboard=p._left_lease=None
    return p,k

def click(p,name):
    p.press(name)
    p.click(name)

@pytest.mark.parametrize('shift',['Shift','RShift'])
def test_one_shot_left(shift):
    p,k=panel()
    click(p,shift)
    p.press('A')
    assert (shift,'sticky') in k.leases[shift]
    assert k.edges==[('D',shift),('D','A')]
    p.click(None)
    click(p,'B')
    assert k.edges==[('D',shift),('D','A'),('U','A'),('U',shift),('D','B'),('U','B')]
    assert not k.leases

def test_both_shift_owners_consumed_after_key():
    p,k=panel()
    click(p,'Shift');click(p,'RShift');click(p,'A')
    assert k.edges[-3:]==[('U','A'),('U','Shift'),('U','RShift')]
    assert not k.leases

def test_caps_persists_but_modifiers_are_consumed():
    p,k=panel()
    click(p,'Caps');click(p,'Control');click(p,'Shift');click(p,'A')
    assert set(k.leases)=={'Caps'}
    click(p,'B')
    assert set(k.leases)=={'Caps'}

def test_right_button_shift_owner_preserved():
    p,k=panel()
    click(p,'Shift')
    p.hold('Shift')
    click(p,'A')
    assert k.leases['Shift']=={('Shift','pad')}
    assert ('U','Shift') not in k.edges
    p.release(None)
    assert k.edges[-1]==('U','Shift')

def test_right_button_ordinary_key_consumes_after_release():
    p,k=panel()
    click(p,'Shift')
    p.hold('A')
    assert 'Shift' in k.leases
    p.release(None)
    assert k.edges==[('D','Shift'),('D','A'),('U','A'),('U','Shift')]

def test_rearmed_shift_not_consumed_by_old_right_gesture():
    p,k=panel()
    click(p,'Shift');p.hold('A')
    click(p,'Shift');click(p,'Shift')
    p.release(None)
    assert k.leases['Shift']=={('Shift','sticky')}
    click(p,'B')
    assert not k.leases

def test_cancelled_gesture_does_not_consume_new_producer():
    p,k=panel()
    click(p,'Shift');p.press('A');p.cancel_gestures()
    new=Producer();new.hold('Shift','sticky')
    p.app.manager.inputs.keyboard=new
    p.click('A')
    assert new.leases['Shift']=={('Shift','sticky')}

def test_rejected_release_keeps_shift_armed():
    p,k=panel()
    click(p,'Shift');p.press('A')
    k.fail_release='A'
    p.click('A')
    assert 'Shift' in k.leases

def test_already_held_key_does_not_consume_shift():
    p,k=panel()
    k.hold('A','other')
    click(p,'Shift');click(p,'A')
    assert ( 'Shift','sticky') in k.leases['Shift']
    assert ('A','other') in k.leases['A']

def test_modifier_click_does_not_consume_shift():
    p,k=panel()
    click(p,'Shift');click(p,'Option')
    assert {'Shift','Option'}==set(k.leases)
    click(p,'A')
    assert not k.leases

@pytest.mark.parametrize('modifier',['Control','RControl','Option','ROption','Command','RCommand'])
def test_nonshift_one_shot(modifier):
    p,k=panel()
    click(p,modifier)
    p.press('A')
    assert (modifier,'sticky') in k.leases[modifier]
    p.click('A')
    click(p,'B')
    assert k.edges==[('D',modifier),('D','A'),('U','A'),('U',modifier),('D','B'),('U','B')]
    assert not k.leases

@pytest.mark.parametrize('modifier',['Control','RControl','Option','ROption','Command','RCommand'])
def test_nonshift_held_owner_preserved(modifier):
    p,k=panel()
    click(p,modifier)
    p.hold(modifier)
    click(p,'A')
    assert k.leases[modifier]=={(modifier,'pad')}
    assert ('U',modifier) not in k.edges
    p.release(None)
    assert k.edges[-1]==('U',modifier)

def test_mixed_chord_and_caps():
    p,k=panel()
    for mod in ('Caps','Control','Option','Command','Shift'):
        click(p,mod)
    click(p,'A')
    assert set(k.leases)=={'Caps'}
    assert k.edges[-5:]==[('U','A'),('U','Shift'),('U','Control'),('U','Option'),('U','Command')]
    click(p,'B')
    assert set(k.leases)=={'Caps'}
