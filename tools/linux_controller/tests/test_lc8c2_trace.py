from dataclasses import replace
from unittest.mock import Mock
import pytest
from mac3_controller.managed_mouse_input import CombinedTrace
from mac3_controller.profile_admission import ProfileAdmission
from mac3_controller.profile_registry import DEFAULT_REGISTRY
from mac3_controller.core.firmware_identity import FirmwareIdentity, query
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig
from mac3_controller.core import mouse_protocol as mp
from test_identity_manager import WireDevice,TOKEN

class Wire(WireDevice):
    def write(self,data):
        if data.startswith((b"H D ",b"H U ")):
            self.writes.append(data)
            return len(data)
        return super().write(data)

def drain(trace):
    for _ in range(20):
        if not trace.read(256):return
    raise AssertionError("not drained")

@pytest.fixture
def ready():
    w=Wire()
    trace=CombinedTrace(w,(),lambda line:None,allow_capture=True,automatic_generation=17)
    trace.open()
    try:
        for report in (b"H ?\n",mp.probe(),query(1)):
            assert trace.write(report)==len(report)
            drain(trace)
        binding=ProfileAdmission(DEFAULT_REGISTRY,lambda profile:frozenset({4})).resolve(FirmwareIdentity(1,TOKEN.boot_id,"esp32mac3"),17)
        yield w,trace,binding
    finally:
        trace.close()

def test_begin_blocked_until_bound(ready):
    w,tr,b=ready
    with pytest.raises(RuntimeError,match="binding required"):
        tr.write(b"H B\n")
    assert b"H B\n" not in w.writes
    tr.bind_profile(b)
    assert tr.write(b"H B\n")==4
    drain(tr)
    tr.write(mp.activate(TOKEN))
    drain(tr)
    usage=f"H D {TOKEN.wire} 04\n".encode()
    assert tr.write(usage)==len(usage)
    # Even changing the inherited public diagnostic field must not widen
    # the authority of the immutable profile binding.
    tr.usages=frozenset({4,5})
    bad=f"H D {TOKEN.wire} 05\n".encode()
    with pytest.raises(RuntimeError,match="no cualificado"):
        tr.write(bad)
    assert bad not in w.writes

@pytest.mark.parametrize("change",["generation","nonce","boot","project","usage","type"])
def test_wrong_binding_never_authorizes_begin(ready,change):
    w,tr,b=ready
    if change=="generation": bad=replace(b,generation=18)
    elif change=="nonce": bad=replace(b,identity=replace(b.identity,nonce=2))
    elif change=="boot": bad=replace(b,identity=replace(b.identity,boot_id=99))
    elif change=="project": bad=replace(b,identity=replace(b.identity,project="esp32ami"))
    elif change=="usage": bad=replace(b,usages=frozenset({-1}))
    else: bad=Mock()
    with pytest.raises(ValueError,match="binding"):
        tr.bind_profile(bad)
    with pytest.raises(RuntimeError,match="binding required"):
        tr.write(b"H B\n")
    assert b"H B\n" not in w.writes

def test_binding_once_only(ready):
    w,tr,b=ready
    tr.bind_profile(b)
    with pytest.raises(ValueError):
        tr.bind_profile(replace(b,usages=frozenset({5})))
    assert tr.usages==frozenset({4})

def test_activation_boot_checked(ready):
    w,tr,b=ready
    tr.bind_profile(b)
    tr.write(b"H B\n");drain(tr)
    bad=mp.activate(type(TOKEN)(TOKEN.boot_id+1,TOKEN.session_id))
    with pytest.raises(RuntimeError,match="boot"):
        tr.write(bad)
    assert bad not in w.writes

@pytest.mark.parametrize("kwargs",[
    {"automatic_generation":True},
    {"automatic_generation":-1},
    {"automatic_generation":17,"expected_firmware_project":"esp32mac3"},
    {"automatic_generation":17,"allow_prebegin_info":True}
])
def test_bad_trace_configuration(kwargs):
    with pytest.raises(ValueError):
        CombinedTrace(Wire(),(),lambda line:None,**kwargs)

def test_automatic_trace_rejects_initial_usage():
    with pytest.raises(ValueError):
        CombinedTrace(Wire(),{4},lambda line:None,automatic_generation=17)

@pytest.mark.parametrize("other",[None,18])
def test_worker_requires_matching_trace(other):
    w=Wire()
    transport=w if other is None else CombinedTrace(w,(),lambda line:None,automatic_generation=other)
    with pytest.raises(ValueError,match="generation-bound trace"):
        SerialClient(transport,TransportConfig(921600,False,False),17,
            managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
            managed_mouse=True,profile_admission=ProfileAdmission(DEFAULT_REGISTRY,lambda p:frozenset({4})))
