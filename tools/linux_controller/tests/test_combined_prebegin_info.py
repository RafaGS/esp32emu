from collections import deque
from threading import Event,get_ident
import pytest
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig,OperationState as S
from mac3_controller.core.hid_protocol import HIDOperation as H,HIDToken
from mac3_controller.core.managed_console_receiver import CommonQuery as Q,InfoReply
from mac3_controller.core import mouse_protocol as mp

INFO=b'EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 12\n'
TOKEN=HIDToken(0x1234,1)

class Device:
    def __init__(self,fault):
        self.fault=fault;self.writes=[];self.pending=deque();self.owner=None
        self.closed=0;self.entered=Event();self.unblock=Event();self.block=False
    def open(self): self.owner=get_ident()
    def close(self):
        assert self.owner==get_ident()
        self.closed+=1
    def read(self,n):
        assert self.owner==get_ident()
        if self.block:
            self.entered.set()
            assert self.unblock.wait(4)
            self.block=False
        return self.pending.popleft() if self.pending else b''
    def write(self,data):
        assert self.owner==get_ident()
        self.writes.append(data)
        if data==b'H ?\n': r=b'EMUHID VERSION 1 MANAGED\n'
        elif data==mp.probe(): r=b'EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n'
        elif data==b'i\n':
            if self.fault=='block':self.block=True
            if self.fault=='malformed':r=b'BOGUS\n'
            elif self.fault=='unknown':r=INFO.replace(b'Mac ',b'Other ')
            elif self.fault=='duplicate':
                self.pending.extend((INFO,INFO));return len(data)
            else:r=INFO
        elif data==b'H B\n': r=b'EMUHID SESSION '+TOKEN.wire.encode()+b'\n'
        elif data==mp.activate(TOKEN): r=b'EMUMOUSE ACTIVE '+TOKEN.wire.encode()+b'\n'
        elif data.startswith(b'H E '): r=b'EMUHID OK\n'
        else: raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)

def result(t,expected):
    assert t.done.wait(5)
    assert t.result.state is expected,t.result
    return t

@pytest.fixture
def make():
    clients=[]
    def factory(*,fault=None,opt=True,managed=True):
        d=Device(fault)
        c=SerialClient(d,TransportConfig(921600,False,False,
            read_timeout_s=.02,inter_command_delay_s=.002),
            managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
            managed_mouse=managed,combined_prebegin_info=opt)
        clients.append((c,d));c.start();assert c.ready.wait(2)
        return c,d
    yield factory
    for c,d in clients:
        d.unblock.set();c.stop();c.thread.join(6)
        assert not c.thread.is_alive() and d.closed==1

def negotiate(c):
    result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)

def test_default_unchanged(make):
    c,d=make(opt=False);negotiate(c)
    result(c.submit_common(Q.INFO),S.REJECTED)
    assert d.writes==[b'H ?\n',mp.probe()]
    result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)

def test_opt_in_sequence(make):
    c,d=make()
    result(c.submit_common(Q.INFO),S.REJECTED)
    negotiate(c)
    result(c.submit_hid(H.BEGIN),S.REJECTED)
    t=result(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
    assert isinstance(t.common_response,InfoReply) and t.common_response.machine=='Mac'
    assert t.result.bytes_written==2
    assert c.mouse_snapshot()[0] is False and c.hid_ownership_snapshot() is None
    assert d.writes==[b'H ?\n',mp.probe(),b'i\n']
    result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
    assert d.writes==[b'H ?\n',mp.probe(),b'i\n',b'H B\n',mp.activate(TOKEN)]

@pytest.mark.parametrize('q',[Q.MACHINE_SCREEN,Q.LCD_SCREEN,b'i',None,b'r'])
def test_only_info_allowed(make,q):
    c,d=make();negotiate(c)
    result(c.submit_common(q),S.REJECTED)
    assert d.writes==[b'H ?\n',mp.probe()]
    result(c.submit_common(Q.INFO),S.ACKNOWLEDGED)

def test_single_admission(make):
    c,d=make();negotiate(c)
    result(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
    result(c.submit_common(Q.INFO),S.REJECTED)
    assert d.writes.count(b'i\n')==1

def test_blocked_query_rejects_concurrent_begin_and_queries(make):
    c,d=make(fault='block');negotiate(c)
    t=c.submit_common(Q.INFO);assert d.entered.wait(2)
    result(c.submit_hid(H.BEGIN),S.REJECTED)
    result(c.submit_common(Q.INFO),S.REJECTED)
    result(c.submit_mouse(1,0,0),S.REJECTED)
    assert b'H B\n' not in d.writes
    d.unblock.set();result(t,S.ACKNOWLEDGED)

@pytest.mark.parametrize('fault',['malformed','duplicate'])
def test_bad_stream_closes_without_begin(make,fault):
    c,d=make(fault=fault);negotiate(c)
    result(c.submit_common(Q.INFO),S.FAILED)
    assert c.closed.wait(4)
    result(c.submit_hid(H.BEGIN),S.REJECTED)
    assert b'H B\n' not in d.writes

def test_cancel_closes_without_begin(make):
    c,d=make(fault='block');negotiate(c)
    t=c.submit_common(Q.INFO);assert d.entered.wait(2)
    t.cancel()
    assert t.cancelled.is_set()
    d.unblock.set()
    result(t,S.FAILED);assert c.closed.wait(4)
    assert t.common_response is None
    assert b'H B\n' not in d.writes
    result(c.submit_hid(H.BEGIN),S.REJECTED)

def test_cancel_after_completion_does_not_revoke_framing(make):
    c,d=make();negotiate(c)
    t=result(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
    t.cancel()
    assert not t.cancelled.is_set()
    assert t.common_response.machine=='Mac'
    result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)

def test_unknown_token_is_only_framed_not_authorized(make):
    c,d=make(fault='unknown');negotiate(c)
    t=result(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
    assert t.common_response.machine=='Other'
    assert c.mouse_snapshot()[0] is False
    assert b'H B\n' not in d.writes
    # Worker provides framing only; later admission logic must refuse BEGIN.

@pytest.mark.parametrize('opt',[1,'yes',None])
def test_opt_in_requires_bool(opt):
    with pytest.raises(TypeError):
        SerialClient(Device(None),TransportConfig(921600,False,False),
            managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
            managed_mouse=True,combined_prebegin_info=opt)

def test_requires_combined_mouse():
    with pytest.raises(ValueError):
        SerialClient(Device(None),TransportConfig(921600,False,False),
            managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
            combined_prebegin_info=True)
