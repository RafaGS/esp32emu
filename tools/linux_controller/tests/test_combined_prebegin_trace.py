from collections import deque
from threading import get_ident
import pytest
from mac3_controller.managed_mouse_input import CombinedTrace
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig,OperationState as S
from mac3_controller.core.hid_protocol import HIDOperation as H,HIDToken
from mac3_controller.core.managed_console_receiver import CommonQuery as Q
from mac3_controller.core import mouse_protocol as mp

TOKEN=HIDToken(0x1234,1)
INFO=b'EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 12\n'
SEQ=(b'H ?\n',mp.probe(),b'H B\n',mp.activate(TOKEN))

class Wire:
    def __init__(self,fault=None):
        self.fault=fault;self.writes=[];self.pending=deque()
        self.owner=None;self.closes=0
    def open(self):self.owner=get_ident()
    def close(self):
        assert self.owner==get_ident()
        self.closes+=1
    def read(self,n):
        return self.pending.popleft() if self.pending else b''
    def write(self,data):
        self.writes.append(data)
        if data==b'i\n':
            if self.fault=='partial':return 1
            if self.fault=='exception':raise OSError('write error')
            r=INFO if self.fault!='malformed' else b'BOGUS\n'
        elif data==SEQ[0]:r=b'EMUHID VERSION 1 MANAGED\n'
        elif data==SEQ[1]:r=b'EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n'
        elif data==SEQ[2]:r=b'EMUHID SESSION '+TOKEN.wire.encode()+b'\n'
        elif data==SEQ[3]:r=b'EMUMOUSE ACTIVE '+TOKEN.wire.encode()+b'\n'
        elif data.startswith(b'H E '):r=b'EMUHID OK\n'
        elif data==b's\n':r=b'EMUSCREEN ERROR presenter busy\n'
        else:raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)

def make(opt=True,fault=None,capture=False):
    w=Wire(fault);logs=[]
    return CombinedTrace(w,{4},logs.append,allow_capture=capture,allow_prebegin_info=opt),w,logs

def test_default_wire_unchanged():
    t,w,_=make(opt=False)
    for x in SEQ[:2]:t.write(x)
    with pytest.raises(RuntimeError):t.write(b'i\n')
    for x in SEQ[2:]:t.write(x)
    assert w.writes==list(SEQ)

def test_info_only_between_probe_and_begin():
    t,w,logs=make()
    with pytest.raises(RuntimeError):t.write(b'i\n')
    t.write(SEQ[0])
    with pytest.raises(RuntimeError):t.write(b'i\n')
    t.write(SEQ[1])
    with pytest.raises(RuntimeError):t.write(SEQ[2])
    t.write(b'i\n')
    assert t.stage==2 and t.prebegin_info_sent
    with pytest.raises(RuntimeError):t.write(b'i\n')
    for x in SEQ[2:]:t.write(x)
    assert t.stage==4 and t.phase=='active'
    assert w.writes==[SEQ[0],SEQ[1],b'i\n',SEQ[2],SEQ[3]]

@pytest.mark.parametrize('bad',[b's\n',b'L\n',b'r\n',b'i \n',b'i\r\n',b'H D 1 04\n'])
def test_reject_other_commands_prebegin(bad):
    t,w,_=make()
    for x in SEQ[:2]:t.write(x)
    with pytest.raises(RuntimeError):t.write(bad)
    assert w.writes==list(SEQ[:2])

@pytest.mark.parametrize('fault',['partial','exception'])
def test_uncertain_info_write_terminal(fault):
    t,w,_=make(fault=fault)
    for x in SEQ[:2]:t.write(x)
    with pytest.raises((RuntimeError,OSError)):t.write(b'i\n')
    for x in (b'i\n',SEQ[2]):
        with pytest.raises(RuntimeError):t.write(x)
    assert w.writes==[SEQ[0],SEQ[1],b'i\n']

def test_capture_rotation_unchanged():
    t,w,_=make(capture=True)
    for x in (*SEQ[:2],b'i\n',*SEQ[2:]):t.write(x)
    end=b'H E '+TOKEN.wire.encode()+b'\n'
    t.write(end)
    t.write(b's\n')
    t.write(SEQ[2])
    # Existing rotation still requires a newer session ID.
    with pytest.raises(RuntimeError):t.write(SEQ[3])

def ack(t):
    assert t.done.wait(5)
    assert t.result.state is S.ACKNOWLEDGED,t.result
    return t

@pytest.mark.parametrize('fault',[None,'malformed','partial'])
def test_worker_and_trace(fault):
    t,w,logs=make(fault=fault,capture=True)
    c=SerialClient(t,TransportConfig(921600,False,False,
        read_timeout_s=.02,inter_command_delay_s=.002),
        managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
        managed_mouse=True,combined_capture=True,combined_prebegin_info=True)
    c.start()
    try:
        assert c.ready.wait(2)
        ack(c.submit_hid(H.CAPABILITIES))
        q=c.submit_common(Q.INFO)
        assert q.done.wait(5)
        if fault is None:
            assert q.result.state is S.ACKNOWLEDGED
            assert q.common_response.machine=='Mac'
            assert c.mouse_snapshot()[0] is False
            ack(c.submit_hid(H.BEGIN))
            assert w.writes==[SEQ[0],SEQ[1],b'i\n',SEQ[2],SEQ[3]]
            assert 'PREBEGIN_INFO_WIRE_BYTES='+str(len(INFO)) in logs
            assert not any('EMUINFO' in line for line in logs)
        else:
            assert q.result.state is S.FAILED
            assert c.closed.wait(4)
            assert SEQ[2] not in w.writes
    finally:
        c.stop();c.thread.join(6)
        assert not c.thread.is_alive() and w.closes==1

@pytest.mark.parametrize('value',[None,1,'yes'])
def test_requires_boolean_opt_in(value):
    with pytest.raises(TypeError):CombinedTrace(Wire(),{4},allow_prebegin_info=value)
