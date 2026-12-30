"""Simulated hardware and worker rotation; no device access."""
import base64,time,unittest
from collections import deque
from threading import Event,get_ident
from mac3_controller.core.client import SerialClient,HIDFocusState
from mac3_controller.core.models import TransportConfig,OperationState as S
from mac3_controller.core.hid_protocol import HIDOperation as H,HIDToken
from mac3_controller.core import mouse_protocol as mp
from mac3_controller.core.managed_console_receiver import CommonQuery,InfoReply,ScreenReply,RemoteCaptureError
from mac3_controller.managed_mouse_input import CombinedTrace

class Device:
    def __init__(self,fault=None):
        self.fault=fault;self.writes=[];self.pending=deque()
        self.token=None;self.counter=0;self.activated=False;self.seq=0
        self.mask=0;self.keys=set();self.owner=None;self.closed=0
        self.entered=Event();self.unblock=Event();self.hold_read=False
    def open(self):self.owner=get_ident()
    def close(self):
        assert self.owner==get_ident();self.closed+=1
    def read(self,n):
        assert self.owner==get_ident()
        if self.hold_read:
            self.entered.set()
            assert self.unblock.wait(5)
            self.hold_read=False
        return self.pending.popleft() if self.pending else b''
    def write(self,data):
        assert self.owner==get_ident()
        self.writes.append(data)
        f=data.split()
        if data==b'H ?\n':r=b'EMUHID VERSION 1 MANAGED\n'
        elif data==mp.probe():r=b'EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n'
        elif data==b'H B\n':
            assert self.token is None and not self.activated
            self.counter+=1
            self.token=HIDToken(0x1234,self.counter)
            if self.counter>1 and self.fault=='stale':self.token=HIDToken(0x1234,1)
            if self.counter>1 and self.fault=='boot':self.token=HIDToken(0x9999,self.counter)
            r=b'EMUHID SESSION '+self.token.wire.encode()+b'\n'
        elif f[:2]==[b'H',b'A']:
            assert not self.activated and f[2]==self.token.wire.encode()
            if self.counter>1 and self.fault=='partial':return len(data)-1
            self.activated=True;self.seq=0;self.mask=0
            token=self.token
            if self.counter>1 and self.fault=='activation':token=HIDToken(0x1234,1)
            r=b'EMUMOUSE ACTIVE '+token.wire.encode()+b'\n'
            if self.counter>1 and self.fault=='duplicate':r+=r
            if self.counter>1 and self.fault=='block_activation':self.hold_read=True
        elif f[:2]==[b'H',b'M']:
            q=mp.parse_report(data)
            assert self.activated and q.token==self.token and q.seq==self.seq+1
            result=mp.Result.CALLBACK_RETURNED_UNCONFIRMED if q.dx or q.dy or q.mask!=self.mask else mp.Result.LOGICAL_ONLY
            self.seq=q.seq;self.mask=q.mask;r=mp.encode_ack(q,result)
        elif f[:2] in ([b'H',b'D'],[b'H',b'U'],[b'H',b'P'],[b'H',b'E']):
            assert f[2]==self.token.wire.encode()
            if f[1]==b'D':self.keys.add(f[3])
            if f[1]==b'U':self.keys.discard(f[3])
            if f[1]==b'E':
                assert not self.keys and self.mask==0
                self.token=None;self.activated=False
            r=b'EMUHID OK\n'
        elif data in (b'i\n',b's\n',b'L\n'):
            assert self.token is None and not self.activated
            if self.fault=='block_query':self.hold_read=True
            if self.fault=='malformed':r=b'BOGUS\n'
            elif self.fault=='remote_error':r=b'EMUSCREEN ERROR presenter busy\n'
            elif data==b'i\n':r=b'EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 12\n'
            else:r=b'EMUSCREEN 2 2 1\n'+base64.b64encode(bytes(range(8)))+b'\nEMUSCREEN END\n'
        else:raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)

def wait(p,limit=4):
    end=time.monotonic()+limit
    while time.monotonic()<end:
        if p():return True
        time.sleep(.005)
    return False

