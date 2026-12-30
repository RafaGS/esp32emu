"""Compound cycle on the actual serial worker, with a scripted transport."""
import threading
import time
import unittest
from unittest.mock import patch

from mac3_controller.core.client import SerialClient, HIDFocusState as F
from mac3_controller.core.hid_ownership import HIDOwnershipError
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.managed_console_receiver import (
    CommonQuery as Q, InfoReply, ScreenReply, RemoteCaptureError,
)
from mac3_controller.core.models import (
    OperationState as S, TransportState as T, TransportConfig,
)

BOOT=b"8F13A621B39C045E"
TOKEN=BOOT+b"0000000000000001"
NEXT=BOOT+b"0000000000000002"
THIRD=BOOT+b"0000000000000003"
OK=b"EMUHID OK\n"
INFO=b"EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 100\n"
SCREEN=b"\nEMUSCREEN 1 1 1\nAAE=\nEMUSCREEN END\n"


class Clock:
    def __init__(self):
        self.now=100.0
        self.lock=threading.Lock()

    def __call__(self):
        with self.lock:
            return self.now

    def advance(self,n):
        with self.lock:
            self.now+=n


class Transport:
    def __init__(self):
        self.owner=None
        self.commands=[]
        self.command_times=[]
        self.pending=bytearray()
        self.reply=b""
        self.last=None
        self.close_calls=0
        self.read_size=4096
        self.write_size=4096
        self.block_on=None
        self.entered=threading.Event()
        self.gate=threading.Event()
        self.overrides={}
        self.session_id=0
        self.token=None
        self.held=set()
        self.fail_prefix=None
        self.clock=None

    def open(self):
        self.owner=threading.get_ident()

    def check(self):
        assert self.owner==threading.get_ident()

    def close(self):
        self.check()
        self.close_calls+=1

    def write(self,data):
        self.check()
        if self.fail_prefix is not None and data.startswith(self.fail_prefix):
            return 0
        n=min(len(data),self.write_size)
        self.pending.extend(data[:n])
        if self.pending.endswith(b"\n"):
            cmd=bytes(self.pending).rstrip(b"\r\n")
            self.pending.clear()
            self.commands.append(cmd)
            self.command_times.append(time.monotonic())
            self.last=cmd
            if cmd==b"H ?":
                reply=b"EMUHID VERSION 1 MANAGED\n"
            elif cmd==b"H B":
                assert self.token is None
                self.session_id+=1
                self.token=BOOT+f"{self.session_id:016X}".encode()
                reply=b"EMUHID SESSION "+self.token+b"\n"
            elif cmd in (b"i",b"s",b"L"):
                assert self.token is None and not self.held
                reply=INFO if cmd==b"i" else SCREEN
                if self.clock:
                    self.clock.advance(30)
            else:
                fields=cmd.split()
                assert fields[0]==b"H" and fields[2]==self.token
                if fields[1]==b"D":
                    self.held.add(fields[3])
                elif fields[1]==b"U":
                    self.held.discard(fields[3])
                elif fields[1]==b"E":
                    assert not self.held
                    self.token=None
                reply=OK
            self.reply=self.overrides.get(cmd,reply)
        return n

    def read(self,size):
        self.check()
        if self.block_on is not None and self.last==self.block_on and self.reply:
            self.entered.set()
            assert self.gate.wait(4)
            self.block_on=None
        n=min(size,self.read_size)
        out,self.reply=self.reply[:n],self.reply[n:]
        return out

    def poll(self):
        return self.read(4096)


