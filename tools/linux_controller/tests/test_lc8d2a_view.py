from dataclasses import FrozenInstanceError
from types import SimpleNamespace
from threading import Event
from unittest.mock import Mock
import pytest
from mac3_controller import managed_usb_combined as combined
from mac3_controller.session_profile_view import SessionProfileView
from mac3_controller.profile_admission import ResolvedProfile
from mac3_controller.core.models import TransportState as T
from mac3_controller.inputs import InputEngine, OrderedCloseState as C
from mac3_controller.profile import Mac3Profile
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY
from test_lc8c3_manager import prepare, SyntheticOther

@pytest.fixture
def model():
    m=combined.AutomaticIdentityCombinedManager()
    p=Mac3Profile()
    c=SimpleNamespace(generation=7,state=T.CONNECTED,closed=Event())
    e=SimpleNamespace(client=c,profile=p,stopped=False,ordered_close_state=C.IDLE,enabled=True)
    b=ResolvedProfile(Mock(),7,DEFAULT_REGISTRY.entry("mac3"),p,frozenset({4}))
    v=SessionProfileView(b,c,e)
    m.generation=7;m.client=c;m.inputs=e;m._profile=p;m._published_profile_view=v
    return m,v,c,e

def test_unbound_placeholder():
    for cls in (combined.AutomaticIdentityCombinedManager,combined.IdentityCombinedManager,combined.CombinedManager):
        m=cls()
        assert m.profile.machine_id=="mac3" and m.active_profile_view is None

def test_same_publication_and_frozen(model):
    m,v,c,e=model
    assert m.active_profile_view is v and m.active_profile_view is v
    assert v.profile is e.profile and v.generation==7
    with pytest.raises(FrozenInstanceError):
        v.engine=None

@pytest.mark.parametrize("reason",["generation","client","engine","manager_profile","engine_profile","engine_client",
                                    "client_generation","closed","error","stopped","draining","end_pending","failed","explicit"])
def test_stale_projection_retires_permanently(model,reason):
    m,v,c,e=model
    target,key,value={
        "generation":(m,"generation",8),
        "client":(m,"client",object()),
        "engine":(m,"inputs",object()),
        "manager_profile":(m,"_profile",Mac3Profile()),
        "engine_profile":(e,"profile",Mac3Profile()),
        "engine_client":(e,"client",object()),
        "client_generation":(c,"generation",8),
        "error":(c,"state",T.ERROR),
        "stopped":(e,"stopped",True),
        "draining":(e,"ordered_close_state",C.DRAINING),
        "end_pending":(e,"ordered_close_state",C.END_PENDING),
        "failed":(m,"failed",True),
        "explicit":(m,"automatic_profile",False),
        "closed":(None,None,None),
    }[reason]
    if reason=="closed":
        c.closed.set()
    else:
        previous=getattr(target,key)
        setattr(target,key,value)
    assert m.active_profile_view is None
    if reason=="closed":
        c.closed.clear()
    else:
        setattr(target,key,previous)
    assert m.active_profile_view is None

def test_temporary_input_suspension_not_profile_retirement(model):
    m,v,c,e=model
    e.enabled=False
    assert m.active_profile_view is v
    e.enabled=True
    assert m.active_profile_view is v

def test_reconnect_same_machine_new_identity(model):
    m,old,c,e=model
    c.closed.set()
    assert m.active_profile_view is None
    newc=SimpleNamespace(generation=8,state=T.CONNECTED,closed=Event())
    newp=Mac3Profile()
    newe=SimpleNamespace(client=newc,profile=newp,stopped=False,ordered_close_state=C.IDLE)
    newb=ResolvedProfile(Mock(),8,old.binding.entry,newp,old.binding.usages)
    new=SessionProfileView(newb,newc,newe)
    m.client=newc;m.inputs=newe;m._profile=newp;m.generation=8;m._published_profile_view=new
    assert m.active_profile_view is new and new is not old and not old.current(m)

@pytest.mark.parametrize("other",[False,True])
def test_real_worker_publication(prepare,other):
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
        ProfileEntry("test_other","Other",SyntheticOther,"esp32ami"))) if other else None
    m,w,d,engine,_=prepare("project" if other else None,registry=reg)
    def create(c,p,*args,**kw):
        assert m.active_profile_view is None
        return InputEngine(c,p,*args,**kw)
    engine.side_effect=create
    m.connect_usb_device(d,Mock())
    v=m.active_profile_view
    assert v is not None and v.profile is m.profile is m.inputs.profile
    assert v.generation==m.generation==m.client.generation
    assert v.binding.entry.machine_id==("test_other" if other else "mac3")
    assert m.active_profile_view is v
    m.disconnect()
    assert m.active_profile_view is None

def test_failed_identity_no_view(prepare):
    m,w,d,engine,_=prepare("project")
    with pytest.raises((ValueError,RuntimeError)):
        m.connect_usb_device(d,Mock())
    assert m.active_profile_view is None

def test_explicit_worker_no_view(prepare):
    m,w,d,engine,_=prepare(manager_type=combined.IdentityCombinedManager)
    engine.side_effect=InputEngine
    m.connect_usb_device(d,Mock())
    assert m.inputs is not None and m.active_profile_view is None
