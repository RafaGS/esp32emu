"""Real session/ordered ownership/framer, scripted wire; no I/O."""
import unittest

from mac3_controller.core.hid_common_cycle import (
    HIDCommonCycle, CommonCycleError, CyclePhase as P,
)
from mac3_controller.core.hid_ordered_ownership import HIDOrderedOwnership
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.hid_session import HIDSession, HIDSessionState as S
from mac3_controller.core.managed_console_receiver import (
    CommonQuery as Q, InfoReply, ScreenReply, RemoteCaptureError,
)

TOKEN = b"8F13A621B39C045E0000000000000001"
NEXT = b"8F13A621B39C045E0000000000000002"
OK = b"EMUHID OK\n"
INFO = b"EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 100\n"
SCREEN = b"\nEMUSCREEN 1 1 1\nAAE=\nEMUSCREEN END\n"


def make_session():
    s = HIDSession()
    s.request(H.CAPABILITIES, 0)
    s.complete(b"EMUHID VERSION 1 MANAGED\n", 0)
    s.request(H.BEGIN, 1)
    s.complete(b"EMUHID SESSION "+TOKEN+b"\n", 1)
    return s


class TestHIDCommonCycle(unittest.TestCase):
    def make(self, query=Q.INFO, capacity=32):
        s=make_session()
        o=HIDOrderedOwnership(capacity=capacity)
        return s,o,HIDCommonCycle(s,o,query,epoch=1)

    def end(self,c):
        self.assertEqual(c.request_end(2,epoch=1), b"H E "+TOKEN)
        c.accept_end(OK,2.1,epoch=1)
        self.assertEqual(c.phase,P.ENDED)
        self.assertTrue(c.end_acknowledged)

    def query(self,c,wire=INFO,command=b"i"):
        self.end(c)
        self.assertEqual(c.request_query(epoch=1),command)
        for i in range(0,len(wire),3):
            ready=c.feed_query(wire[i:i+3],epoch=1)
        self.assertTrue(ready)
        c.finish_query(epoch=1)
        self.assertEqual(c.phase,P.QUERY_COMPLETE)

    def begin(self,c,reply=NEXT,now=100):
        self.assertEqual(c.request_begin(now,epoch=1),b"H B")
        c.accept_begin(b"EMUHID SESSION "+reply+b"\n",now+.1,epoch=1)
        self.assertEqual(c.phase,P.COMPLETE_SUSPENDED)

    def failed(self,s,o,c,*,end=False,begin=False):
        self.assertEqual(c.phase,P.FAILED)
        self.assertEqual(s.state,S.FAULTED)
        self.assertIsNone(s.token)
        self.assertIsNone(o.confirmed)
        self.assertEqual(c.end_acknowledged,end)
        self.assertEqual(c.begin_acknowledged,begin)
        self.assertTrue(c.fault)

    def test_info_complete_new_empty_model(self):
        s,o,c=self.make()
        self.query(c)
        self.assertEqual(s.state,S.NEGOTIATED)
        self.assertIsNone(s.token)
        self.assertIsNone(o.confirmed)
        self.begin(c)
        r=c.transfer(100.2,epoch=1)
        self.assertIsInstance(r.reply,InfoReply)
        self.assertEqual(r.epoch,1)
        self.assertIsNot(r.ownership,o)
        self.assertEqual(r.ownership.capacity,32)
        self.assertTrue(r.ownership.synchronized)
        self.assertEqual(r.ownership.confirmed,frozenset())
        self.assertEqual(s.token.session_id,2)
        self.assertEqual(c.phase,P.TRANSFERRED)
        with self.assertRaises(CommonCycleError):
            c.transfer(100.2,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.abort("late cancellation")
        self.assertEqual(s.state,S.ACTIVE)

    def test_machine_capture_longer_than_lease(self):
        s,o,c=self.make(Q.MACHINE_SCREEN)
        self.query(c,SCREEN,b"s")
        self.begin(c,now=150)
        self.assertEqual(c.transfer(150.2,epoch=1).reply,ScreenReply(1,1,1,b"\x00\x01"))
        self.assertEqual(s.state,S.ACTIVE)

    def test_lcd_capture(self):
        s,o,c=self.make(Q.LCD_SCREEN)
        self.query(c,SCREEN,b"L")
        self.begin(c)
        self.assertIsInstance(c.transfer(100.2,epoch=1).reply,ScreenReply)

    def test_known_remote_error_allows_single_reacquire(self):
        s,o,c=self.make(Q.LCD_SCREEN)
        self.query(c,b"EMUSCREEN ERROR presenter busy\n",b"L")
        self.begin(c)
        self.assertIsInstance(c.transfer(100.2,epoch=1).reply,RemoteCaptureError)

    def test_reject_unsynchronized_ownership_without_mutation(self):
        s=make_session()
        o=HIDOrderedOwnership()
        o.press("gui",4)
        with self.assertRaises(CommonCycleError):
            HIDCommonCycle(s,o,Q.INFO,epoch=1)
        self.assertEqual(s.state,S.ACTIVE)
        self.assertEqual(o.desired,{4})

    def test_reject_pending_ownership(self):
        s=make_session()
        o=HIDOrderedOwnership()
        o.press("gui",4)
        o.next_transition()
        with self.assertRaises(CommonCycleError):
            HIDCommonCycle(s,o,Q.INFO,epoch=1)

    def test_reject_remote_held_even_if_model_empty(self):
        s=make_session()
        s.request(H.DOWN,1.1,usage=4)
        s.complete(OK,1.2)
        with self.assertRaises(CommonCycleError):
            HIDCommonCycle(s,HIDOrderedOwnership(),Q.INFO,epoch=1)

    def test_reject_pending_hid_request(self):
        s=make_session()
        s.request(H.RENEW,1.2)
        with self.assertRaises(CommonCycleError):
            HIDCommonCycle(s,HIDOrderedOwnership(),Q.INFO,epoch=1)

    def test_reject_invalid_epoch_and_query(self):
        s=make_session()
        o=HIDOrderedOwnership()
        for epoch,query in [(0,Q.INFO),(True,Q.INFO),(1,b"r")]:
            with self.assertRaises(ValueError):
                HIDCommonCycle(s,o,query,epoch=epoch)
        self.assertEqual(s.state,S.ACTIVE)

    def test_reject_query_before_end(self):
        s,o,c=self.make()
        with self.assertRaises(CommonCycleError):
            c.request_query(epoch=1)
        self.failed(s,o,c)

    def test_end_remote_error(self):
        s,o,c=self.make()
        c.request_end(2,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_end(b"EMUHID ERROR STALE_SESSION\n",2.1,epoch=1)
        self.failed(s,o,c)

    def test_end_wrong_response(self):
        s,o,c=self.make()
        c.request_end(2,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_end(b"EMUHID SESSION "+NEXT+b"\n",2.1,epoch=1)
        self.failed(s,o,c)

    def test_end_lease_expired(self):
        s,o,c=self.make()
        with self.assertRaises(CommonCycleError):
            c.request_end(16,epoch=1)
        self.failed(s,o,c)

    def test_end_mutated_owner_model(self):
        s,o,c=self.make()
        c.request_end(2,epoch=1)
        o.press("rogue",4)
        with self.assertRaises(CommonCycleError):
            c.accept_end(OK,2.1,epoch=1)
        self.failed(s,o,c)

    def test_duplicate_end_faults(self):
        s,o,c=self.make()
        self.end(c)
        with self.assertRaises(CommonCycleError):
            c.accept_end(OK,2.2,epoch=1)
        self.failed(s,o,c,end=True)

    def test_incomplete_capture_faults(self):
        s,o,c=self.make(Q.LCD_SCREEN)
        self.end(c)
        c.request_query(epoch=1)
        c.feed_query(SCREEN[:-2],epoch=1)
        with self.assertRaises(CommonCycleError):
            c.finish_query(epoch=1)
        self.failed(s,o,c,end=True)

    def test_unexpected_hid_during_query_faults(self):
        s,o,c=self.make()
        self.end(c)
        c.request_query(epoch=1)
        with self.assertRaises(CommonCycleError):
            c.feed_query(OK,epoch=1)
        self.failed(s,o,c,end=True)

    def test_interleaved_begin_before_query_faults(self):
        s,o,c=self.make()
        self.end(c)
        s.request(H.BEGIN,3)
        with self.assertRaises(CommonCycleError):
            c.request_query(epoch=1)
        self.failed(s,o,c,end=True)

    def test_replacement_same_token_faults(self):
        s,o,c=self.make()
        self.query(c)
        c.request_begin(20,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_begin(b"EMUHID SESSION "+TOKEN+b"\n",20.1,epoch=1)
        self.failed(s,o,c,end=True)

    def test_replacement_changed_boot_faults(self):
        s,o,c=self.make()
        self.query(c)
        c.request_begin(20,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_begin(b"EMUHID SESSION 9F13A621B39C045E0000000000000002\n",20.1,epoch=1)
        self.failed(s,o,c,end=True)

    def test_replacement_busy_is_terminal_no_retry(self):
        s,o,c=self.make()
        self.query(c)
        c.request_begin(20,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_begin(b"EMUHID ERROR BUSY\n",20.1,epoch=1)
        self.failed(s,o,c,end=True)
        with self.assertRaises(CommonCycleError):
            c.request_begin(21,epoch=1)

    def test_replacement_late_ack_faults(self):
        s,o,c=self.make()
        self.query(c)
        c.request_begin(20,epoch=1)
        with self.assertRaises(CommonCycleError):
            c.accept_begin(b"EMUHID SESSION "+NEXT+b"\n",35,epoch=1)
        self.failed(s,o,c,end=True)

    def test_epoch_mismatch_prevents_transfer(self):
        s,o,c=self.make()
        self.query(c)
        self.begin(c)
        with self.assertRaises(CommonCycleError):
            c.transfer(100.2,epoch=2)
        self.failed(s,o,c,end=True,begin=True)

    def test_abort_at_each_boundary(self):
        for n in range(7):
            s,o,c=self.make()
            actions=[
                lambda:c.request_end(2,epoch=1),
                lambda:c.accept_end(OK,2.1,epoch=1),
                lambda:c.request_query(epoch=1),
                lambda:(c.feed_query(INFO,epoch=1),c.finish_query(epoch=1)),
                lambda:c.request_begin(20,epoch=1),
                lambda:c.accept_begin(b"EMUHID SESSION "+NEXT+b"\n",20.1,epoch=1),
            ]
            for action in actions[:n]:
                action()
            c.abort("stop or close")
            c.abort("second reason")
            self.failed(s,o,c,end=n>=2,begin=n>=6)
            self.assertEqual(c.fault,"stop or close")
            with self.assertRaises(CommonCycleError):
                c.transfer(100.2,epoch=1)

    def test_transfer_requires_complete_cycle(self):
        s,o,c=self.make()
        self.query(c)
        with self.assertRaises(CommonCycleError):
            c.transfer(100.2,epoch=1)
        self.failed(s,o,c,end=True)

    def test_replacement_lease_changed_before_transfer(self):
        s,o,c=self.make()
        self.query(c)
        self.begin(c)
        s.request(H.DOWN,100.2,usage=4)
        s.complete(OK,100.3)
        with self.assertRaises(CommonCycleError):
            c.transfer(100.4,epoch=1)
        self.failed(s,o,c,end=True,begin=True)

    def test_expired_replacement_before_transfer(self):
        s,o,c=self.make()
        self.query(c)
        self.begin(c)
        with self.assertRaises(CommonCycleError):
            c.transfer(115,epoch=1)
        self.failed(s,o,c,end=True,begin=True)

    def test_external_token_swap_before_transfer(self):
        s,o,c=self.make()
        self.query(c)
        self.begin(c)
        s.request(H.END,100.2)
        s.complete(OK,100.3)
        s.request(H.BEGIN,100.4)
        s.complete(b"EMUHID SESSION 8F13A621B39C045E0000000000000003\n",100.5)
        with self.assertRaises(CommonCycleError):
            c.transfer(100.6,epoch=1)
        self.failed(s,o,c,end=True,begin=True)

    def test_sequential_cycles_and_backward_token_rejected(self):
        s,o,c=self.make()
        self.query(c)
        self.begin(c)
        r=c.transfer(100.2,epoch=1)
        d=HIDCommonCycle(s,r.ownership,Q.INFO,epoch=2)
        self.assertEqual(d.request_end(101,epoch=2),b"H E "+NEXT)
        d.accept_end(OK,101.1,epoch=2)
        d.request_query(epoch=2)
        d.feed_query(INFO,epoch=2)
        d.finish_query(epoch=2)
        d.request_begin(110,epoch=2)
        with self.assertRaises(CommonCycleError):
            d.accept_begin(b"EMUHID SESSION "+TOKEN+b"\n",110.1,epoch=2)
        self.failed(s,r.ownership,d,end=True)

    def test_stale_epoch_during_query(self):
        s,o,c=self.make()
        self.end(c)
        c.request_query(epoch=1)
        with self.assertRaises(CommonCycleError):
            c.feed_query(INFO,epoch=2)
        self.failed(s,o,c,end=True)
