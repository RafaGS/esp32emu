"""E2.4-B3.3: managed layout uses the existing confirmed-empty focus barrier."""
import unittest
import test_hid_ordered_serialclient as previous
from mac3_controller.core.client import HIDFocusState as F, ORDERED_SUSPEND_TIMEOUT
from mac3_controller.inputs import InputEngine
from mac3_controller.profile import Mac3Profile


class TestLayoutBarrier(unittest.TestCase):
    setUp = previous.TestOrderedSerialClient.setUp
    cleanup_clients = previous.TestOrderedSerialClient.cleanup_clients
    make = previous.TestOrderedSerialClient.make
    submit = previous.TestOrderedSerialClient.submit
    eventually = previous.TestOrderedSerialClient.eventually
    snapshot = previous.TestOrderedSerialClient.snapshot
    drained = previous.TestOrderedSerialClient.drained
    wait_closed = previous.TestOrderedSerialClient.wait_closed

    def engine(self, **kw):
        c, tr = self.make(**kw)
        return InputEngine(c, Mac3Profile(), [], ordered_keyboard=True), c, tr

    def test_layout_barrier_wait_for_ack_and_commit(self):
        e, c, tr = self.engine()
        old = e.keyboard
        old.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        token = e.begin_layout_change()
        self.assertTrue(tr.entered.wait(2))
        self.assertFalse(e.enabled)
        self.assertFalse(e.layout_ready(token))
        with self.assertRaises(ValueError):
            e.finish_layout_change(token)
        with self.assertRaises(ValueError):
            e.begin_layout_change()
        with self.assertRaises(ValueError):
            old.tap("B")
        tr.gate.set()
        self.eventually(lambda: e.layout_ready(token))
        e.poll()
        self.assertFalse(e.enabled)
        self.assertEqual(self.snapshot(c).focus_state, F.SUSPENDED)
        e.finish_layout_change(token)
        self.assertTrue(e.enabled)
        self.assertIsNot(e.keyboard, old)
        with self.assertRaises(ValueError):
            old.tap("B")
        e.keyboard.tap("B")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4), (b"D", 5), (b"U", 5)])

    def test_layout_barrier_focus_return_cannot_resume_early(self):
        e, c, tr = self.engine()
        e.keyboard.toggle("Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"U"
        token = e.begin_layout_change()
        self.assertTrue(tr.entered.wait(2))
        e.focus(False)
        e.focus(True)
        self.assertFalse(e.enabled)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        tr.gate.set()
        self.eventually(lambda: e.layout_ready(token))
        e.poll()
        self.assertFalse(e.enabled)
        e.finish_layout_change(token)
        self.assertTrue(e.enabled)
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])

    def test_layout_barrier_commit_while_blurred(self):
        e, c, tr = self.engine()
        old = e.keyboard
        token = e.begin_layout_change()
        e.focus(False)
        self.assertTrue(e.layout_ready(token))
        e.finish_layout_change(token)
        self.assertFalse(e.enabled)
        self.assertIs(e.keyboard, old)
        self.assertEqual(self.snapshot(c).focus_state, F.SUSPENDED)
        e.focus(True)
        self.assertTrue(e.enabled)
        self.assertIsNot(e.keyboard, old)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)

    def test_layout_barrier_stale_token_cannot_commit_or_abort(self):
        e, c, tr = self.engine()
        first = e.begin_layout_change()
        e.finish_layout_change(first)
        second = e.begin_layout_change()
        with self.assertRaises(ValueError):
            e.finish_layout_change(first)
        e.abort_layout_change(first)
        self.assertTrue(e.layout_ready(second))
        self.assertFalse(e.stopped)
        e.finish_layout_change(second)
        self.assertTrue(e.enabled)
        self.assertEqual(self.snapshot(c).focus_epoch, 2)

    def test_layout_barrier_failure_is_terminal(self):
        e, c, tr = self.engine()
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        tr.fail = b"U"
        token = e.begin_layout_change()
        self.assertTrue(tr.entered.wait(2))
        tr.gate.set()
        self.wait_closed(c)
        with self.assertRaises(ValueError):
            e.layout_ready(token)
        self.assertTrue(e.stopped)
        self.assertFalse(e.enabled)

    def test_layout_barrier_timeout_even_with_focus_changes(self):
        e, c, tr = self.engine()
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        token = e.begin_layout_change()
        self.assertTrue(tr.entered.wait(2))
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT * .75)
        e.focus(False)
        e.focus(True)
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT * .5)
        tr.gate.set()
        self.wait_closed(c)
        with self.assertRaises(ValueError):
            e.layout_ready(token)
        self.assertFalse(e.enabled)

    def test_layout_barrier_cancel_is_terminal(self):
        e, c, tr = self.engine()
        token = e.begin_layout_change()
        e.abort_layout_change(token)
        self.wait_closed(c)
        self.assertTrue(e.stopped)
        self.assertFalse(e.enabled)
        with self.assertRaises(ValueError):
            e.finish_layout_change(token)