class RotationTests(unittest.TestCase):
    def make(self,fault=None,trace=False,combined=True):
        d=Device(fault);logs=[]
        tr=CombinedTrace(d,{4,0xe1},logs.append,allow_capture=True) if trace else d
        c=SerialClient(tr,TransportConfig(921600,False,False,
                read_timeout_s=.02,inter_command_delay_s=.002),
                managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True,
                managed_mouse=True,combined_capture=combined)
        def clean():
            d.unblock.set();c.stop();c.thread.join(6)
            self.assertFalse(c.thread.is_alive());self.assertEqual(d.closed,1)
        self.addCleanup(clean);c.start();self.assertTrue(c.ready.wait(2))
        self.ack(c.submit_hid(H.CAPABILITIES));self.ack(c.submit_hid(H.BEGIN))
        return c,d,logs
    def ack(self,t):
        self.assertTrue(t.done.wait(4));self.assertIs(t.result.state,S.ACKNOWLEDGED,t.result)
        return t
    def suspend(self,c):
        ep=c.hid_suspend(epoch=c.hid_ownership_snapshot().focus_epoch)
        self.assertTrue(wait(lambda:c.hid_ownership_snapshot().focus_state is HIDFocusState.SUSPENDED))
        self.assertEqual(c.mouse_snapshot()[1:4],(0,0,False))
        return ep
    def rotate(self,c,d,q):
        ep=self.suspend(c)
        before=len(d.writes)
        t=self.ack(c.submit_suspended_common(q,epoch=ep))
        self.assertTrue(t.temporary_end_acknowledged and t.replacement_begin_acknowledged and t.replacement_mouse_acknowledged)
        self.assertEqual([x.split()[0:2] for x in d.writes[before:]],[[b'H',b'E'],[q.value],[b'H',b'B'],[b'H',b'A']])
        self.assertEqual(t.result.bytes_written,sum(map(len,d.writes[before:])))
        self.assertEqual(c.mouse_snapshot(),(False,0,0,False,ep))
        self.assertEqual(c.submit_mouse(1,1,0,epoch=ep).result.state,S.REJECTED)
        self.assertTrue(c.hid_resume(ep))
        return ep,t
    def close_clean(self,c):
        ep=c.hid_begin_close(epoch=c.hid_ownership_snapshot().focus_epoch)
        self.assertTrue(wait(lambda:c.hid_ownership_snapshot().focus_state is HIDFocusState.SUSPENDED))
        self.ack(c.submit_hid(H.END));self.assertTrue(c.ordered_end_acknowledged)
        c.stop();self.assertTrue(c.closed.wait(2));self.assertFalse(c.error)

    def test_all_three_queries_and_sequence_reset_with_trace(self):
        c,d,logs=self.make(trace=True)
        for q in CommonQuery:
            self.ack(c.submit_mouse(1,0,0,epoch=c.hid_ownership_snapshot().focus_epoch))
            ep,t=self.rotate(c,d,q)
            self.assertIsInstance(t.common_response,InfoReply if q is CommonQuery.INFO else ScreenReply)
            report=self.ack(c.submit_mouse(2,0,0,epoch=ep))
            self.assertEqual(report.mouse_ack.seq,1)
            self.assertEqual(report.mouse_ack.token.session_id,d.counter)
        self.assertEqual(sum(log.startswith('COMMON_WIRE_BYTES=') for log in logs),3)
        self.assertFalse(any('EMUSCREEN' in log for log in logs))
        self.close_clean(c)

    def test_drains_held_keyboard_and_mouse_before_query(self):
        c,d,_=self.make()
        c.hid_press('shift',0xe1)
        self.ack(c.submit_mouse(0,0,1))
        ep,t=self.rotate(c,d,CommonQuery.MACHINE_SCREEN)
        self.assertEqual(d.mask,0);self.assertEqual(d.keys,set())
        self.ack(c.submit_mouse(1,0,0,epoch=ep));self.close_clean(c)

    def test_remote_capture_error_reacquires_both(self):
        c,d,_=self.make('remote_error')
        ep=self.suspend(c);t=c.submit_suspended_common(CommonQuery.LCD_SCREEN,epoch=ep)
        self.assertTrue(t.done.wait(4));self.assertIs(t.result.state,S.FAILED)
        self.assertIsInstance(t.common_response,RemoteCaptureError)
        self.assertTrue(t.replacement_mouse_acknowledged)
        self.assertTrue(c.hid_resume(ep))
        self.ack(c.submit_mouse(1,0,0,epoch=ep));self.close_clean(c)

    def test_default_opt_in_still_required(self):
        c,d,_=self.make(combined=False)
        ep=self.suspend(c)
        self.assertEqual(c.submit_suspended_common(CommonQuery.INFO,epoch=ep).result.state,S.REJECTED)
        self.assertFalse(any(x==b'i\n' for x in d.writes))

    def test_query_busy_and_premature_resume(self):
        c,d,_=self.make('block_activation')
        ep=self.suspend(c);t=c.submit_suspended_common(CommonQuery.INFO,epoch=ep)
        self.assertTrue(d.entered.wait(3))
        self.assertFalse(c.hid_resume(ep))
        self.assertEqual(c.submit_mouse(1,1,1,epoch=ep).result.state,S.REJECTED)
        self.assertEqual(c.submit_suspended_common(CommonQuery.INFO,epoch=ep).result.state,S.REJECTED)
        self.assertEqual(c.mouse_snapshot()[1],None)
        d.unblock.set();self.ack(t)
        self.assertTrue(t.replacement_mouse_acknowledged)
        self.assertTrue(c.hid_resume(ep));self.close_clean(c)

    def test_cancel_during_query_no_rebegin(self):
        c,d,_=self.make('block_query')
        ep=self.suspend(c);t=c.submit_suspended_common(CommonQuery.MACHINE_SCREEN,epoch=ep)
        self.assertTrue(d.entered.wait(3));t.cancel();d.unblock.set()
        self.assertTrue(c.closed.wait(4))
        self.assertIs(t.result.state,S.FAILED)
        self.assertTrue(t.temporary_end_acknowledged)
        self.assertFalse(t.replacement_begin_acknowledged)
        self.assertEqual(d.counter,1)

    def test_permanent_close_during_activation_fails_closed(self):
        c,d,_=self.make('block_activation')
        ep=self.suspend(c);t=c.submit_suspended_common(CommonQuery.MACHINE_SCREEN,epoch=ep)
        self.assertTrue(d.entered.wait(3))
        with self.assertRaises(RuntimeError):c.hid_begin_close(epoch=ep)
        d.unblock.set();self.assertTrue(c.closed.wait(4))
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertFalse(t.replacement_mouse_acknowledged)

