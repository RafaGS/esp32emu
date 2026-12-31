from dataclasses import replace
from threading import get_ident
from unittest.mock import Mock
import pytest
from mac3_controller.profile_admission import ProfileAdmission
from mac3_controller.profile_registry import DEFAULT_REGISTRY, ProfileEntry, ProfileRegistry
from mac3_controller.profile import Mac3Profile
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig, OperationState as S, TransportState
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core import mouse_protocol as mp
from test_identity_manager import WireDevice, TOKEN
from mac3_controller.managed_mouse_input import CombinedTrace

def policy(profile):
    assert isinstance(profile,Mac3Profile)
    return frozenset({4})

class KeyboardOnly(Mac3Profile):
    machine_id="test_keyboard_only"
    capabilities=replace(Mac3Profile.capabilities, mouse_relative=False)

def setup(wire, admission, **kw):
    trace=CombinedTrace(wire,(),lambda line:None,allow_capture=True,automatic_generation=17)
    return SerialClient(trace,TransportConfig(921600,False,False,
        read_timeout_s=.02,inter_command_delay_s=.001),17,
        managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
        managed_mouse=True,combined_capture=True,profile_admission=admission,**kw)

@pytest.fixture
def running():
    clients=[]
    def create(wire,admission):
        c=setup(wire,admission)
        clients.append((c,wire))
        c.start()
        assert c.ready.wait(5) and c.state is TransportState.CONNECTED
        return c
    yield create
    for c,wire in clients:
        wire.unblock.set()
        c.stop();c.thread.join(8)
        assert not c.thread.is_alive()
        assert wire.closed==1

def done(ticket):
    assert ticket.done.wait(7)
    return ticket

def test_gate_and_worker_resolution(running):
    calls=[]
    def check(profile):
        calls.append((get_ident(),profile))
        return policy(profile)
    w=WireDevice()
    c=running(w,ProfileAdmission(DEFAULT_REGISTRY,check))
    assert done(c.submit_hid(H.BEGIN)).result.state is S.REJECTED
    assert b"H B\n" not in w.writes
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.result.state is S.ACKNOWLEDGED,cap.result
    b=cap.profile_binding
    assert b.generation==17 and b.identity==cap.firmware_identity
    assert b.entry is DEFAULT_REGISTRY.entry("mac3")
    assert b.usages==frozenset({4})
    assert calls==[(w.owner,b.profile)]
    assert done(c.submit_hid(H.CAPABILITIES)).result.state is S.REJECTED
    begin=done(c.submit_hid(H.BEGIN))
    assert begin.result.state is S.ACKNOWLEDGED,begin.result
    assert w.writes[:2]==[b"H ?\n",mp.probe()]
    assert w.writes[2].startswith(b"H I ")
    assert w.writes[3:5]==[b"H B\n",mp.activate(TOKEN)]
    assert c.mouse_snapshot()[0]

@pytest.mark.parametrize("fault",["project","nonce","duplicate","remote-error","partial-write","crlf"])
def test_failed_identity_no_begin(running,fault):
    policy_spy=Mock(side_effect=policy)
    w=WireDevice(fault)
    c=running(w,ProfileAdmission(DEFAULT_REGISTRY,policy_spy))
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.result.state is S.FAILED
    assert cap.profile_binding is None and cap.firmware_identity is None
    assert b"H B\n" not in w.writes
    policy_spy.assert_not_called()
    assert done(c.submit_hid(H.BEGIN)).result.state is S.REJECTED

def test_boot_mismatch_no_mouse(running):
    w=WireDevice("boot")
    c=running(w,ProfileAdmission(DEFAULT_REGISTRY,policy))
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.profile_binding is not None
    assert done(c.submit_hid(H.BEGIN)).result.state is S.FAILED
    assert b"H B\n" in w.writes
    assert not any(x.startswith(b"H A ") for x in w.writes)

@pytest.mark.parametrize("value",[frozenset(),frozenset({-1}),frozenset({True}),{4}])
def test_bad_policy_rejected_before_begin(running,value):
    w=WireDevice()
    c=running(w,ProfileAdmission(DEFAULT_REGISTRY,lambda profile:value))
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.result.state is S.FAILED and cap.profile_binding is None
    assert done(c.submit_hid(H.BEGIN)).result.state is S.REJECTED
    assert b"H B\n" not in w.writes

def test_missing_required_mouse_refused(running):
    reg=ProfileRegistry((ProfileEntry("test_keyboard_only","Test",KeyboardOnly,"esp32mac3"),))
    w=WireDevice();spy=Mock(side_effect=policy)
    c=running(w,ProfileAdmission(reg,spy))
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.result.state is S.FAILED and cap.profile_binding is None
    assert b"H B\n" not in w.writes
    spy.assert_not_called()

def test_explicit_mismatch_refused(running):
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
        ProfileEntry("test_keyboard_only","Test",KeyboardOnly,"synthetic_other")))
    w=WireDevice()
    c=running(w,ProfileAdmission(reg,policy,selected_id="test_keyboard_only"))
    cap=done(c.submit_hid(H.CAPABILITIES))
    assert cap.result.state is S.FAILED and cap.profile_binding is None
    assert b"H B\n" not in w.writes

def test_cancel_before_publication(running):
    w=WireDevice("block")
    c=running(w,ProfileAdmission(DEFAULT_REGISTRY,policy))
    cap=c.submit_hid(H.CAPABILITIES)
    assert w.entered.wait(4)
    cap.cancel()
    w.unblock.set()
    assert done(cap).result.state is not S.ACKNOWLEDGED
    assert cap.profile_binding is None and cap.firmware_identity is None
    assert b"H B\n" not in w.writes

def test_mutually_exclusive_modes():
    with pytest.raises(ValueError):
        setup(WireDevice(),ProfileAdmission(DEFAULT_REGISTRY,policy),expected_firmware_project="esp32mac3")
