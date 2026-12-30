import unittest
from types import SimpleNamespace
from threading import Event
from mac3_controller.managed_mouse_input import (MouseProducer,CombinedTrace,CaptureRetired,
    MOTION_LIMIT,LOCAL_SEGMENTS,IN_FLIGHT)
from mac3_controller.core.models import OperationState as S
from mac3_controller.core.hid_protocol import HIDToken
from mac3_controller.core import mouse_protocol as mp

class Ticket:
    def __init__(self):
        self.done=Event()
        self.result=SimpleNamespace(state=S.QUEUED,detail='')
    def finish(self,state=S.ACKNOWLEDGED):
        self.result.state=state;self.result.detail=state.name;self.done.set()

class Client:
    managed_mouse_enabled=True
    def __init__(self):
        self.epoch=0;self.accepting=True;self.sent=[];self.tickets=[];self.reject=False
    def mouse_snapshot(self):return self.accepting,0,0,False,self.epoch
    def submit_mouse(self,x,y,m,*,epoch):
        assert self.accepting and epoch==self.epoch
        assert -127<=x<=127 and -127<=y<=127 and m in (0,1)
        self.sent.append((x,y,m))
        t=Ticket();self.tickets.append(t)
        if self.reject:t.finish(S.REJECTED)
        return t

class Engine:
    def __init__(self):
        self.client=Client();self.keyboard=SimpleNamespace(epoch=0)
        self.enabled=True;self.focus_calls=[]
    def focus(self,active):
        self.focus_calls.append(active)
        self.enabled=active;self.client.accepting=active
        if not active:self.client.epoch+=1
        else:self.keyboard=SimpleNamespace(epoch=self.client.epoch)

class ProducerTests(unittest.TestCase):
    def make(self):
        e=Engine();p=MouseProducer(e,lambda:True)
        return e,p
    def finish(self,e,p):
        for _ in range(30):
            p.pump()
            for t in e.client.tickets:
                if not t.done.is_set():t.finish()
            if not p.segments and not p.pending:return
        self.fail('pump did not drain')
    def test_motion_click_drag_order(self):
        e,p=self.make()
        p.move(100,-30);p.move(60,0)
        p.button(True);p.move(30,40);p.move(10,-5);p.button(False)
        p.move(-5,0)
        self.finish(e,p)
        self.assertEqual(e.client.sent,[(127,-30,0),(33,0,0),(0,0,1),(40,35,1),(0,0,0),(-5,0,0)])
    def test_two_outstanding_bound(self):
        e,p=self.make();p.move(508,0);p.button(True);p.button(False)
        p.pump();p.pump()
        self.assertEqual(len(e.client.sent),IN_FLIGHT)
        e.client.tickets[0].finish();p.pump()
        self.assertEqual(len(e.client.sent),IN_FLIGHT+1)
        self.finish(e,p)
    def test_clipping_motion_without_losing_edges(self):
        e,p=self.make();p.move(10000,-10000);p.button(True)
        p.move(700,0);p.button(False)
        self.finish(e,p)
        self.assertEqual(sum(r[0] for r in e.client.sent if r[2]==0),MOTION_LIMIT)
        self.assertEqual(sum(r[1] for r in e.client.sent),-MOTION_LIMIT)
        self.assertGreater(p.clipped,0)
        self.assertEqual(e.client.sent[-1],(0,0,0))
    def test_duplicate_buttons_and_cancelling_motion(self):
        e,p=self.make();p.move(20,0);p.move(-20,0)
        p.button(False);p.button(True);p.button(True);p.button(False);p.button(False)
        self.finish(e,p)
        self.assertEqual(e.client.sent,[(0,0,1),(0,0,0)])
    def test_local_overflow_fails_closed(self):
        e,p=self.make()
        for i in range(LOCAL_SEGMENTS):p.button(i%2==0)
        with self.assertRaises(CaptureRetired):p.button(True)
        p.retire(resume=True)
        self.assertEqual(e.focus_calls,[False,True]);self.assertEqual(e.client.sent,[])
        self.assertFalse(p.enabled)
    def test_retire_discards_unsent_and_drains_via_barrier(self):
        e,p=self.make();p.button(True);p.pump();p.move(100,0)
        p.retire(resume=True);p.retire(resume=True)
        self.assertEqual(e.focus_calls,[False,True]);self.assertEqual(e.client.sent,[(0,0,1)])
        self.assertFalse(p.enabled);self.assertEqual(list(p.segments),[])
        with self.assertRaises(CaptureRetired):p.button(False)
        fresh=MouseProducer(e,lambda:True);fresh.move(9,8);fresh.pump()
        self.assertEqual(e.client.sent[-1],(9,8,0))
    def test_external_focus_barrier_not_resumed(self):
        e,p=self.make();p.button(True);e.focus(False)
        p.retire(resume=True)
        self.assertEqual(e.focus_calls,[False])
        self.assertFalse(p.enabled)
    def test_retired_owner_cannot_target_new_engine(self):
        e=Engine();current=[True];p=MouseProducer(e,lambda:current[0])
        current[0]=False
        with self.assertRaises(CaptureRetired):p.move(1,1)
        p.retire(resume=True);self.assertEqual(e.focus_calls,[])
    def test_failed_ticket_no_retry(self):
        e,p=self.make();p.move(20,0);p.pump()
        e.client.tickets[0].finish(S.FAILED)
        with self.assertRaises(CaptureRetired):p.pump()
        self.assertEqual(len(e.client.sent),1)
    def test_rejected_ticket_no_retry(self):
        e,p=self.make();e.client.reject=True;p.button(True)
        with self.assertRaises(CaptureRetired):p.pump()
        self.assertEqual(len(e.client.sent),1)