class TestCommonCycleWorker(unittest.TestCase):
    def make(self, *, ordered=True, activate=True, separator=b"\n", gap=0):
        tr=Transport()
        c=SerialClient(tr,TransportConfig(115200,False,False,
                       command_separator=separator,inter_command_delay_s=gap),
                       managed_hid=True,ordered_hid=ordered,stream_boundary_confirmed=True)
        def cleanup():
            tr.gate.set()
            c.stop()
            self.assertTrue(c.closed.wait(5))
            c.thread.join(1)
            self.assertEqual(tr.close_calls,1)
        self.addCleanup(cleanup)
        c.start()
        self.assertTrue(c.ready.wait(3))
        self.wait(c.submit_hid(H.CAPABILITIES),S.ACKNOWLEDGED)
        if activate:
            self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        return c,tr

    def wait(self,t,state):
        self.assertTrue(t.done.wait(4))
        self.assertEqual(t.result.state,state,t.result)
        return t

    def eventually(self,condition):
        until=time.monotonic()+3
        while not condition():
            self.assertLess(time.monotonic(),until)
            time.sleep(.002)

    def suspend(self,c,epoch=None):
        e=c.hid_suspend(epoch=epoch)
        self.eventually(lambda:c.hid_ownership_snapshot().focus_state is F.SUSPENDED)
        self.eventually(lambda:c.active is None or c.active.done.is_set())
        return e

    def success(self,c,t,reply_type=InfoReply,state=S.ACKNOWLEDGED):
        self.wait(t,state)
        self.assertTrue(t.temporary_end_acknowledged)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertIsInstance(t.common_response,reply_type)
        snap=c.hid_ownership_snapshot()
        self.assertEqual(snap.focus_state,F.SUSPENDED)
        self.assertFalse(snap.accepting)
        self.assertEqual(snap.confirmed,frozenset())
        self.assertEqual(snap.desired,frozenset())
        self.assertIsNone(snap.fault)
        self.assertEqual(c.state,T.CONNECTED)

    def failed(self,c,t,*,end=False,begin=False):
        self.wait(t,S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertEqual(c.state,T.ERROR)
        self.assertEqual(t.temporary_end_acknowledged,end)
        self.assertEqual(t.replacement_begin_acknowledged,begin)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertIsNone(t.common_response)
        snap=c.hid_ownership_snapshot()
        self.assertEqual(snap.focus_state,F.TERMINAL)
        self.assertFalse(snap.accepting)
        self.assertIsNone(snap.confirmed)

    def test_release_rotate_resume_and_permanent_end(self):
        c,tr=self.make()
        c.hid_press("gui",4)
        self.eventually(lambda:c.hid_ownership_snapshot().confirmed=={4})
        e=self.suspend(c)
        old=c._ownership
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.success(c,t)
        self.assertIsNot(c._ownership,old)
        self.assertIsNone(old.confirmed)
        self.assertEqual(t.result.bytes_written,len(b"H E "+TOKEN+b"\ni\nH B\n"))
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H D "+TOKEN+b" 04",
                         b"H U "+TOKEN+b" 04",b"H E "+TOKEN,b"i",b"H B"])
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("gui",5,epoch=e)
        self.assertTrue(c.hid_resume(e))
        c.hid_tap("gui",5,epoch=e)
        self.eventually(lambda: b"H U "+NEXT+b" 05" in tr.commands)
        e2=self.suspend(c,e)
        c.hid_begin_close(epoch=e2)
        self.wait(c.submit_hid(H.END),S.ACKNOWLEDGED)
        self.assertTrue(c.ordered_end_acknowledged)
        self.assertEqual(tr.commands[-1],b"H E "+NEXT)

    def test_fragmented_capture_and_repeated_rotation(self):
        c,tr=self.make(separator=b"\r\n")
        e=self.suspend(c)
        tr.read_size=1
        tr.write_size=1
        t=c.submit_suspended_common(Q.MACHINE_SCREEN,epoch=e)
        self.success(c,t,ScreenReply)
        self.assertEqual(t.common_response.rgb565_be,b"\x00\x01")
        t2=c.submit_suspended_common(Q.LCD_SCREEN,epoch=e)
        self.success(c,t2,ScreenReply)
        self.assertEqual(tr.token,THIRD)
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H E "+TOKEN,b"s",
                         b"H B",b"H E "+NEXT,b"L",b"H B"])

    def test_capture_longer_than_lease_no_renewal_mid_cycle(self):
        clock=Clock()
        with patch("mac3_controller.core.client.monotonic",clock):
            c,tr=self.make()
            tr.clock=clock
            e=self.suspend(c)
            t=c.submit_suspended_common(Q.MACHINE_SCREEN,epoch=e)
            self.success(c,t,ScreenReply)
            self.assertEqual(tr.commands,[b"H ?",b"H B",b"H E "+TOKEN,b"s",b"H B"])
            clock.advance(1.1)
            self.eventually(lambda:b"H P "+NEXT in tr.commands)

    def test_invalid_or_active_epoch_rejection(self):
        c,tr=self.make()
        self.wait(c.submit_suspended_common(Q.INFO,epoch=0),S.REJECTED)
        e=self.suspend(c)
        for q,epoch in [(Q.INFO,0),(Q.INFO,True),(b"r",e)]:
            self.wait(c.submit_suspended_common(q,epoch=epoch),S.REJECTED)
        self.assertTrue(c.hid_resume(e))
        self.wait(c.submit_suspended_common(Q.INFO,epoch=e),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_nonordered_rejection(self):
        c,tr=self.make(ordered=False)
        self.wait(c.submit_suspended_common(Q.INFO,epoch=1),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_draining_rejection(self):
        c,tr=self.make()
        c.hid_press("gui",4)
        self.eventually(lambda:c.hid_ownership_snapshot().confirmed=={4})
        tr.block_on=b"H U "+TOKEN+b" 04"
        e=c.hid_suspend()
        self.assertTrue(tr.entered.wait(3))
        self.assertEqual(c.hid_ownership_snapshot().focus_state,F.DRAINING)
        self.wait(c.submit_suspended_common(Q.INFO,epoch=e),S.REJECTED)
        tr.gate.set()
        self.eventually(lambda:c.hid_ownership_snapshot().focus_state is F.SUSPENDED)

    def test_all_competing_operations_blocked_during_rotation(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"s"
        t=c.submit_suspended_common(Q.MACHINE_SCREEN,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        self.assertEqual(c.hid_ownership_snapshot().focus_state,F.ROTATING)
        self.assertFalse(c.hid_resume(e))
        self.wait(c.submit_suspended_common(Q.INFO,epoch=e),S.REJECTED)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.wait(c.submit_hid(H.END),S.REJECTED)
        self.wait(c.submit_hid(H.BEGIN),S.REJECTED)
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("gui",4,epoch=e)
        self.assertIsNone(t.common_response)
        tr.gate.set()
        self.success(c,t,ScreenReply)

    def test_close_during_rotation_is_not_permanent_ack(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"s"
        t=c.submit_suspended_common(Q.MACHINE_SCREEN,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        with self.assertRaises(HIDOwnershipError):
            c.hid_begin_close(epoch=e)
        tr.gate.set()
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"s")

    def test_close_before_rotation_blocks_admission(self):
        c,tr=self.make()
        e=self.suspend(c)
        c.hid_begin_close(epoch=e)
        self.wait(c.submit_suspended_common(Q.INFO,epoch=e),S.REJECTED)
        self.wait(c.submit_hid(H.END),S.ACKNOWLEDGED)
        self.assertTrue(c.ordered_end_acknowledged)

    def test_stop_during_end_read(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"H E "+TOKEN
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        c.stop()
        tr.gate.set()
        self.failed(c,t)
        self.assertEqual(tr.commands[-1],b"H E "+TOKEN)

    def test_stop_during_query_read(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"L"
        t=c.submit_suspended_common(Q.LCD_SCREEN,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        c.stop()
        tr.gate.set()
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"L")

    def test_stop_during_begin_read_does_not_claim_ack(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"H B"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        c.stop()
        tr.gate.set()
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"H B")
        self.assertEqual(tr.token,NEXT) # remote lease may remain until expiry

    def test_ticket_cancel_during_query(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.block_on=b"i"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.assertTrue(tr.entered.wait(3))
        t.cancel()
        tr.gate.set()
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"i")

    def test_known_remote_error_recovers_but_ticket_failed(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"L"]=b"EMUSCREEN ERROR presenter busy\n"
        t=c.submit_suspended_common(Q.LCD_SCREEN,epoch=e)
        self.success(c,t,RemoteCaptureError,S.FAILED)
        self.assertTrue(c.hid_resume(e))

    def test_wrong_end_reply_prevents_query(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"H E "+TOKEN]=b"EMUHID ERROR STALE_SESSION\n"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.failed(c,t)
        self.assertEqual(tr.commands[-1],b"H E "+TOKEN)

    def test_corrupt_query_prevents_begin(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"L"]=SCREEN+OK
        t=c.submit_suspended_common(Q.LCD_SCREEN,epoch=e)
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"L")

    def test_reused_token_prevents_transfer(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"H B"]=b"EMUHID SESSION "+TOKEN+b"\n"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands[-1],b"H B")

    def test_busy_replacement_no_retry(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"H B"]=b"EMUHID ERROR BUSY\n"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.failed(c,t,end=True)
        self.assertEqual(tr.commands.count(b"H B"),2)

    def test_begin_write_failure_counts_prior_wire(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.fail_prefix=b"H B"
        t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.failed(c,t,end=True)
        self.assertTrue(t.result.write_attempted)
        self.assertEqual(t.result.bytes_written,len(b"H E "+TOKEN+b"\ni\n"))
        self.assertEqual(tr.commands[-1],b"i")

    def test_query_timeout_does_not_retry(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"i"]=b""
        with patch("mac3_controller.core.client.COMMON_INFO_TIMEOUT",0.05):
            t=c.submit_suspended_common(Q.INFO,epoch=e)
            self.failed(c,t,end=True)
        self.assertEqual(t.result.error_code,"HIDReceiveTimeout")
        self.assertEqual(tr.commands[-1],b"i")

    def test_end_timeout_prevents_query(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"H E "+TOKEN]=b""
        with patch("mac3_controller.core.client.TEMPORARY_HID_TIMEOUT",0.05):
            t=c.submit_suspended_common(Q.INFO,epoch=e)
            self.failed(c,t)
        self.assertEqual(t.result.error_code,"HIDReceiveTimeout")
        self.assertEqual(tr.commands[-1],b"H E "+TOKEN)

    def test_partial_idle_line_prevents_end(self):
        c,tr=self.make()
        e=self.suspend(c)
        with c.lock:
            c._hid_idle_line.extend(b"I (1)")
            t=c.submit_suspended_common(Q.INFO,epoch=e)
        self.failed(c,t)
        self.assertFalse(t.result.write_attempted)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_command_gap_preserved_between_stages(self):
        c,tr=self.make(gap=.025)
        e=self.suspend(c)
        self.success(c,c.submit_suspended_common(Q.INFO,epoch=e))
        self.assertGreaterEqual(tr.command_times[-2]-tr.command_times[-3],.023)
        self.assertGreaterEqual(tr.command_times[-1]-tr.command_times[-2],.023)

    def test_close_while_cycle_queued_never_sends_end(self):
        c,tr=self.make()
        e=self.suspend(c)
        with c.lock:
            t=c.submit_suspended_common(Q.INFO,epoch=e)
            with self.assertRaises(HIDOwnershipError):
                c.hid_begin_close(epoch=e)
        self.wait(t,S.REJECTED)
        self.assertTrue(c.closed.wait(3))
        self.assertFalse(t.temporary_end_acknowledged)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_cancel_while_cycle_queued_never_sends_end(self):
        c,tr=self.make()
        e=self.suspend(c)
        with c.lock:
            t=c.submit_suspended_common(Q.INFO,epoch=e)
            t.cancel()
        self.wait(t,S.REJECTED)
        self.assertTrue(c.closed.wait(3))
        self.assertFalse(t.result.write_attempted)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_replacement_timeout_no_second_begin(self):
        c,tr=self.make()
        e=self.suspend(c)
        tr.overrides[b"H B"]=b""
        with patch("mac3_controller.core.client.TEMPORARY_HID_TIMEOUT",0.05):
            t=c.submit_suspended_common(Q.INFO,epoch=e)
            self.failed(c,t,end=True)
        self.assertEqual(t.result.error_code,"HIDReceiveTimeout")
        self.assertEqual(tr.commands.count(b"H B"),2)
