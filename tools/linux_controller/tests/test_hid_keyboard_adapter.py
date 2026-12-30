"""E2.4-B1: producer/model contracts with fake transport only."""
import unittest
from concurrent.futures import ThreadPoolExecutor

import test_hid_ordered_serialclient as previous
from mac3_controller.core.hid_keyboard_adapter import OrderedKeyboardAdapter
from mac3_controller.core.hid_ordered_ownership import HIDOrderedOwnership
from mac3_controller.core.hid_ownership import HIDOwnershipError, MAX_OWNERS_PER_USAGE
from mac3_controller.core.hid_protocol import HIDOperation as H, MAX_HELD
from mac3_controller.core.models import OperationState as S, TransportState as T


def drain(model):
    edges = []
    while (transition := model.next_transition()) is not None:
        edges.append((transition.operation, transition.usage))
        model.complete(transition, acknowledged=True)
    return edges


class TestModelGestures(unittest.TestCase):
    def test_tap_preserves_edges(self):
        m = HIDOrderedOwnership()
        self.assertTrue(m.tap("pad", 4))
        self.assertEqual(m.desired, frozenset())
        self.assertEqual(drain(m), [(H.DOWN, 4), (H.UP, 4)])

    def test_tap_held_rejected_without_mutation(self):
        m = HIDOrderedOwnership()
        m.press("other", 4)
        with self.assertRaises(ValueError):
            m.tap("pad", 4)
        self.assertEqual(m.owners(4), {"other"})
        self.assertEqual(drain(m), [(H.DOWN, 4)])

    def test_toggle_on_off(self):
        m = HIDOrderedOwnership()
        self.assertTrue(m.toggle("pad", 4))
        self.assertFalse(m.toggle("pad", 4))
        self.assertEqual(drain(m), [(H.DOWN, 4), (H.UP, 4)])

    def test_toggle_shared_owner(self):
        m = HIDOrderedOwnership()
        m.press("other", 4)
        self.assertTrue(m.toggle("pad", 4))
        self.assertFalse(m.toggle("pad", 4))
        self.assertEqual(m.owners(4), {"other"})
        self.assertEqual(drain(m), [(H.DOWN, 4)])

    def test_combo_order(self):
        m = HIDOrderedOwnership()
        m.combo("pad", (0xE3, 0xE1), 4)
        self.assertEqual(drain(m), [(H.DOWN, 0xE3), (H.DOWN, 0xE1),
                                     (H.DOWN, 4), (H.UP, 4),
                                     (H.UP, 0xE1), (H.UP, 0xE3)])

    def test_combo_retains_shared_modifier(self):
        m = HIDOrderedOwnership()
        m.press("other", 0xE3)
        m.combo("pad", (0xE3,), 4)
        self.assertEqual(m.owners(0xE3), {"other"})
        self.assertEqual(drain(m), [(H.DOWN, 0xE3), (H.DOWN, 4), (H.UP, 4)])

    def test_combo_retains_same_owner_modifier(self):
        m = HIDOrderedOwnership()
        m.press("pad", 0xE3)
        m.combo("pad", (0xE3,), 4)
        self.assertEqual(m.owners(0xE3), {"pad"})
        self.assertEqual(drain(m), [(H.DOWN, 0xE3), (H.DOWN, 4), (H.UP, 4)])

    def test_combo_rejects_nonmodifier(self):
        m = HIDOrderedOwnership()
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3, 5), 4)
        self.assertEqual(m.queued_count, 0)
        self.assertEqual(m.desired, frozenset())

    def test_combo_rejects_duplicate_modifier(self):
        m = HIDOrderedOwnership()
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3, 0xE3), 4)
        self.assertIsNone(m.fault)
        self.assertEqual(m.queued_count, 0)

    def test_combo_rejects_target_as_modifier(self):
        m = HIDOrderedOwnership()
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3,), 0xE3)
        self.assertEqual(m.queued_count, 0)

    def test_combo_rejects_held_target(self):
        m = HIDOrderedOwnership()
        m.press("other", 4)
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3,), 4)
        self.assertEqual(m.desired, {4})
        self.assertEqual(m.queued_count, 1)

    def test_combo_rejects_bad_owner_and_usage(self):
        m = HIDOrderedOwnership()
        for owner, mods, usage in (("", (), 4), ("pad", (), True),
                                   ("pad", (True,), 4), ("pad", [], 4)):
            with self.assertRaises(ValueError):
                m.combo(owner, mods, usage)
            self.assertEqual(m.queued_count, 0)
        self.assertIsNone(m.fault)

    def test_combo_held_limit_preflight(self):
        m = HIDOrderedOwnership()
        for u in range(4, 4 + MAX_HELD - 1):
            m.press("other", u)
        before = m.desired, m.queued_count
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3,), 40)
        self.assertEqual((m.desired, m.queued_count), before)
        self.assertIsNone(m.fault)

    def test_combo_owner_limit_preflight(self):
        m = HIDOrderedOwnership()
        for i in range(MAX_OWNERS_PER_USAGE):
            m.press(str(i), 0xE1)
        before = m.desired, m.queued_count, m.owners(0xE1)
        with self.assertRaises(ValueError):
            m.combo("pad", (0xE3, 0xE1), 4)
        self.assertEqual((m.desired, m.queued_count, m.owners(0xE1)), before)
        self.assertIsNone(m.fault)

    def test_combo_exact_capacity(self):
        m = HIDOrderedOwnership(capacity=4)
        m.combo("pad", (0xE3,), 4)
        self.assertEqual(m.queued_count, 4)
        self.assertEqual(len(drain(m)), 4)

    def test_combo_overflow_terminal(self):
        m = HIDOrderedOwnership(capacity=3)
        with self.assertRaises(HIDOwnershipError):
            m.combo("pad", (0xE3,), 4)
        self.assertIsNotNone(m.fault)
        self.assertEqual(m.queued_count, 0)
        self.assertIsNone(m.confirmed)

    def test_combo_shared_modifier_edges_count(self):
        m = HIDOrderedOwnership(capacity=3)
        m.press("other", 0xE3)
        m.combo("pad", (0xE3,), 4)
        self.assertEqual(m.queued_count, 3)
        self.assertEqual(len(drain(m)), 3)


