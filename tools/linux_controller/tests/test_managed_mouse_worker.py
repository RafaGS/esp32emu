"""Simulated unified worker tests; never access hardware."""
import time
import unittest
from collections import deque
from threading import Event,get_ident
from mac3_controller.core.client import SerialClient,HIDFocusState
from mac3_controller.core.models import TransportConfig,OperationState as S
from mac3_controller.core.hid_protocol import HIDOperation as H,HIDToken
from mac3_controller.core import mouse_protocol as mp
from mac3_controller.core.managed_console_receiver import CommonQuery

TOKEN=HIDToken(0x1234,1)

class Fake:
    def __init__(self,failure=None):
        self.failure=failure;self.writes=[];self.pending=deque()
        self.owner=None;self.closes=0;self.entered=Event();self.unblock=Event()
        self.hold_read=False;self.mask=0
    def open(self):self.owner=get_ident()
    def close(self):
        assert self.owner==get_ident()
        self.closes+=1
    def read(self,n):
        assert self.owner==get_ident()
        if self.hold_read:
            self.entered.set()
            assert self.unblock.wait(4)
            self.hold_read=False
        return self.pending.popleft() if self.pending else b''
    def write(self,data):
        assert self.owner==get_ident()
        self.writes.append(data)
        f=data.split()
        if data==b'H ?\n': r=b'EMUHID VERSION 1 MANAGED\n'
        elif data==mp.probe():
            r={'off':b'EMUMOUSE VERSION 1 OFF\n','absent':b'EMUHID ERROR INVALID\n'}.get(self.failure,b'EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n')
        elif data==b'H B\n':r=b'EMUHID SESSION '+TOKEN.wire.encode()+b'\n'
        elif data==mp.activate(TOKEN):
            r=b'EMUMOUSE ACTIVE '+(HIDToken(0x1234,2) if self.failure=='activate' else TOKEN).wire.encode()+b'\n'
        elif f[:2]==[b'H',b'M']:
            report=mp.parse_report(data)
            if self.failure=='partial':return len(data)-1
            if self.failure=='block' and report.seq==1:self.hold_read=True
            if self.failure=='block-all' and report.seq==1:self.hold_read=True
            if self.failure=='correlation':report=mp.Report(report.token,report.seq+1,report.dx,report.dy,report.mask)
            if self.failure=='mask':report=mp.Report(report.token,report.seq,report.dx,report.dy,report.mask^1)
            effect=mp.Result.CALLBACK_RETURNED_UNCONFIRMED if report.dx or report.dy or report.mask!=self.mask else mp.Result.LOGICAL_ONLY
            if self.failure=='logical':effect=mp.Result.LOGICAL_ONLY
            self.mask=report.mask
            r=mp.encode_ack(report,effect)
            if self.failure=='duplicate':r+=r
        elif f[0]==b'H' and f[1] in (b'D',b'U',b'P',b'E'):r=b'EMUHID OK\n'
        else:raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)

def wait(predicate,seconds=4):
    end=time.monotonic()+seconds
    while time.monotonic()<end:
        if predicate():return True
        time.sleep(.005)
    return False

