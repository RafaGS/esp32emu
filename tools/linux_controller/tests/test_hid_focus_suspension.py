"""E2.4-B2: focus barrier, projected release and epoch fencing."""
import unittest

import test_hid_ordered_serialclient as previous
from mac3_controller.core.client import HIDFocusState as F, ORDERED_SUSPEND_TIMEOUT
from mac3_controller.core.hid_keyboard_adapter import OrderedKeyboardAdapter
from mac3_controller.core.hid_ordered_ownership import HIDOrderedOwnership
from mac3_controller.core.hid_ownership import HIDOwnershipError
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import OperationState as S, TransportState as T


def drain(model):
    edges = []
    while (t := model.next_transition()) is not None:
        edges.append((t.operation, t.usage))
        model.complete(t, acknowledged=True)
    return edges


class TestProjectedRelease(unittest.TestCase):
    def test_unsent_tap_revoked(self):
        m = HIDOrderedOwnership()
        m.tap("pad", 4)
        m.suspend_release()
        self.assertEqual(drain(m), [])
        self.assertTrue(m.synchronized)
        self.assertEqual(m.desired, frozenset())

    def test_confirmed_owners_released_once(self):
        m = HIDOrderedOwnership()
        m.press("pad", 4)
        m.press("other", 4)
        drain(m)
        m.suspend_release()
        self.assertEqual(drain(m), [(H.UP, 4)])
        self.assertTrue(m.synchronized)
        self.assertEqual(m.owners(4), frozenset())

    def test_pending_down_requires_projected_up(self):
        m = HIDOrderedOwnership()
        m.press("pad", 4)
        t = m.next_transition()
        m.release("pad", 4)
        m.tap("pad", 5)
        m.suspend_release()
        self.assertIs(m.pending, t)
        self.assertEqual(m.queued_count, 1)
        m.complete(t, acknowledged=True)
        self.assertEqual(drain(m), [(H.UP, 4)])

    def test_pending_up_not_duplicated(self):
        m = HIDOrderedOwnership()
        m.press("pad", 4)
        drain(m)
        m.release("pad", 4)
        t = m.next_transition()
        m.press("pad", 4)
        m.suspend_release()
        self.assertIs(m.pending, t)
        self.assertEqual(m.queued_count, 0)
        m.complete(t, acknowledged=True)
        self.assertTrue(m.synchronized)

    def test_pending_up_releases_other_confirmed(self):
        m = HIDOrderedOwnership()
        m.press("pad", 4)
        m.press("pad", 5)
        drain(m)
        m.release("pad", 4)
        t = m.next_transition()
        m.suspend_release()
        m.complete(t, acknowledged=True)
        self.assertEqual(drain(m), [(H.UP, 5)])

    def test_ordinary_releases_before_modifiers(self):
        m = HIDOrderedOwnership()
        for u in (0xE3, 5, 0xE1, 4):
            m.press("pad", u)
        drain(m)
        m.suspend_release()
        self.assertEqual(drain(m), [(H.UP, 4), (H.UP, 5),
                                     (H.UP, 0xE1), (H.UP, 0xE3)])

    def test_failed_pending_ack_invalidates_replacement_fifo(self):
        m = HIDOrderedOwnership()
        m.press("pad", 4)
        t = m.next_transition()
        m.suspend_release()
        m.complete(t, acknowledged=False)
        self.assertIsNone(m.confirmed)
        self.assertEqual(m.queued_count, 0)

    def test_projected_capacity_overflow_terminal(self):
        m = HIDOrderedOwnership(capacity=1)
        m.press("pad", 4)
        drain(m)
        m.press("pad", 5)
        drain(m)
        with self.assertRaises(HIDOwnershipError):
            m.suspend_release()
        self.assertIsNone(m.confirmed)
        self.assertEqual(m.queued_count, 0)

    def test_suspension_on_faulted_model_rejected(self):
        m = HIDOrderedOwnership()
        m.invalidate("test")
        with self.assertRaises(HIDOwnershipError):
            m.suspend_release()