class TestAdapterWorker(unittest.TestCase):
    # Reuse the accepted fake transport/clock and lifecycle helpers, not
    # the test cases themselves (no duplicate inherited pytest identities).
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

    def test_logical_mapping_not_adb(self):
        c, tr, a = self.adapter()
        a.tap("A", "pad")
        a.tap("Return", "pad")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4),
                                      (b"D", 0x28), (b"U", 0x28)])

    def test_distinct_right_left_modifiers(self):
        c, tr, a = self.adapter()
        a.hold("Shift", "pad")
        a.hold("RShift", "pad")
        self.drained(c, frozenset({0xE1, 0xE5}))
        a.release("Shift", "pad")
        self.drained(c, frozenset({0xE5}))
        a.release("RShift", "pad")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xE1), (b"D", 0xE5),
                                      (b"U", 0xE1), (b"U", 0xE5)])

    def test_snapshot_owners_immutable_and_historical(self):
        c, tr, a = self.adapter()
        a.hold("A", "pad")
        s = a.snapshot()
        self.assertEqual(s.owners, ((4, frozenset({"pad"})),))
        with self.assertRaises(AttributeError):
            s.owners[0][1].add("other")
        with self.assertRaises(AttributeError):
            s.owners = ()
        a.hold("A", "other")
        self.assertEqual(a.snapshot().owners, ((4, frozenset({"pad", "other"})),))
        a.release_all()
        self.drained(c)
        self.assertEqual(a.snapshot().owners, ())
        self.assertEqual(s.owners, ((4, frozenset({"pad"})),))

    def test_two_adapters_share_authoritative_model(self):
        c, tr, a = self.adapter()
        b = OrderedKeyboardAdapter(c)
        a.hold("A", "pad")
        b.hold("A", "physical")
        a.release("A", "pad")
        self.assertEqual(b.snapshot().owners, ((4, frozenset({"physical"})),))
        b.release_owner("physical")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_toggle_is_owner_specific(self):
        c, tr, a = self.adapter()
        a.hold("Command", "other")
        self.assertTrue(a.toggle("Command", "sticky"))
        self.assertFalse(a.toggle("Command", "sticky"))
        self.drained(c, frozenset({0xE3}))
        self.assertEqual(a.snapshot().owners, ((0xE3, frozenset({"other"})),))

    def test_combo_preserves_existing_modifier(self):
        c, tr, a = self.adapter()
        a.hold("Command", "sticky")
        a.combo(("Command",), "A", "pad")
        self.drained(c, frozenset({0xE3}))
        self.assertEqual(tr.edges(), [(b"D", 0xE3), (b"D", 4), (b"U", 4)])
        self.assertEqual(a.snapshot().owners, ((0xE3, frozenset({"sticky"})),))

    def test_unknown_position_does_not_mutate(self):
        c, tr, a = self.adapter()
        for action in (lambda: a.hold("unknown", "pad"),
                       lambda: a.combo(("Command", "unknown"), "A", "pad")):
            with self.assertRaises(ValueError):
                action()
        self.assertEqual(a.snapshot().owners, ())
        self.assertEqual(tr.edges(), [])

    def test_adapter_rejects_pre_begin_input(self):
        c, tr, a = self.adapter(activate=False)
        self.assertIsNone(a.snapshot())
        with self.assertRaises(HIDOwnershipError):
            a.tap("A", "pad")
        self.assertEqual(tr.edges(), [])

    def test_combo_queued_as_group_with_ack_blocked(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.combo(("Command", "RShift"), "A", "pad")
        self.assertTrue(tr.entered.wait(3))
        self.assertEqual(a.snapshot().queued_count, 5)
        self.assertEqual(a.snapshot().desired, frozenset())
        a.tap("B", "other")
        tr.gate.set()
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xE3), (b"D", 0xE5),
                                      (b"D", 4), (b"U", 4),
                                      (b"U", 0xE5), (b"U", 0xE3),
                                      (b"D", 5), (b"U", 5)])

    def test_concurrent_chords_not_interleaved(self):
        c, tr, a = self.adapter()
        def produce(n):
            return a.combo(("Command",), "A", str(n))
        with ThreadPoolExecutor(max_workers=8) as pool:
            futures = [pool.submit(produce, n) for n in range(12)]
            for f in futures:
                self.assertTrue(f.result(timeout=3))
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xE3), (b"D", 4),
                                      (b"U", 4), (b"U", 0xE3)] * 12)

    def test_overflow_terminal_no_pending_wire_replay(self):
        c, tr, a = self.adapter()
        tr.block = b"D"
        a.hold("A", "pad")
        self.assertTrue(tr.entered.wait(3))
        for _ in range(127):
            a.tap("B", "other")
        self.assertEqual(a.snapshot().queued_count, 254)
        with self.assertRaises(HIDOwnershipError):
            a.combo(("Command",), "C", "other")
        self.assertIsNone(a.snapshot().confirmed)
        self.assertEqual(a.snapshot().owners, ())
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])
        self.assertNotIn(b"P", tr.ops())

    def test_failed_ack_does_not_send_rest_of_chord(self):
        c, tr, a = self.adapter()
        tr.fail = b"D"
        a.combo(("Command",), "A", "pad")
        self.wait_closed(c)
        self.assertEqual(a.snapshot().owners, ())
        self.assertEqual(tr.edges(), [(b"D", 0xE3)])

    def test_old_adapter_cannot_replay_into_new_client(self):
        c, tr, a = self.adapter(generation=1)
        a.hold("A", "pad")
        self.drained(c, frozenset({4}))
        c.abort_hid_ownership()
        self.wait_closed(c)
        d, other, b = self.adapter(generation=2)
        with self.assertRaises(HIDOwnershipError):
            a.tap("B", "pad")
        self.assertEqual(b.snapshot().owners, ())
        self.assertEqual(other.edges(), [])

    def test_end_rejects_late_adapter_input(self):
        c, tr, a = self.adapter()
        self.submit(c, H.END)
        with self.assertRaises(HIDOwnershipError):
            a.tap("A", "pad")
        self.assertEqual(tr.edges(), [])