def bad_rotation(fault):
    def test(self):
        c,d,_=self.make(fault)
        ep=self.suspend(c);t=c.submit_suspended_common(CommonQuery.MACHINE_SCREEN,epoch=ep)
        self.assertTrue(t.done.wait(4));self.assertIs(t.result.state,S.FAILED)
        self.assertTrue(c.closed.wait(4));self.assertTrue(c.error)
        self.assertTrue(t.temporary_end_acknowledged)
        self.assertFalse(t.replacement_mouse_acknowledged)
        self.assertIsNone(c.mouse_snapshot()[1])
        self.assertIsNone(t.common_response)
        self.assertEqual(sum(x.startswith(b'H A ') for x in d.writes),2 if fault in ('partial','activation','duplicate') else 1)
    return test
for f in ('stale','boot','partial','activation','duplicate','malformed'):
    setattr(RotationTests,'test_failure_'+f,bad_rotation(f))

class TraceTests(unittest.TestCase):
    def test_no_query_while_active(self):
        class T:
            def write(self,data):return len(data)
        tr=CombinedTrace(T(),{4},lambda s:None,allow_capture=True)
        tok=HIDToken(0x1234,1)
        for d in (b'H ?\n',mp.probe(),b'H B\n',mp.activate(tok)):tr.write(d)
        with self.assertRaises((ValueError,RuntimeError)):tr.write(b's\n')
        tr.write(b'H E '+tok.wire.encode()+b'\n')
        with self.assertRaises(RuntimeError):tr.write(b'H B\n')
        tr.write(b's\n');tr.write(b'H B\n')
        with self.assertRaises(RuntimeError):tr.write(mp.activate(tok))
        tok2=HIDToken(0x1234,2);tr.write(mp.activate(tok2))
        tr.write(mp.encode_report(tok2,1,1,0,0))

if __name__=='__main__':unittest.main(verbosity=2)