class TestFocusWorker(unittest.TestCase):
    setUp = previous.TestOrderedSerialClient.setUp
    cleanup_clients = previous.TestOrderedSerialClient.cleanup_clients
    make = previous.TestOrderedSerialClient.make
    submit = previous.TestOrderedSerialClient.submit
    eventually = previous.TestOrderedSerialClient.eventually
    snapshot = previous.TestOrderedSerialClient.snapshot
    drained = previous.TestOrderedSerialClient.drained
    wait_closed = previous.TestOrderedSerialClient.wait_closed

    def adapter(self, **kwargs):
        c, tr = self.make(**kwargs)
        return c, tr, OrderedKeyboardAdapter(c)

    def suspended(self, c):
        self.eventually(lambda: self.snapshot(c).focus_state is F.SUSPENDED)
        s = self.snapshot(c)
        self.assertFalse(s.accepting)
        self.assertEqual(s.confirmed, frozenset())
        self.assertEqual(s.desired, frozenset())
        self.assertEqual(s.owners, ())
        self.assertIsNone(s.pending)
        self.assertEqual(s.queued_count, 0)

    def test_empty_suspend_and_resume(self):
        c, tr, a = self.adapter()
        epoch = c.hid_suspend()
        self.assertEqual(epoch, 1)
        self.suspended(c)
        self.assertTrue(c.hid_resume(epoch))
        self.assertTrue(self.snapshot(c).accepting)
        b = OrderedKeyboardAdapter(c)
        b.tap("A", "pad")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_suspended_gate_blocks_all_producers(self):
        c, tr, a = self.adapter()
        epoch = c.hid_suspend()
        b = OrderedKeyboardAdapter(c)
        for action in (lambda: b.hold("A", "pad"),
                       lambda: b.release("A", "pad"),
                       lambda: b.tap("A", "pad"),
                       lambda: b.toggle("A", "pad"),
                       lambda: b.combo(("Command",), "A", "pad"),
                       lambda: b.release_all(),
                       lambda: b.release_owner("pad")):
            with self.assertRaises(HIDOwnershipError):
                action()
        self.assertEqual(self.snapshot(c).focus_epoch, epoch)
        self.assertEqual(tr.edges(), [])

    def test_old_adapter_cannot_release_new_owner(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        epoch = c.hid_suspend()
        self.suspended(c)
        self.assertTrue(c.hid_resume(epoch))
        b = OrderedKeyboardAdapter(c)
        b.hold("A", "pad")
        self.drained(c, frozenset({4}))
        for action in (lambda: a.release("A", "pad"),
                       lambda: a.tap("B", "pad"),
                       lambda: a.release_all(),
                       lambda: a.release_owner("pad")):
            with self.assertRaises(HIDOwnershipError):
                action()
        self.assertEqual(b.snapshot().owners, ((4, frozenset({"pad"})),))
        b.release("A", "pad")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)] * 2)

    def test_direct_untagged_input_rejected_after_suspend(self):
        c, tr, a = self.adapter()
        epoch = c.hid_suspend()
        self.suspended(c)
        c.hid_resume(epoch)
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("pad", 4)
        c.hid_tap("pad", 4, epoch=epoch)
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_stale_resume_and_suspend_rejected(self):
        c, tr, a = self.adapter()
        first = c.hid_suspend()
        self.suspended(c)
        c.hid_resume(first)
        second = c.hid_suspend(epoch=first)
        self.assertEqual(second, first + 1)
        self.suspended(c)
        for action in (lambda: c.hid_resume(first),
                       lambda: c.hid_suspend(epoch=first),
                       lambda: c.hid_resume(True)):
            with self.assertRaises(HIDOwnershipError):
                action()
        self.assertEqual(self.snapshot(c).focus_state, F.SUSPENDED)
        self.assertTrue(c.hid_resume(second))

    def test_pending_down_and_discard_unsent_tap(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.hold("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        a.tap("B", "pad")
        a.tap("C", "pad")
        epoch = c.hid_suspend()
        self.assertEqual(self.snapshot(c).focus_state, F.DRAINING)
        self.assertEqual(self.snapshot(c).queued_count, 1)
        self.assertFalse(c.hid_resume(epoch))
        tr.gate.set()
        self.suspended(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])
        self.assertTrue(c.hid_resume(epoch))

    def test_unsent_part_of_chord_is_revoked(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.combo(("Command", "Shift"), "A", "pad")
        self.assertTrue(tr.entered.wait(3))
        c.hid_suspend()
        tr.gate.set()
        self.suspended(c)
        self.assertEqual(tr.edges(), [(b"D", 0xE3), (b"U", 0xE3)])

    def test_pending_up_no_duplicate_release(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        a.release("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        a.hold("A", "pad")
        c.hid_suspend()
        tr.gate.set()
        self.suspended(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_ack_failure_during_drain_is_terminal(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.fail = b"U"
        c.hid_suspend()
        self.wait_closed(c)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_late_down_ack_cannot_admit_release_or_renew(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.hold("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        c.hid_suspend()
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT)
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)
        self.assertEqual(tr.edges(), [(b"D", 4)])
        self.assertNotIn(b"P", tr.ops())

    def test_late_up_ack_not_treated_as_suspended_success(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        epoch = c.hid_suspend()
        self.assertTrue(tr.entered.wait(3))
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT)
        tr.gate.set()
        self.wait_closed(c)
        with self.assertRaises(HIDOwnershipError):
            c.hid_resume(epoch)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)

    def test_repeated_suspend_does_not_extend_deadline(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.hold("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        epoch = c.hid_suspend()
        self.clock.advance(ORDERED_SUSPEND_TIMEOUT - 1)
        self.assertEqual(c.hid_suspend(epoch=epoch), epoch)
        self.clock.advance(1)
        with self.assertRaises(HIDOwnershipError):
            c.hid_resume(epoch)
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])

    def test_suspended_empty_session_can_renew(self):
        c, tr, a = self.adapter()
        epoch = c.hid_suspend()
        self.suspended(c)
        self.clock.advance(1.1)
        self.eventually(lambda: b"P" in tr.ops())
        self.clock.advance(1.1)
        self.eventually(lambda: tr.ops().count(b"P") >= 2)
        self.suspended(c)
        self.assertTrue(c.hid_resume(epoch))
        self.assertEqual(tr.edges(), [])

    def test_failed_renewal_while_suspended_terminal(self):
        c, tr, a = self.adapter()
        c.hid_suspend()
        self.suspended(c)
        tr.fail = b"P"
        self.clock.advance(1.1)
        self.wait_closed(c)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)

    def test_stop_during_suspension_is_terminal(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.hold("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        c.hid_suspend()
        c.stop()
        tr.gate.set()
        self.wait_closed(c, T.DISCONNECTED)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)
        self.assertEqual(tr.edges(), [(b"D", 4)])

    def test_suspend_before_begin_ack_aborts_negotiation(self):
        c, tr, a = self.adapter(activate=False)
        self.submit(c, H.CAPABILITIES)
        tr.block = b"B"
        ticket = c.submit_hid(H.BEGIN)
        self.assertTrue(tr.entered.wait(3))
        with self.assertRaises(HIDOwnershipError):
            c.hid_suspend()
        tr.gate.set()
        self.wait_closed(c)
        self.assertTrue(ticket.done.is_set())
        self.assertIsNone(a.snapshot())

    def test_end_allowed_after_confirmed_empty_suspension(self):
        c, tr, a = self.adapter()
        epoch = c.hid_suspend()
        self.suspended(c)
        self.submit(c, H.END)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)
        with self.assertRaises(HIDOwnershipError):
            c.hid_resume(epoch)

    def test_end_not_allowed_during_pending_release(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        c.hid_suspend()
        self.assertTrue(tr.entered.wait(3))
        self.submit(c, H.END, expected=S.REJECTED)
        tr.gate.set()
        self.suspended(c)

    def test_resume_not_automatic_or_repeatable(self):
        c, tr, a = self.adapter()
        self.assertFalse(c.hid_resume(0))
        epoch = c.hid_suspend()
        self.suspended(c)
        self.assertTrue(c.hid_resume(epoch))
        self.assertFalse(c.hid_resume(epoch))
