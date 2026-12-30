from collections import deque
from threading import Event, get_ident
from unittest import TestCase
from unittest.mock import patch
from mac3_controller.core.client import SerialClient
from mac3_controller.managed_mouse_input import CombinedTrace
from mac3_controller.core.models import TransportConfig, OperationState as S
from mac3_controller.core.hid_protocol import HIDOperation as H, HIDToken
from mac3_controller.core.managed_console_receiver import CommonQuery as Q
from mac3_controller.core.firmware_identity import query, FirmwareIdentity
from mac3_controller.core.identity_receiver import IdentityResponseFramer
from mac3_controller.core.hid_receiver import HIDReceiveError
from mac3_controller.core import mouse_protocol as mp

TOKEN=HIDToken(0x1234,1)
REPLY=b'EMUID 1 0000000000000001 0000000000001234 esp32mac3\n'

class Device:
    def __init__(self,fault=None):
        self.fault=fault;self.writes=[];self.pending=deque();self.closed=0;self.begins=0
        self.entered=Event();self.unblock=Event();self.block=False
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
        elif data.startswith(b'H I '):
            nonce=int(data[4:-1],16)
            assert data==query(nonce)
            if self.fault=='partial-write':return len(data)-1
            if self.fault=='block':self.block=True
            if self.fault=='missing':return len(data)
            if self.fault=='remote-error':r=b'EMUID ERROR NOT_READY\n'
            else:
                r=(f'EMUID 1 {nonce if self.fault!="nonce" else nonce^1:016X} '
                   f'{0x1234:016X} {"esp32ami" if self.fault=="project" else "esp32mac3"}\n').encode()
                if self.fault=='duplicate':
                    self.pending.extend((r,r));return len(data)
                if self.fault=='partial-tail':r+=b'EM'
                if self.fault=='crlf':r=r.replace(b'\n',b'\r\n')
                if self.fault=='logs':r=b'I (12) emu: start\r\n'+r+b'W (13) emu: end\n'
        elif data==b'H B\n':
            self.begins+=1
            changed=self.fault=='boot' or (self.fault=='rotation-boot' and self.begins>1)
            token=HIDToken(0x7654 if changed else TOKEN.boot_id,self.begins)
            r=b'EMUHID SESSION '+token.wire.encode()+b'\n'
        elif data==mp.activate(HIDToken(TOKEN.boot_id,self.begins)):
            r=b'EMUMOUSE ACTIVE '+HIDToken(TOKEN.boot_id,self.begins).wire.encode()+b'\n'
        elif data.startswith(b'H E '):r=b'EMUHID OK\n'
        elif data==b'i\n':r=b'EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 12\n'
        else:raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)

