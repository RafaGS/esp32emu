"""Managed capture presentation and real worker; no Tk or hardware required."""
import time
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import test_hid_common_cycle_worker as previous
from mac3_controller.core.client import HIDFocusState as F
from mac3_controller.core.models import OperationState as S, TransportState as T
from mac3_controller.core.managed_console_receiver import ScreenReply
from mac3_controller.inputs import InputEngine, OrderedCloseState as C
from mac3_controller.managed_capture import screen_reply_to_frame
from mac3_controller.profile import Mac3Profile


class TestManagedCaptureInputEngine(unittest.TestCase):
    make=previous.TestCommonCycleWorker.make
    wait=previous.TestCommonCycleWorker.wait
    eventually=previous.TestCommonCycleWorker.eventually

    def engine(self, *, enabled=True, activate=True, **kwargs):
        c,tr=self.make(activate=activate,**kwargs)
        e=InputEngine(c,Mac3Profile(),[],ordered_keyboard=True,managed_capture=enabled)
        return e,c,tr

    def poll_until(self,e,condition):
        until=time.monotonic()+3
        while not condition():
            e.poll()
            self.assertLess(time.monotonic(),until)
            time.sleep(.002)
        e.poll()

    def test_opt_in_required(self):
        e,c,tr=self.engine(enabled=False)
        self.assertFalse(e.capture_enabled)
        with self.assertRaises(ValueError):
            e.capture()
        self.assertEqual(tr.commands,[b"H ?",b"H B"])
        with self.assertRaises(TypeError):
            InputEngine(c,Mac3Profile(),[],ordered_keyboard=True,managed_capture=1)

    def test_no_capture_before_begin(self):
        e,c,tr=self.engine(activate=False)
        self.assertFalse(e.capture_enabled)
        with self.assertRaises(ValueError):
            e.capture()
        self.assertEqual(tr.commands,[b"H ?"])

    def test_capture_releases_then_rotates_then_resumes(self):
        e,c,tr=self.engine()
        old=e.keyboard
        old.hold("A","gui")
        self.eventually(lambda:c.hid_ownership_snapshot().confirmed=={4})
        t=e.capture()
        self.assertFalse(e.enabled)
        self.assertFalse(e.capture_enabled)
        self.assertIsNone(t.frame)
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertTrue(t.temporary_end_acknowledged)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertTrue(e.enabled)
        self.assertTrue(e.valid_capture)
        self.assertIsNot(e.keyboard,old)
        self.assertEqual(t.frame.machine_id,"mac3")
        self.assertEqual(t.frame.pixels,b"\x00\x00\x08")
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H D "+previous.TOKEN+b" 04",
                         b"H U "+previous.TOKEN+b" 04",b"H E "+previous.TOKEN,b"s",b"H B"])
        with self.assertRaises(ValueError):
            old.tap("B")
        e.keyboard.tap("B")
        self.eventually(lambda:b"H U "+previous.NEXT+b" 05" in tr.commands)

    def test_lcd_capture(self):
        e,c,tr=self.engine()
        t=e.capture(lcd=True)
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertIn(b"L",tr.commands)
        self.assertNotIn(b"s",tr.commands)

    def test_focus_loss_during_drain_does_not_resume(self):
        e,c,tr=self.engine()
        e.keyboard.hold("A","gui")
        self.eventually(lambda:c.hid_ownership_snapshot().confirmed=={4})
        tr.block_on=b"H U "+previous.TOKEN+b" 04"
        t=e.capture()
        self.assertTrue(tr.entered.wait(3))
        e.focus(False)
        e.poll()
        self.assertFalse(e.enabled)
        self.assertNotIn(b"s",tr.commands)
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertFalse(e.enabled)
        self.assertEqual(c.hid_ownership_snapshot().focus_state,F.SUSPENDED)
        e.focus(True)
        self.assertTrue(e.enabled)

    def test_focus_regain_during_rotation_does_not_resume_early(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        e.focus(False)
        e.focus(True)
        self.assertFalse(e.enabled)
        self.assertFalse(t.done.is_set())
        self.assertEqual(c.hid_ownership_snapshot().focus_state,F.ROTATING)
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertTrue(e.enabled)

    def test_competing_capture_layout_mouse_text_blocked(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        for f,args in [(e.capture,()),(e.begin_layout_change,()),
                       (e.keyboard.tap,("A",)),(e.keyboard.text,("x",)),
                       (e.mouse.move,(1,1))]:
            with self.assertRaises(ValueError):
                f(*args)
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(tr.commands.count(b"s"),1)

    def test_cancel_view_does_not_abort_or_retry_worker(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        t.cancel()
        self.assertFalse(t.done.is_set())
        self.assertFalse(t._worker.cancelled.is_set())
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertIsNone(t.frame)
        self.assertTrue(e.enabled)
        self.assertTrue(e.valid_capture)
        self.assertEqual(tr.commands.count(b"H B"),2)

    def test_cancel_view_before_admission_is_view_only(self):
        e,c,tr=self.engine()
        t=e.capture()
        t.cancel()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertIsNone(t.frame)
        self.assertTrue(e.enabled)

    def test_close_before_capture_admission_gracefully_ends(self):
        e,c,tr=self.engine()
        t=e.capture()
        e.begin_ordered_close()
        self.poll_until(e,lambda:t.done.is_set() and e.ordered_close_state is C.END_ACKNOWLEDGED)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertIsNone(t.frame)
        self.assertTrue(c.ordered_end_acknowledged)
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H E "+previous.TOKEN])

    def test_close_during_rotation_is_terminal_and_waits_worker(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        e.begin_ordered_close()
        e.poll()
        self.assertEqual(e.ordered_close_state,C.FAILED)
        self.assertFalse(t.done.is_set())
        self.assertFalse(c.ordered_end_acknowledged)
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertIsNone(t.frame)
        self.assertTrue(c.closed.wait(3))
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertEqual(tr.commands[-1],b"s")

    def test_close_after_worker_success_before_publication(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        tr.gate.set()
        self.assertTrue(t._worker.done.wait(3))
        self.assertFalse(t.done.is_set())
        e.begin_ordered_close()
        self.poll_until(e,lambda:t.done.is_set() and e.ordered_close_state is C.END_ACKNOWLEDGED)
        self.assertIsNone(t.frame)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertTrue(c.ordered_end_acknowledged)
        self.assertEqual(tr.commands[-1],b"H E "+previous.NEXT)

    def test_known_remote_error_remains_usable(self):
        e,c,tr=self.engine()
        tr.overrides[b"s"]=b"EMUSCREEN ERROR presenter busy\n"
        t=e.capture()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertTrue(e.enabled)
        self.assertFalse(e.valid_capture)
        self.assertTrue(e.warnings)
        self.assertEqual(c.state,T.CONNECTED)

    def test_uncertain_reply_never_resumes(self):
        e,c,tr=self.engine()
        tr.overrides[b"s"]=previous.SCREEN+previous.OK
        t=e.capture()
        self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertFalse(e.enabled)
        self.assertTrue(e.stopped)
        self.assertFalse(e.valid_capture)
        self.assertIsNone(t.frame)
        self.assertEqual(tr.commands[-1],b"s")

    def test_local_busy_retries_only_before_wire(self):
        e,c,tr=self.engine()
        actual=c.submit_suspended_common
        rejected=SimpleNamespace(result=SimpleNamespace(state=S.REJECTED,
                        detail="Managed console busy",write_attempted=False))
        calls=[]
        def submit(q,*,epoch):
            calls.append((q,epoch))
            return rejected if len(calls)==1 else actual(q,epoch=epoch)
        with patch.object(c,"submit_suspended_common",side_effect=submit) as mock:
            t=e.capture()
            self.poll_until(e,t.done.is_set)
            self.assertEqual(mock.call_count,2)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertEqual(tr.commands.count(b"s"),1)

    def test_admission_timeout_aborts_without_wire_capture(self):
        e,c,tr=self.engine()
        rejected=SimpleNamespace(result=SimpleNamespace(state=S.REJECTED,
                        detail="Managed console busy",write_attempted=False))
        with patch.object(c,"submit_suspended_common",return_value=rejected), \
             patch("mac3_controller.inputs.MANAGED_CAPTURE_ADMISSION_TIMEOUT",.05):
            t=e.capture()
            self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertTrue(e.stopped)
        self.assertNotIn(b"s",tr.commands)

    def test_local_render_failure_does_not_poison_confirmed_lease(self):
        e,c,tr=self.engine()
        with patch("mac3_controller.inputs.screen_reply_to_frame",side_effect=ValueError("pixels")):
            t=e.capture()
            self.poll_until(e,t.done.is_set)
        self.assertEqual(t.result.state,S.FAILED)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertTrue(e.enabled)
        self.assertFalse(e.valid_capture)

    def test_layout_barrier_prevents_capture(self):
        e,c,tr=self.engine()
        token=e.begin_layout_change()
        self.assertFalse(e.capture_enabled)
        with self.assertRaises(ValueError):
            e.capture()
        self.poll_until(e,lambda:e.layout_ready(token))
        e.finish_layout_change(token)
        self.assertTrue(e.capture_enabled)

    def test_shutdown_mid_rotation_does_not_publish_frame(self):
        e,c,tr=self.engine()
        tr.block_on=b"s"
        t=e.capture()
        self.poll_until(e,tr.entered.is_set)
        e.shutdown()
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertTrue(e.stopped)
        self.assertIsNone(t.frame)
        self.assertEqual(t.result.state,S.FAILED)

    def test_rgb565_and_repeat(self):
        raw=bytes.fromhex("f80007e0001fffff")
        frame=screen_reply_to_frame(ScreenReply(2,2,2,raw),"other")
        self.assertEqual((frame.width,frame.height,frame.machine_id),(2,4,"other"))
        first=bytes.fromhex("ff000000ff00")
        second=bytes.fromhex("0000ffffffff")
        self.assertEqual(frame.pixels,first*2+second*2)

    def test_invalid_frame_geometry(self):
        for reply in [ScreenReply(1,1,1,b""),ScreenReply(1,2048,2,b""),
                      ScreenReply(0,1,1,b""),ScreenReply(True,1,1,b"xx")]:
            with self.assertRaises(ValueError):
                screen_reply_to_frame(reply,"other")
