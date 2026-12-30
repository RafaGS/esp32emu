from collections import deque
from threading import Event, get_ident
from unittest import TestCase
from unittest.mock import patch
from mac3_controller.core.client import SerialClient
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

class TestIdentityWorker(TestCase):
    def setUp(self):self.clients=[]
    def tearDown(self):
        for c,d in self.clients:
            d.unblock.set();c.stop();c.thread.join(6)
            self.assertFalse(c.thread.is_alive());self.assertEqual(d.closed,1)
    def make(self,fault=None,expected='esp32mac3',**kw):
        d=Device(fault)
        c=SerialClient(d,TransportConfig(921600,False,False,
                read_timeout_s=.02,inter_command_delay_s=.002),
                managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
                managed_mouse=True,expected_firmware_project=expected,**kw)
        self.clients.append((c,d));c.start();self.assertTrue(c.ready.wait(2))
        return c,d
    def result(self,t,state):
        self.assertTrue(t.done.wait(5))
        self.assertIs(t.result.state,state,t.result)
        return t
    def check_bad(self,fault):
        c,d=self.make(fault)
        t=self.result(c.submit_hid(H.CAPABILITIES),S.FAILED)
        self.assertIsNone(t.firmware_identity)
        self.assertTrue(c.closed.wait(4))
        self.result(c.submit_hid(H.BEGIN),S.REJECTED)
        self.assertEqual(len(d.writes),3)
        self.assertTrue(d.writes[-1].startswith(b'H I '))
        self.assertFalse(c.mouse_snapshot()[0])
    def test_bad_nonce(self):self.check_bad('nonce')
    def test_wrong_project(self):self.check_bad('project')
    def test_duplicate(self):self.check_bad('duplicate')
    def test_remote_error(self):self.check_bad('remote-error')
    def test_crlf(self):self.check_bad('crlf')
    def test_partial_write(self):self.check_bad('partial-write')
    def test_missing(self):
        with patch('mac3_controller.core.client.COMMON_INFO_TIMEOUT',.15):
            self.check_bad('missing')
    def test_partial_tail(self):
        with patch('mac3_controller.core.client.COMMON_INFO_TIMEOUT',.15):
            self.check_bad('partial-tail')
    def test_default_unchanged(self):
        c,d=self.make(expected=None)
        t=self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.assertIsNone(t.firmware_identity)
        self.assertEqual(d.writes,[b'H ?\n',mp.probe()])
        self.result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
    def test_good_order(self):
        c,d=self.make('logs')
        self.result(c.submit_hid(H.BEGIN),S.REJECTED)
        with patch('mac3_controller.core.client.secrets.randbelow',return_value=0x9abc):
            t=self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.assertEqual(t.firmware_identity,FirmwareIdentity(0x9abd,0x1234,'esp32mac3'))
        self.assertEqual(d.writes,[b'H ?\n',mp.probe(),query(0x9abd)])
        self.assertEqual(t.result.bytes_written,sum(map(len,d.writes)))
        self.assertIsNone(c.hid_ownership_snapshot())
        self.assertFalse(c.mouse_snapshot()[0])
        self.result(c.submit_hid(H.CAPABILITIES),S.REJECTED)
        self.result(c.submit_common(Q.INFO),S.REJECTED)
        t.cancel();self.assertFalse(t.cancelled.is_set())
        self.result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.assertEqual(d.writes[-2:],[b'H B\n',mp.activate(TOKEN)])
        self.assertTrue(c.mouse_snapshot()[0])
    def test_boot_mismatch(self):
        c,d=self.make('boot')
        self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.result(c.submit_hid(H.BEGIN),S.FAILED)
        self.assertTrue(c.closed.wait(4))
        self.assertEqual(len(d.writes),4)
        self.assertEqual(d.writes[-1],b'H B\n')
        self.assertFalse(c.mouse_snapshot()[0])
        self.assertIsNone(c.hid_ownership_snapshot())
    def test_rotation_same_boot(self):
        c,d=self.make(combined_capture=True)
        self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        epoch=c.hid_suspend()
        t=self.result(c.submit_suspended_common(Q.INFO,epoch=epoch),S.ACKNOWLEDGED)
        self.assertTrue(t.replacement_mouse_acknowledged)
        self.assertEqual(d.writes[-1],mp.activate(HIDToken(TOKEN.boot_id,2)))
        self.assertEqual(sum(w.startswith(b'H I ') for w in d.writes),1)
        self.assertFalse(c.mouse_snapshot()[0])
        self.assertTrue(c.hid_resume(epoch))
    def test_rotation_changed_boot(self):
        c,d=self.make('rotation-boot',combined_capture=True)
        self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.result(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        epoch=c.hid_suspend()
        self.result(c.submit_suspended_common(Q.INFO,epoch=epoch),S.FAILED)
        self.assertTrue(c.closed.wait(4))
        self.assertEqual(d.writes[-1],b'H B\n')
        self.assertFalse(c.mouse_snapshot()[0])
    def test_cancel_during_query(self):
        c,d=self.make('block')
        t=c.submit_hid(H.CAPABILITIES)
        self.assertTrue(d.entered.wait(2))
        self.result(c.submit_hid(H.BEGIN),S.REJECTED)
        self.result(c.submit_hid(H.CAPABILITIES),S.REJECTED)
        t.cancel();d.unblock.set()
        self.result(t,S.FAILED)
        self.assertTrue(c.closed.wait(4))
        self.assertIsNone(t.firmware_identity)
        self.assertEqual(len(d.writes),3)
    def test_stop_during_query(self):
        c,d=self.make('block')
        t=c.submit_hid(H.CAPABILITIES)
        self.assertTrue(d.entered.wait(2))
        c.stop();d.unblock.set()
        self.result(t,S.FAILED)
        self.assertTrue(c.closed.wait(4))
        self.assertIsNone(t.firmware_identity)
        self.assertEqual(len(d.writes),3)
    def test_invalid_expected(self):
        for value in (True,123,'Mac','',b'esp32mac3'):
            with self.subTest(value=value),self.assertRaises(ValueError):
                self.make(expected=value)
    def test_conflicting_info(self):
        with self.assertRaises(ValueError):self.make(combined_prebegin_info=True)
    def test_requires_mouse(self):
        with self.assertRaises(ValueError):
            SerialClient(Device(),TransportConfig(921600,False,False),
                        expected_firmware_project='esp32mac3')
    def test_distinct_nonce_attempts(self):
        with patch('mac3_controller.core.client.secrets.randbelow',side_effect=[2,3]):
            c,d=self.make();a=self.result(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
            c2,d2=self.make();b=self.result(c2.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        self.assertEqual((a.firmware_identity.nonce,b.firmware_identity.nonce),(3,4))

class TestIdentityFramer(TestCase):
    def test_all_split_points(self):
        wire=b'I (1) x: ready\r\n'+REPLY+b'\nW (2) x: done\n'
        for i in range(len(wire)+1):
            with self.subTest(i=i):
                f=IdentityResponseFramer(1);f.feed(wire[:i]);f.feed(wire[i:])
                self.assertTrue(f.ready);self.assertEqual(f.finish().project,'esp32mac3')
    def test_invalid_inputs(self):
        for wire in (REPLY+REPLY,b'BAD\n',REPLY+b'BAD\n',
                     REPLY.replace(b'esp32mac3',b'ESP32MAC3'),REPLY.replace(b'\n',b'\r\n'),
                     REPLY.replace(b'0000000000000001',b'0000000000000002')):
            with self.subTest(wire=wire):
                f=IdentityResponseFramer(1)
                with self.assertRaises(HIDReceiveError):f.feed(wire)
                self.assertFalse(f.ready)
    def test_partial_tail(self):
        f=IdentityResponseFramer(1);f.feed(REPLY+b'I (2)')
        self.assertFalse(f.ready)
        with self.assertRaises(HIDReceiveError):f.finish()
    def test_bound(self):
        f=IdentityResponseFramer(1)
        with self.assertRaises(HIDReceiveError):f.feed(b'x'*4097)
    def test_total_bound(self):
        f=IdentityResponseFramer(1)
        for _ in range(16):f.feed(b'\n'*4096)
        with self.assertRaises(HIDReceiveError):f.feed(b'\n')
    def test_terminal(self):
        f=IdentityResponseFramer(1);f.feed(REPLY);f.finish()
        with self.assertRaises(HIDReceiveError):f.feed(b'')