class TestIdentityTrace(TestCase):
    def make(self,fault=None,expected='esp32mac3',capture=False):
        d=Device(fault);logs=[]
        t=CombinedTrace(d,{4},logs.append,allow_capture=capture,
                        expected_firmware_project=expected)
        return t,d,logs
    def open(self,**kw):
        t,d,logs=self.make(**kw)
        t.open();self.addCleanup(t.close)
        return t,d,logs
    def probe(self,t):
        for cmd in (b'H ?\n',mp.probe()):
            t.write(cmd)
            self.drain(t)
    def drain(self,t):
        while t.read(4096):pass
    def identity(self,t):
        self.probe(t);t.write(query(1));self.drain(t)
    def test_default_no_identity(self):
        t,d,_=self.open(expected=None)
        self.probe(t)
        with self.assertRaises(RuntimeError):t.write(query(1))
        t.write(b'H B\n');self.drain(t)
        t.write(mp.activate(TOKEN))
        self.assertEqual(d.writes,[b'H ?\n',mp.probe(),b'H B\n',mp.activate(TOKEN)])
    def test_only_canonical_at_stage_two(self):
        t,d,_=self.open()
        with self.assertRaises(RuntimeError):t.write(query(1))
        self.probe(t)
        for invalid in (b'i\n',b'H B\n',b'H I 1\n',b'H I 0000000000000000\n',
                        b'H I 000000000000000a\n',b'H I  0000000000000001\n'):
            with self.subTest(invalid=invalid),self.assertRaises(RuntimeError):
                t.write(invalid)
        self.assertEqual(len(d.writes),2)
        t.write(query(1))
        with self.assertRaises(RuntimeError):t.write(query(2))
        with self.assertRaises(RuntimeError):t.write(b'H B\n')
        self.drain(t);t.write(b'H B\n')
        self.assertEqual(d.writes[-2:],[query(1),b'H B\n'])
    def test_empty_read_required(self):
        t,d,_=self.open()
        self.probe(t);t.write(query(1))
        self.assertTrue(t.read(4096));self.assertTrue(t.read(4096))
        with self.assertRaises(RuntimeError):t.write(b'H B\n')
        self.assertEqual(t.read(4096),b'')
        t.write(b'H B\n')
    def test_identity_logs_and_count(self):
        t,d,logs=self.open(fault='logs')
        self.identity(t)
        self.assertTrue(any(x.startswith('IDENTITY_WIRE_BYTES=') for x in logs))
        self.assertEqual(sum(x.startswith('TX H I ') for x in logs),1)
    def bad(self,fault):
        t,d,_=self.open(fault=fault)
        self.probe(t);t.write(query(1))
        with self.assertRaises((RuntimeError,ValueError)):self.drain(t)
        with self.assertRaises(RuntimeError):t.write(b'H B\n')
        with self.assertRaises(RuntimeError):t.write(query(2))
        self.assertEqual(len(d.writes),3)
    def test_wrong_project(self):self.bad('project')
    def test_wrong_nonce(self):self.bad('nonce')
    def test_duplicate(self):self.bad('duplicate')
    def test_remote_error(self):self.bad('remote-error')
    def test_partial_write(self):
        t,d,_=self.open(fault='partial-write')
        self.probe(t)
        with self.assertRaises(RuntimeError):t.write(query(1))
        with self.assertRaises(RuntimeError):t.write(query(1))
        with self.assertRaises(RuntimeError):t.write(b'H B\n')
        self.assertEqual(len(d.writes),3)
    def test_partial_tail_rejects_begin(self):
        t,d,_=self.open(fault='partial-tail');self.identity(t)
        with self.assertRaises(RuntimeError):t.write(b'H B\n')
        self.assertEqual(len(d.writes),3)
    def test_boot_mismatch_activation(self):
        t,d,_=self.open();self.identity(t)
        t.write(b'H B\n');self.drain(t)
        with self.assertRaises(RuntimeError):t.write(mp.activate(HIDToken(0x7654,1)))
        self.assertEqual(d.writes[-1],b'H B\n')
        with self.assertRaises(RuntimeError):t.write(mp.activate(TOKEN))
    def test_no_identity_after_activation(self):
        t,d,_=self.open();self.identity(t)
        t.write(b'H B\n');self.drain(t);t.write(mp.activate(TOKEN))
        with self.assertRaises((RuntimeError,ValueError)):t.write(query(2))
        self.assertEqual(d.writes[-1],mp.activate(TOKEN))
    def test_invalid_expected(self):
        for value in (True,'Mac','','123',b'esp32mac3'):
            with self.subTest(value=value),self.assertRaises(ValueError):
                self.make(expected=value)
    def test_conflicting_prebegin_info(self):
        with self.assertRaises(ValueError):
            CombinedTrace(Device(),{4},allow_prebegin_info=True,expected_firmware_project='esp32mac3')
    def test_real_worker_with_trace(self):
        t,d,logs=self.make(capture=True)
        c=SerialClient(t,TransportConfig(921600,False,False,
                read_timeout_s=.02,inter_command_delay_s=.002),
                managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
                managed_mouse=True,combined_capture=True,expected_firmware_project='esp32mac3')
        def cleanup():
            c.stop();c.thread.join(6)
            self.assertFalse(c.thread.is_alive());self.assertEqual(d.closed,1)
        self.addCleanup(cleanup)
        c.start();self.assertTrue(c.ready.wait(2))
        cap=c.submit_hid(H.CAPABILITIES);self.assertTrue(cap.done.wait(5))
        self.assertIs(cap.result.state,S.ACKNOWLEDGED,cap.result)
        self.assertEqual(cap.firmware_identity.project,'esp32mac3')
        start=c.submit_hid(H.BEGIN);self.assertTrue(start.done.wait(5))
        self.assertIs(start.result.state,S.ACKNOWLEDGED,start.result)
        self.assertTrue(c.mouse_snapshot()[0])
        epoch=c.hid_suspend()
        rotation=c.submit_suspended_common(Q.INFO,epoch=epoch)
        self.assertTrue(rotation.done.wait(5))
        self.assertIs(rotation.result.state,S.ACKNOWLEDGED,rotation.result)
        self.assertTrue(rotation.replacement_mouse_acknowledged)
        self.assertEqual(d.writes[-1],mp.activate(HIDToken(TOKEN.boot_id,2)))
        self.assertTrue(c.hid_resume(epoch))
        self.assertEqual(sum(w.startswith(b'H I ') for w in d.writes),1)
    def test_worker_trace_rejects_mismatch(self):
        t,d,_=self.make(fault='project')
        c=SerialClient(t,TransportConfig(921600,False,False,
                read_timeout_s=.02,inter_command_delay_s=.002),
                managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
                managed_mouse=True,expected_firmware_project='esp32mac3')
        def cleanup():
            c.stop();c.thread.join(6)
            self.assertFalse(c.thread.is_alive());self.assertEqual(d.closed,1)
        self.addCleanup(cleanup)
        c.start();self.assertTrue(c.ready.wait(2))
        cap=c.submit_hid(H.CAPABILITIES);self.assertTrue(cap.done.wait(5))
        self.assertIs(cap.result.state,S.FAILED)
        self.assertTrue(c.closed.wait(4));self.assertEqual(len(d.writes),3)
        self.assertIsNone(cap.firmware_identity)