class UnifiedMouseTests(unittest.TestCase):
    def make(self,failure=None,enabled=True):
        f=Fake(failure)
        c=SerialClient(f,TransportConfig(921600,False,False,
                  read_timeout_s=.02,inter_command_delay_s=.002),
                  managed_hid=True,stream_boundary_confirmed=True,
                  ordered_hid=True,managed_mouse=enabled)
        def clean():
            f.unblock.set()
            c.stop()
            c.thread.join(6)
            self.assertFalse(c.thread.is_alive())
            self.assertEqual(f.closes,1)
        self.addCleanup(clean);c.start();self.assertTrue(c.ready.wait(2))
        return c,f

    def ack(self,t):
        self.assertTrue(t.done.wait(4),t.result)
        self.assertIs(t.result.state,S.ACKNOWLEDGED,t.result)
        return t

    def active(self,failure=None,enabled=True):
        c,f=self.make(failure,enabled)
        cap=self.ack(c.submit_hid(H.CAPABILITIES))
        begin=self.ack(c.submit_hid(H.BEGIN))
        self.assertEqual(cap.result.bytes_written,len(b'H ?\n')+(len(mp.probe()) if enabled else 0))
        self.assertEqual(begin.result.bytes_written,len(b'H B\n')+(len(mp.activate(TOKEN)) if enabled else 0))
        return c,f

    def close_clean(self,c):
        epoch=c.hid_begin_close(epoch=c.hid_ownership_snapshot().focus_epoch)
        self.assertTrue(wait(lambda:c.hid_ownership_snapshot().focus_state is HIDFocusState.SUSPENDED))
        self.assertEqual(c.mouse_snapshot()[1:4],(0,0,False))
        self.ack(c.submit_hid(H.END))
        self.assertTrue(c.ordered_end_acknowledged)
        c.stop();self.assertTrue(c.closed.wait(2))
        self.assertTrue(c.transport_close_succeeded)
        self.assertFalse(c.error)

    def test_negotiation_and_shared_order(self):
        c,f=self.active()
        self.assertEqual(f.writes[:4],[b'H ?\n',mp.probe(),b'H B\n',mp.activate(TOKEN)])
        with c.lock:
            c.hid_press('shift',0xe1)
            a=c.submit_mouse(0,0,1)
            c.hid_release('shift',0xe1)
            b=c.submit_mouse(22,-12,1)
            z=c.submit_mouse(0,0,0)
        for t in (a,b,z):self.ack(t)
        self.assertEqual([x.split()[1] for x in f.writes[4:9]],[b'D',b'M',b'U',b'M',b'M'])
        for seq,t in enumerate((a,b,z),1):
            self.assertEqual(t.mouse_ack.seq,seq)
            self.assertEqual(t.mouse_ack.token,TOKEN)
        self.close_clean(c)

    def test_default_keyboard_unchanged(self):
        c,f=self.active(enabled=False)
        self.assertEqual(f.writes,[b'H ?\n',b'H B\n'])
        self.assertEqual(c.submit_mouse(1,1,1).result.state,S.REJECTED)
        c.hid_press('a',4);c.hid_release('a',4)
        self.assertTrue(wait(lambda:len(f.writes)>=4))
        self.assertNotIn(mp.probe(),f.writes)

    def test_invalid_input_and_rotation_blocked(self):
        c,f=self.active()
        for a in ((128,0,0),(True,0,0),(0,0,8),(0,0,False)):
            self.assertEqual(c.submit_mouse(*a).result.state,S.REJECTED)
        self.assertEqual(c.submit_common(CommonQuery.INFO).result.state,S.REJECTED)
        epoch=c.hid_suspend()
        self.assertEqual(c.submit_suspended_common(CommonQuery.INFO,epoch=epoch).result.state,S.REJECTED)
        self.assertFalse(any(x.startswith(b'H M') for x in f.writes))
        self.assertTrue(c.hid_resume(epoch))
        self.assertEqual(c.submit_mouse(1,0,0,epoch=0).result.state,S.REJECTED)
        self.ack(c.submit_mouse(1,0,0,epoch=epoch))
        self.close_clean(c)

    def test_suspend_inflight_press_and_drop_unsent(self):
        c,f=self.active('block')
        a=c.submit_mouse(0,0,1)
        self.assertTrue(f.entered.wait(2))
        b=c.submit_mouse(90,90,1)
        epoch=c.hid_suspend()
        self.assertEqual(b.result.state,S.REJECTED)
        self.assertIs(c.hid_ownership_snapshot().focus_state,HIDFocusState.DRAINING)
        self.assertFalse(c.hid_resume(epoch))
        self.assertEqual(c.submit_mouse(1,0,1,epoch=epoch).result.state,S.REJECTED)
        f.unblock.set();self.ack(a)
        self.assertTrue(wait(lambda:c.hid_ownership_snapshot().focus_state is HIDFocusState.SUSPENDED))
        reports=[mp.parse_report(x) for x in f.writes if x.startswith(b'H M ')]
        self.assertEqual([(r.dx,r.dy,r.mask) for r in reports],[(0,0,1),(0,0,0)])
        self.assertTrue(c.hid_resume(epoch))
        self.ack(c.submit_mouse(0,0,1,epoch=epoch))
        self.close_clean(c)
        self.assertEqual(f.mask,0)

    def test_noop_ack_and_automatic_renewal(self):
        c,f=self.active()
        t=self.ack(c.submit_mouse(0,0,0))
        self.assertIs(t.mouse_ack.result,mp.Result.LOGICAL_ONLY)
        self.ack(c.submit_mouse(0,0,1))
        self.assertTrue(wait(lambda:any(x.startswith(b'H P ') for x in f.writes),3))
        self.close_clean(c)

    def test_end_rejects_nonempty(self):
        c,f=self.active()
        self.ack(c.submit_mouse(0,0,1))
        self.assertEqual(c.submit_hid(H.END).result.state,S.REJECTED)
        self.close_clean(c)

    def test_queue_overflow_is_terminal(self):
        c,f=self.active('block-all')
        a=c.submit_mouse(0,0,1)
        self.assertTrue(f.entered.wait(2))
        rest=[c.submit_mouse(1,0,1) for _ in range(32)]
        self.assertEqual(c.submit_mouse(0,0,0).result.state,S.REJECTED)
        self.assertTrue(all(t.result.state is S.REJECTED for t in rest))
        f.unblock.set();self.assertTrue(c.closed.wait(3))
        self.assertTrue(c.error)
        self.assertEqual(len([x for x in f.writes if x.startswith(b'H M ')]),1)

def setup_failure(name):
    def test(self):
        c,f=self.make(name)
        t=c.submit_hid(H.CAPABILITIES)
        if name=='activate':
            self.ack(t);t=c.submit_hid(H.BEGIN)
        self.assertTrue(t.done.wait(3))
        self.assertIs(t.result.state,S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertTrue(c.error)
        self.assertFalse(any(x.startswith(b'H M ') for x in f.writes))
    return test

def report_failure(name):
    def test(self):
        c,f=self.active(name)
        t=c.submit_mouse(9,4,1)
        self.assertTrue(t.done.wait(3))
        self.assertIs(t.result.state,S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertTrue(c.error)
        self.assertEqual(len([x for x in f.writes if x.startswith(b'H M ')]),1)
        self.assertIsNone(c.mouse_snapshot()[1])
    return test

for n in ('off','absent','activate'):
    setattr(UnifiedMouseTests,'test_setup_'+n,setup_failure(n))
for n in ('partial','correlation','mask','logical','duplicate'):
    setattr(UnifiedMouseTests,'test_report_'+n,report_failure(n))

if __name__=='__main__':unittest.main(verbosity=2)