class Transport:
    def __init__(self):self.writes=[];self.partial=False
    def open(self):pass
    def close(self):pass
    def read(self,n):return b''
    def write(self,data):
        self.writes.append(data)
        return len(data)-1 if self.partial else len(data)

class TraceTests(unittest.TestCase):
    def make(self):
        t=Transport();logs=[];tr=CombinedTrace(t,{4,0xe1},logs.append)
        token=HIDToken(0x1234,1)
        for data in (b'H ?\n',mp.probe(),b'H B\n',mp.activate(token)):tr.write(data)
        return t,tr,token,logs
    def test_shared_token_valid_report_and_end(self):
        t,tr,token,logs=self.make()
        for d in (b'H D '+token.wire.encode()+b' 04\n',
                  mp.encode_report(token,1,1,2,1),
                  mp.encode_report(token,2,0,0,0),
                  b'H U '+token.wire.encode()+b' 04\n',
                  b'H E '+token.wire.encode()+b'\n'):tr.write(d)
        self.assertEqual(len(t.writes),9);self.assertEqual(len(logs),9)
    def test_wrong_report_or_held_end_blocked(self):
        t,tr,token,_=self.make()
        for d in (mp.encode_report(HIDToken(0x1234,2),1,0,0,0),
                  mp.encode_report(token,2,0,0,0),mp.encode_report(token,1,0,0,2),
                  b'H D '+token.wire.encode()+b' 99\n'):
            with self.assertRaises((ValueError,RuntimeError)):tr.write(d)
        self.assertEqual(len(t.writes),4)
        tr.write(mp.encode_report(token,1,0,0,1))
        with self.assertRaises(RuntimeError):tr.write(b'H E '+token.wire.encode()+b'\n')
        self.assertEqual(len(t.writes),5)
    def test_no_retry_partial(self):
        t,tr,token,_=self.make();t.partial=True
        with self.assertRaises(RuntimeError):tr.write(mp.encode_report(token,1,0,0,1))
        self.assertEqual(len(t.writes),5)
    def test_no_legacy_commands_or_out_of_order_negotiation(self):
        t=Transport();trace=CombinedTrace(t,{4},lambda s:None)
        for d in (b'm 1 1\n',b'H B\n'):
            with self.assertRaises(RuntimeError):trace.write(d)
        self.assertEqual(t.writes,[])

if __name__=='__main__':unittest.main(verbosity=2)
