from unittest.mock import Mock
import pytest
from mac3_controller import managed_usb_combined as combined
from mac3_controller.profile import Mac3Profile
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY
from mac3_controller.core import mouse_protocol as mp
from test_identity_manager import device, WireDevice, TOKEN

class SyntheticOther(Mac3Profile):
    machine_id="test_other"

@pytest.fixture
def prepare(monkeypatch):
    state=[]
    def create(fault=None, *, registry=None, hook=None, manager_type=combined.AutomaticIdentityCombinedManager,
               serial=None, engine_error=None):
        d=device() if serial is None else device(serial)
        m=manager_type()
        if hook is None:w=WireDevice(fault)
        else:
            class HookedWire(WireDevice):
                def write(self,data):
                    hook(m,data)
                    return super().write(data)
            w=HookedWire(fault)
        engine=Mock(side_effect=engine_error)
        discovery=Mock(return_value=(d,))
        selector=Mock(return_value=d)
        session=Mock()
        if registry is not None:
            monkeypatch.setattr(combined,"DEFAULT_REGISTRY",registry)
        for k,v in dict(discover_usb=discovery,select_usb=selector,USBSession=session,
                        LibUSBTransport=Mock(return_value=w),InputEngine=engine).items():
            monkeypatch.setattr(combined,k,v)
        state.append((m,w))
        return m,w,d,engine,session
    yield create
    for m,w in state:
        if m.client is not None:
            w.unblock.set()
            m.client.stop();m.client.thread.join(8)
            assert not m.client.thread.is_alive()
            assert w.closed==1

def test_auto_mac3_published_after_activation(prepare):
    m,w,d,engine,_=prepare()
    placeholder=m.profile
    def make(c,profile,*args,**kw):
        assert m.profile is placeholder
        assert m.inputs is None
        assert c.mouse_snapshot()[0]
        assert type(profile) is Mac3Profile and profile is not placeholder
        return object()
    engine.side_effect=make
    m.connect_usb_device(d,Mock())
    assert m.opened==1 and m.profile is engine.call_args.args[1] and m.inputs is not None
    assert w.writes[:2]==[b"H ?\n",mp.probe()]
    assert w.writes[2].startswith(b"H I ")
    assert w.writes[3:]==[b"H B\n",mp.activate(TOKEN)]

def test_synthetic_profile_selection_not_placeholder(prepare):
    # Test-only registry, NOT a qualified esp32ami implementation.
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
        ProfileEntry("test_other","Other",SyntheticOther,"esp32ami")))
    m,w,d,engine,_=prepare("project",registry=reg)
    assert type(m.profile) is Mac3Profile
    m.connect_usb_device(d,Mock())
    assert type(m.profile) is SyntheticOther
    assert engine.call_args.args[1] is m.profile
    assert m.opened==1 and tuple(DEFAULT_REGISTRY.entries)==("mac3",)

@pytest.mark.parametrize("fault",["project","nonce","duplicate","remote-error","partial-write","crlf"])
def test_failed_identity_not_published(prepare,fault):
    m,w,d,engine,_=prepare(fault)
    placeholder=m.profile
    with pytest.raises((ValueError,RuntimeError)):
        m.connect_usb_device(d,Mock())
    assert m.profile is placeholder and m.opened==0 and m.inputs is None and m.failed
    engine.assert_not_called()
    assert b"H B\n" not in w.writes
    assert not any(x.startswith(b"H A ") for x in w.writes)

def test_boot_change_not_published(prepare):
    m,w,d,engine,_=prepare("boot")
    placeholder=m.profile
    with pytest.raises((ValueError,RuntimeError)):
        m.connect_usb_device(d,Mock())
    assert m.profile is placeholder and m.opened==0 and m.inputs is None
    engine.assert_not_called()
    assert b"H B\n" in w.writes
    assert not any(x.startswith(b"H A ") for x in w.writes)

@pytest.mark.parametrize("when",["identity","begin"])
def test_profile_change_blocks_publication(prepare,when):
    def hook(m,data):
        if (when=="identity" and data.startswith(b"H I ")) or (when=="begin" and data==b"H B\n"):
            m._profile=Mac3Profile()
    m,w,d,engine,_=prepare(hook=hook)
    with pytest.raises((ValueError,RuntimeError)):
        m.connect_usb_device(d,Mock())
    assert m.opened==0 and m.inputs is None and m.failed
    engine.assert_not_called()
    if when=="identity":assert b"H B\n" not in w.writes

def test_engine_failure_does_not_publish_profile(prepare):
    m,w,d,engine,_=prepare(engine_error=RuntimeError("test engine failure"))
    placeholder=m.profile
    with pytest.raises(RuntimeError,match="test engine failure"):
        m.connect_usb_device(d,Mock())
    assert m.profile is placeholder and m.opened==0 and m.inputs is None and m.failed
    engine.assert_called_once()

def test_explicit_mode_preserved(prepare):
    m,w,d,engine,_=prepare(manager_type=combined.IdentityCombinedManager)
    placeholder=m.profile
    m.connect_usb_device(d,Mock())
    assert m.profile is placeholder and engine.call_args.args[1] is placeholder
    assert m.opened==1

def test_invalid_usb_no_acquisition(prepare):
    m,w,d,engine,session=prepare(serial="")
    with pytest.raises(RuntimeError,match="Dispositivo USB incorrecto"):
        m.connect_usb_device(d,Mock())
    session.assert_not_called()
    assert m.client is None and m.opened==0 and m.generation==0
    engine.assert_not_called()

def test_no_gui_default_change():
    assert not combined.CombinedManager.automatic_profile
    assert not combined.IdentityCombinedManager.automatic_profile
    assert combined.AutomaticIdentityCombinedManager.automatic_profile
