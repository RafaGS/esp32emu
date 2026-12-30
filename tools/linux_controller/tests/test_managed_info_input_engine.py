"""EMUINFO shares the acknowledged managed common transaction, not the image."""
import unittest
from dataclasses import replace

import test_managed_capture_input_engine as prev
import test_hid_common_cycle_worker as cycle
from mac3_controller.core.client import HIDFocusState as F
from mac3_controller.core.managed_console_receiver import CommonQuery, InfoReply
from mac3_controller.core.models import OperationState as S
from mac3_controller.inputs import OrderedCloseState as C


class TestManagedInfoInputEngine(unittest.TestCase):
    make = prev.TestManagedCaptureInputEngine.make
    wait = prev.TestManagedCaptureInputEngine.wait
    eventually = prev.TestManagedCaptureInputEngine.eventually
    engine = prev.TestManagedCaptureInputEngine.engine
    poll_until = prev.TestManagedCaptureInputEngine.poll_until

    def test_info_requires_explicit_opt_in(self):
        e,c,tr = self.engine(enabled=False)
        self.assertFalse(e.info_enabled)
        with self.assertRaises(ValueError):
            e.request_info()
        self.assertEqual(tr.commands, [b"H ?",b"H B"])

    def test_info_drains_and_reacquires_without_image(self):
        e,c,tr = self.engine()
        old = e.keyboard
        old.hold("A", "gui")
        self.eventually(lambda:c.hid_ownership_snapshot().confirmed == {4})
        t = e.request_info()
        self.assertIs(t.query, CommonQuery.INFO)
        self.assertIsNone(t.info)
        self.poll_until(e, lambda:t.done.is_set() and e.enabled)
        self.assertEqual(t.result.state, S.ACKNOWLEDGED)
        self.assertEqual(t.info, InfoReply("Mac","running",640,480,60,0x8b,"frames 100"))
        self.assertIsNone(t.frame)
        self.assertFalse(e.valid_capture)
        self.assertTrue(t.temporary_end_acknowledged)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertIsNot(old,e.keyboard)
        self.assertEqual([x.split()[:2] for x in tr.commands],
                         [[b"H",b"?"],[b"H",b"B"],[b"H",b"D"],[b"H",b"U"],
                          [b"H",b"E"],[b"i"],[b"H",b"B"]])

    def test_info_does_not_depend_on_screen_capture_capability(self):
        e,c,tr = self.engine()
        e.profile.capabilities=replace(e.profile.capabilities,screen_capture=False)
        self.assertFalse(e.capture_enabled)
        self.assertTrue(e.info_enabled)
        t=e.request_info()
        self.poll_until(e,lambda:t.done.is_set())
        self.assertIsInstance(t.info,InfoReply)

    def test_info_and_capture_are_mutually_exclusive(self):
        e,c,tr = self.engine()
        tr.block_on=b"i"
        t=e.request_info()
        self.poll_until(e,tr.entered.is_set)
        with self.assertRaises(ValueError): e.capture()
        with self.assertRaises(ValueError): e.request_info()
        tr.gate.set()
        self.poll_until(e,lambda:t.done.is_set() and e.enabled)
        cap=e.capture()
        self.poll_until(e,lambda:cap.done.is_set() and e.enabled)
        self.assertIsNotNone(cap.frame)
        self.assertIsNone(cap.info)
        self.assertTrue(e.valid_capture)
        self.assertEqual([x for x in tr.commands if x in (b"i",b"s")],[b"i",b"s"])

    def test_cancel_hides_info_but_keeps_cycle(self):
        e,c,tr = self.engine()
        tr.block_on=b"i"
        t=e.request_info()
        self.poll_until(e,tr.entered.is_set)
        t.cancel()
        tr.gate.set()
        self.poll_until(e,lambda:t.done.is_set() and e.enabled)
        self.assertIsNone(t.info)
        self.assertEqual(t.result.state,S.ACKNOWLEDGED)
        self.assertTrue(t.replacement_begin_acknowledged)
        self.assertFalse(e.valid_capture)

    def test_focus_loss_retains_barrier(self):
        e,c,tr=self.engine()
        tr.block_on=b"i"
        t=e.request_info()
        self.poll_until(e,tr.entered.is_set)
        e.focus(False)
        tr.gate.set()
        self.poll_until(e,t.done.is_set)
        self.assertFalse(e.enabled)
        self.assertIs(c.hid_ownership_snapshot().focus_state,F.SUSPENDED)
        self.assertIsInstance(t.info,InfoReply)
        e.focus(True)
        self.poll_until(e,lambda:e.enabled)

    def test_invalid_info_never_reacquires(self):
        e,c,tr=self.engine()
        tr.overrides[b"i"]=b"EMUINFO invalid\n"
        t=e.request_info()
        self.poll_until(e,lambda:t.done.is_set())
        self.assertEqual(t.result.state,S.FAILED)
        self.assertEqual(t.result.error_code,"MANAGED_INFO_FAILED")
        self.assertIsNone(t.info)
        self.assertTrue(e.stopped)
        self.assertFalse(e.info_enabled)
        self.assertEqual(tr.commands.count(b"H B"),1)

    def test_close_during_info_drops_view_and_is_not_permanent_end(self):
        e,c,tr=self.engine()
        tr.block_on=b"i"
        t=e.request_info()
        self.poll_until(e,tr.entered.is_set)
        e.begin_ordered_close()
        self.assertIs(e.ordered_close_state,C.FAILED)
        tr.gate.set()
        self.poll_until(e,lambda:t.done.is_set() and c.closed.is_set())
        self.assertIsNone(t.info)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertFalse(e.enabled)
