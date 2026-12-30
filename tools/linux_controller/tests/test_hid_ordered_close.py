"""E2.4-B3.4-A: irreversible close barrier, END ACK, local worker lifecycle."""
import unittest
import test_hid_ordered_serialclient as previous
from mac3_controller.core.client import HIDFocusState as F, ORDERED_CLOSE_TIMEOUT, ORDERED_SUSPEND_TIMEOUT
from mac3_controller.core.hid_ownership import HIDOwnershipError
from mac3_controller.core.models import TransportState as T
from mac3_controller.inputs import InputEngine, OrderedCloseState as C
from mac3_controller.profile import Mac3Profile


class TestOrderedClose(unittest.TestCase):
    setUp = previous.TestOrderedSerialClient.setUp
    cleanup_clients = previous.TestOrderedSerialClient.cleanup_clients
    make = previous.TestOrderedSerialClient.make
    submit = previous.TestOrderedSerialClient.submit
    eventually = previous.TestOrderedSerialClient.eventually
    snapshot = previous.TestOrderedSerialClient.snapshot
    drained = previous.TestOrderedSerialClient.drained

    def engine(self, **kw):
        c, tr = self.make(**kw)
        return InputEngine(c, Mac3Profile(), [], ordered_keyboard=True), c, tr

    def poll_until(self, e, expected):
        def ready():
            e.poll()
            return e.ordered_close_state is expected
        self.eventually(ready)

    def test_ordered_close_empty_waits_for_end_ack(self):
        e, c, tr = self.engine()
        old = e.keyboard
        tr.block = b"E"
        e.begin_ordered_close()
        self.assertTrue(tr.entered.wait(2))
        self.assertEqual(e.ordered_close_state, C.END_PENDING)
        self.assertFalse(e.enabled)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertFalse(c.closed.is_set())
        with self.assertRaises(ValueError):
            old.tap("A")
        with self.assertRaises(HIDOwnershipError):
            c.hid_resume(self.snapshot(c).focus_epoch)
        e.begin_ordered_close()
        e.focus(True)
        e.poll()
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])
        self.assertFalse(e.focused)
        tr.gate.set()
        self.poll_until(e, C.END_ACKNOWLEDGED)
        self.assertTrue(c.ordered_end_acknowledged)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(c.state, T.DISCONNECTED)
        self.assertTrue(e.stopped)
        self.assertEqual(e.warnings, [])
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])

    def test_ordered_close_drains_projected_down_and_discards_unsent(self):
        e, c, tr = self.engine()
        tr.block = b"D"
        e.keyboard.hold("A", "pad")
        self.assertTrue(tr.entered.wait(2))
        e.keyboard.tap("B")
        e.begin_ordered_close()
        self.assertEqual(e.ordered_close_state, C.DRAINING)
        self.assertFalse(e.enabled)
        self.assertNotIn(b"E", tr.ops())
        tr.gate.set()
        self.poll_until(e, C.END_ACKNOWLEDGED)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])
        self.assertEqual(tr.ops(), [b"?", b"B", b"D", b"U", b"E"])

    def test_ordered_close_takeover_layout_barrier(self):
        e, c, tr = self.engine()
        e.keyboard.toggle("Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"U"
        token = e.begin_layout_change()
        self.assertTrue(tr.entered.wait(2))
        e.begin_ordered_close()
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        with self.assertRaises(ValueError):
            e.finish_layout_change(token)
        e.abort_layout_change(token)
        e.focus(True)
        self.assertFalse(e.enabled)
        tr.gate.set()
        self.poll_until(e, C.END_ACKNOWLEDGED)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])

    def test_ordered_close_from_suspended_focus(self):
        e, c, tr = self.engine()
        e.focus(False)
        self.assertEqual(self.snapshot(c).focus_state, F.SUSPENDED)
        e.begin_ordered_close()
        self.poll_until(e, C.END_ACKNOWLEDGED)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])

    def test_ordered_close_reject_end_error(self):
        e, c, tr = self.engine()
        tr.fail = b"E"
        e.begin_ordered_close()
        self.poll_until(e, C.FAILED)
        self.assertTrue(c.closed.wait(2))
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertTrue(e.warnings)
        self.assertFalse(e.enabled)
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])
        e.begin_ordered_close()
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])

    def test_ordered_close_release_failure_no_end(self):
        e, c, tr = self.engine()
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.fail = b"U"
        e.begin_ordered_close()
        self.poll_until(e, C.FAILED)
        self.assertTrue(c.closed.wait(2))
        self.assertNotIn(b"E", tr.ops())
        self.assertFalse(c.ordered_end_acknowledged)

    def test_ordered_close_drain_deadline_no_end(self):
        e, c, tr = self.engine()
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        e.begin_ordered_close()
        self.assertTrue(tr.entered.wait(2))
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT + .01)
        e.poll()
        self.assertEqual(e.ordered_close_state, C.FAILED)
        tr.gate.set()
        self.assertTrue(c.closed.wait(2))
        self.assertNotIn(b"E", tr.ops())

    def test_ordered_close_end_deadline_late_ack_cannot_revive(self):
        e, c, tr = self.engine()
        tr.block = b"E"
        e.begin_ordered_close()
        self.assertTrue(tr.entered.wait(2))
        self.clock.advance(ORDERED_CLOSE_TIMEOUT + .01)
        e.poll()
        self.assertEqual(e.ordered_close_state, C.FAILED)
        self.assertFalse(c.ordered_end_acknowledged)
        tr.gate.set()
        self.assertTrue(c.closed.wait(2))
        e.poll()
        self.assertEqual(e.ordered_close_state, C.FAILED)
        self.assertFalse(c.ordered_end_acknowledged)

    def test_ordered_close_forced_stop_while_end_pending(self):
        e, c, tr = self.engine()
        tr.block = b"E"
        e.begin_ordered_close()
        self.assertTrue(tr.entered.wait(2))
        e.shutdown()
        self.assertEqual(e.ordered_close_state, C.FAILED)
        tr.gate.set()
        self.assertTrue(c.closed.wait(2))
        self.assertFalse(c.ordered_end_acknowledged)
        e.poll()
        self.assertEqual(e.ordered_close_state, C.FAILED)

    def test_ordered_close_before_begin_does_not_negotiate(self):
        e, c, tr = self.engine(activate=False)
        e.begin_ordered_close()
        self.assertEqual(e.ordered_close_state, C.FAILED)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(tr.ops(), [])
        self.assertFalse(c.ordered_end_acknowledged)

    def test_ordered_close_ack_separate_from_local_close_failure(self):
        e, c, tr = self.engine()
        original_close = tr.close
        def close_failure():
            original_close()
            raise OSError("injected local close failure")
        tr.close = close_failure
        e.begin_ordered_close()
        self.poll_until(e, C.END_ACKNOWLEDGED)
        self.assertTrue(c.closed.wait(2))
        self.assertEqual(c.state, T.ERROR)
        self.assertTrue(c.ordered_end_acknowledged)
        self.assertEqual(e.ordered_close_state, C.END_ACKNOWLEDGED)
        self.assertEqual(tr.close_calls, 1)

    def test_ordered_close_core_deadline_even_without_controller_poll(self):
        e, c, tr = self.engine()
        tr.block = b"E"
        e.begin_ordered_close()
        self.assertTrue(tr.entered.wait(2))
        self.clock.advance(ORDERED_CLOSE_TIMEOUT + .01)
        tr.gate.set()
        self.assertTrue(c.closed.wait(2))
        self.poll_until(e, C.FAILED)
        self.assertFalse(c.ordered_end_acknowledged)

    def test_ordered_close_core_no_resume_before_end_is_queued(self):
        c, tr = self.make()
        epoch = c.hid_begin_close(epoch=0)
        self.assertEqual(self.snapshot(c).focus_state, F.SUSPENDED)
        self.assertEqual(tr.ops(), [b"?", b"B"])
        with self.assertRaises(HIDOwnershipError):
            c.hid_resume(epoch)
        self.assertEqual(c.hid_begin_close(epoch=epoch), epoch)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertEqual(tr.ops(), [b"?", b"B"])
