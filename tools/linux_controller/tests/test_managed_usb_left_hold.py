from types import SimpleNamespace
from mac3_controller.managed_usb_keyboard import Panel
from mac3_controller.profile import Mac3Profile

class Producer:
    def __init__(self):
        self.leases={}
        self.calls=[]
    def canonical(self,name): return name
    def hold(self,name,owner):
        self.calls.append(('down',name,owner))
        self.leases[name]={(name,owner)}
    def release(self,name,owner):
        self.calls.append(('up',name,owner))
        self.leases.pop(name,None)
    def toggle(self,name): self.calls.append(('toggle',name))
    def tap(self,name): self.calls.append(('tap',name))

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

def test_left_press_release_and_no_duplicate_tap():
    p,k=panel()
    p.press('X')
    assert k.calls==[('down','X','panel-left')]
    p.click(None)
    assert k.calls==[('down','X','panel-left'),('up','X','panel-left')]

def test_mac3_caps_click_latches_only_on_matching_release():
    p,k=panel()
    p.press('Caps')
    assert not k.calls
    p.click('Caps')
    p.press('Caps')
    p.click('Caps')
    assert k.calls==[('toggle','Caps'),('toggle','Caps')]

def test_cancelled_gesture_never_releases_new_producer():
    p,old=panel()
    p.press('X')
    p.cancel_gestures()
    new=Producer()
    p.app.manager.inputs.keyboard=new
    p.click('X')
    assert old.calls==[('down','X','panel-left')]
    assert not new.calls
