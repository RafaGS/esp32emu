"""E2.3 worker/ownership integration: pure fake transport, no hardware."""
import threading
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from unittest.mock import patch

from mac3_controller.core.client import SerialClient
from mac3_controller.core.hid_ownership import HIDOwnershipError
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import (
    Operation, OperationKind as K, OperationState as S,
    TransportConfig, TransportState as T,
)

TOKEN = b"8F13A621B39C045E0000000000000001"
OK = b"EMUHID OK\n"


class Clock:
    def __init__(self):
        self.value = 100.0
        self.lock = threading.Lock()

    def __call__(self):
        with self.lock:
            return self.value

    def advance(self, delta):
        with self.lock:
            self.value += delta


class Transport:
    """One response per command; optional barrier at a selected write."""
    def __init__(self):
        self.owner = None
        self.commands = []
        self.pending = bytearray()
        self.reply = b""
        self.block = None
        self.entered = threading.Event()
        self.gate = threading.Event()
        self.fail = None
        self.fail_reply = b"EMUHID ERROR INTERNAL\n"
        self.max_write = 4096
        self.close_calls = 0

    def check(self):
        assert self.owner == threading.get_ident()

    def open(self):
        self.owner = threading.get_ident()

    def close(self):
        self.check()
        self.close_calls += 1

    def write(self, data):
        self.check()
        n = min(len(data), self.max_write)
        self.pending.extend(data[:n])
        if self.pending.endswith(b"\n"):
            wire = bytes(self.pending)
            self.pending.clear()
            self.commands.append(wire)
            op = wire.split()[1]
            if op == self.block:
                self.entered.set()
                assert self.gate.wait(4), "test gate not released"
            if op == self.fail:
                if isinstance(self.fail_reply, BaseException):
                    raise self.fail_reply
                self.reply = self.fail_reply
            elif op == b"?":
                self.reply = b"EMUHID VERSION 1 MANAGED\n"
            elif op == b"B":
                self.reply = b"EMUHID SESSION " + TOKEN + b"\n"
            else:
                assert wire.split()[2] == TOKEN
                self.reply = OK
        return n

    def read(self, size=4096):
        self.check()
        reply, self.reply = self.reply[:size], self.reply[size:]
        return reply

    def poll(self):
        return self.read()

    def ops(self):
        return [wire.split()[1] for wire in self.commands]

    def edges(self):
        return [(wire.split()[1], int(wire.split()[3], 16))
                for wire in self.commands if wire.split()[1] in (b"D", b"U")]


class TestOrderedSerialClient(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        self.patcher = patch("mac3_controller.core.client.monotonic", self.clock)
        self.patcher.start()
        self.addCleanup(self.patcher.stop)
        self.clients = []
        self.addCleanup(self.cleanup_clients)

    def cleanup_clients(self):
        for c, tr in self.clients:
            tr.gate.set()
            c.stop()
            self.assertTrue(c.closed.wait(5))
            c.thread.join(1)
            self.assertFalse(c.thread.is_alive())
            self.assertEqual(tr.close_calls, 1)

    def make(self, *, activate=True, **kwargs):
        tr = Transport()
        c = SerialClient(
            tr, TransportConfig(115200, False, False, inter_command_delay_s=0),
            managed_hid=True, stream_boundary_confirmed=True,
            ordered_hid=True, **kwargs,
        )
        self.clients.append((c, tr))
        c.start()
        self.assertTrue(c.ready.wait(3))
        self.assertEqual(c.state, T.CONNECTED)
        if activate:
            self.submit(c, H.CAPABILITIES)
            self.submit(c, H.BEGIN)
        return c, tr

    def submit(self, c, op, usage=None, expected=S.ACKNOWLEDGED):
        t = c.submit_hid(op, usage=usage)
        self.assertTrue(t.done.wait(3))
        self.assertEqual(t.result.state, expected, t.result)
        return t

    def eventually(self, condition):
        until = time.monotonic() + 3
        while not condition():
            self.assertLess(time.monotonic(), until, "condition not reached")
            time.sleep(.002)

    def snapshot(self, c):
        return c.hid_ownership_snapshot()

    def drained(self, c, confirmed=frozenset()):
        def ready():
            s = self.snapshot(c)
            return s is not None and s.confirmed == confirmed and (
                s.pending is None and s.queued_count == 0
            )
        self.eventually(ready)

    def wait_closed(self, c, expected=T.ERROR):
        self.assertTrue(c.closed.wait(5))
        self.assertEqual(c.state, expected)
        s = self.snapshot(c)
        if s is not None:
            self.assertFalse(s.accepting)
            self.assertIsNone(s.confirmed)
            self.assertIsNone(s.pending)
            self.assertEqual(s.queued_count, 0)
            self.assertTrue(s.fault)

    def test_explicit_opt_in(self):
        with self.assertRaises(ValueError):
            SerialClient(Transport(), TransportConfig(1, False, False),
                         ordered_hid=True)
        with self.assertRaises(TypeError):
            SerialClient(Transport(), TransportConfig(1, False, False),
                         ordered_hid=1)
        with self.assertRaises(ValueError):
            SerialClient(Transport(), TransportConfig(1, False, False),
                         managed_hid=True, ordered_hid=True)

    def test_no_input_before_begin_ack(self):
        c, tr = self.make(activate=False)
        self.assertIsNone(self.snapshot(c))
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("gui", 4)
        self.submit(c, H.CAPABILITIES)
        tr.block = b"B"
        ticket = c.submit_hid(H.BEGIN)
        self.assertTrue(tr.entered.wait(3))
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("gui", 4)
        tr.gate.set()
        self.assertTrue(ticket.done.wait(3))
        self.assertEqual(ticket.result.state, S.ACKNOWLEDGED)
        self.assertTrue(self.snapshot(c).accepting)

    def test_admission_error_can_retry_before_activation(self):
        c, tr = self.make(activate=False)
        self.submit(c, H.CAPABILITIES)
        tr.fail = b"B"
        tr.fail_reply = b"EMUHID ERROR BUSY\n"
        self.submit(c, H.BEGIN, expected=S.FAILED)
        self.assertIsNone(self.snapshot(c))
        tr.fail = None
        self.submit(c, H.BEGIN)
        self.assertTrue(self.snapshot(c).accepting)

    def test_fast_taps_while_ack_blocked(self):
        c, tr = self.make(capacity=1)
        tr.block = b"D"
        c.hid_press("gui", 4)
        self.assertTrue(tr.entered.wait(3))
        c.hid_release("gui", 4)
        c.hid_press("gui", 5)
        c.hid_release("gui", 5)
        s = self.snapshot(c)
        self.assertEqual(s.confirmed, frozenset())
        self.assertEqual(s.pending.usage, 4)
        self.assertEqual(s.queued_count, 3)
        tr.gate.set()
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4),
                                      (b"D", 5), (b"U", 5)])

    def test_shared_ownership_and_duplicates(self):
        c, tr = self.make()
        self.assertTrue(c.hid_press("a", 4))
        self.assertFalse(c.hid_press("a", 4))
        self.assertTrue(c.hid_press("b", 4))
        self.assertTrue(c.hid_release("a", 4))
        self.assertFalse(c.hid_release("a", 4))
        self.drained(c, frozenset({4}))
        self.assertEqual(tr.edges(), [(b"D", 4)])
        self.assertEqual(c.hid_release_owner("b"), 1)
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_release_all_order(self):
        c, tr = self.make()
        for u in (0xE1, 5, 4):
            c.hid_press("a", u)
        self.drained(c, frozenset({4, 5, 0xE1}))
        c.hid_release_all()
        self.drained(c)
        self.assertEqual(tr.edges()[-3:], [(b"U", 4), (b"U", 5), (b"U", 0xE1)])

    def test_raw_mutators_cannot_bypass(self):
        c, tr = self.make()
        for op, u in ((H.DOWN, 4), (H.UP, 4), (H.RELEASE, None),
                      (H.RENEW, None), (H.BEGIN, None), (H.CAPABILITIES, None)):
            self.submit(c, op, u, expected=S.REJECTED)
        t = c.submit(Operation(K.RAW, b"H D", session_generation=c.generation))
        self.assertEqual(t.result.state, S.REJECTED)
        self.assertEqual(tr.ops(), [b"?", b"B"])

    def test_bad_arguments_nonterminal(self):
        c, tr = self.make()
        for owner, usage in (("", 4), ("a", 0), ("a", True)):
            with self.assertRaises(ValueError):
                c.hid_press(owner, usage)
        self.assertTrue(self.snapshot(c).accepting)
        self.assertEqual(tr.edges(), [])

    def test_end_requires_empty_acknowledged_model(self):
        c, tr = self.make()
        tr.block = b"D"
        c.hid_press("a", 4)
        self.assertTrue(tr.entered.wait(3))
        c.hid_release("a", 4)
        self.submit(c, H.END, expected=S.REJECTED)
        tr.gate.set()
        self.drained(c)
        self.submit(c, H.END)
        self.assertFalse(self.snapshot(c).accepting)
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("a", 4)
        self.submit(c, H.BEGIN, expected=S.REJECTED)
        self.clock.advance(2)
        time.sleep(.08)
        self.assertEqual(tr.ops(), [b"?", b"B", b"D", b"U", b"E"])

    def test_end_closes_gate_at_admission(self):
        c, tr = self.make()
        tr.block = b"E"
        t = c.submit_hid(H.END)
        self.assertTrue(tr.entered.wait(3))
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("a", 4)
        tr.gate.set()
        self.assertTrue(t.done.wait(3))
        self.assertEqual(t.result.state, S.ACKNOWLEDGED)

    def test_failed_ack_discards_queue(self):
        c, tr = self.make()
        tr.block = tr.fail = b"D"
        c.hid_press("a", 4)
        self.assertTrue(tr.entered.wait(3))
        c.hid_release("a", 4)
        c.hid_press("a", 5)
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])
        self.assertNotIn(b"P", tr.ops())

    def test_malformed_ack_discards_queue(self):
        c, tr = self.make()
        tr.fail = b"D"
        tr.fail_reply = b"EMUHID BROKEN\n"
        c.hid_press("a", 4)
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])

    def test_uncertain_write_discards_queue(self):
        c, tr = self.make()
        tr.fail = b"D"
        tr.fail_reply = OSError("uncertain write")
        c.hid_press("a", 4)
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])

    def test_overflow_terminal_while_edge_inflight(self):
        c, tr = self.make()
        tr.block = b"D"
        c.hid_press("a", 4)
        self.assertTrue(tr.entered.wait(3))
        for i in range(256):
            (c.hid_release if i % 2 == 0 else c.hid_press)("a", 4)
        self.assertEqual(self.snapshot(c).queued_count, 256)
        with self.assertRaises(HIDOwnershipError):
            c.hid_release("a", 4)
        s = self.snapshot(c)
        self.assertIsNone(s.confirmed)
        self.assertEqual(s.queued_count, 0)
        self.clock.advance(2)
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(tr.edges(), [(b"D", 4)])
        self.assertNotIn(b"P", tr.ops())

    def test_abort_during_admitted_renewal(self):
        c, tr = self.make()
        tr.block = b"P"
        self.clock.advance(1.1)
        self.assertTrue(tr.entered.wait(3))
        c.hid_press("a", 4)
        c.abort_hid_ownership("focus safety abort")
        self.clock.advance(2)
        tr.gate.set()
        self.wait_closed(c)
        self.assertEqual(tr.ops(), [b"?", b"B", b"P"])

    def test_abort_during_begin_cannot_revive_model(self):
        c, tr = self.make(activate=False)
        self.submit(c, H.CAPABILITIES)
        tr.block = b"B"
        ticket = c.submit_hid(H.BEGIN)
        self.assertTrue(tr.entered.wait(3))
        c.abort_hid_ownership("cancel begin")
        tr.gate.set()
        self.wait_closed(c)
        self.assertTrue(ticket.done.is_set())
        self.assertIsNone(self.snapshot(c))

    def test_explicit_abort_while_idle(self):
        c, tr = self.make()
        c.hid_press("a", 4)
        self.drained(c, frozenset({4}))
        c.abort_hid_ownership("test")
        self.wait_closed(c)
        self.assertEqual(tr.ops(), [b"?", b"B", b"D"])

    def test_motion_invalidation_is_not_keyboard_abort(self):
        c, tr = self.make()
        c.invalidate(motion_only=True)
        c.hid_press("a", 4)
        self.drained(c, frozenset({4}))
        self.assertTrue(self.snapshot(c).accepting)

    def test_full_invalidation_is_terminal(self):
        c, tr = self.make()
        c.invalidate()
        self.wait_closed(c)
        self.assertEqual(tr.ops(), [b"?", b"B"])

    def test_stop_during_inflight_discards_pending(self):
        c, tr = self.make()
        tr.block = b"D"
        c.hid_press("a", 4)
        self.assertTrue(tr.entered.wait(3))
        c.hid_release("a", 4)
        c.stop()
        self.assertIsNone(self.snapshot(c).confirmed)
        tr.gate.set()
        self.wait_closed(c, T.DISCONNECTED)
        self.assertEqual(tr.edges(), [(b"D", 4)])

    def test_reconnect_is_empty_without_replay(self):
        c, tr = self.make(generation=1)
        c.hid_press("a", 4)
        self.drained(c, frozenset({4}))
        c.abort_hid_ownership()
        self.wait_closed(c)
        d, other = self.make(generation=2)
        self.assertEqual(self.snapshot(d).confirmed, frozenset())
        self.assertEqual(self.snapshot(d).desired, frozenset())
        with self.assertRaises(HIDOwnershipError):
            c.hid_press("old", 5)
        d.hid_press("new", 5)
        self.drained(d, frozenset({5}))
        self.assertEqual(other.edges(), [(b"D", 5)])

    def test_renewal_fairness_with_edge_backlog(self):
        c, tr = self.make()
        tr.block = b"P"
        self.clock.advance(1.1)
        self.assertTrue(tr.entered.wait(3))
        c.hid_press("a", 4)
        c.hid_release("a", 4)
        self.clock.advance(1.1)
        tr.gate.set()
        self.drained(c)
        self.assertEqual(tr.ops()[:5], [b"?", b"B", b"P", b"D", b"P"])
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_failed_automatic_renewal_invalidates(self):
        c, tr = self.make()
        tr.fail = b"P"
        self.clock.advance(1.1)
        self.wait_closed(c)
        self.assertEqual(tr.ops(), [b"?", b"B", b"P"])

    def test_lease_expiry_invalidates(self):
        c, tr = self.make()
        self.clock.advance(16)
        self.wait_closed(c)
        self.assertEqual(tr.ops(), [b"?", b"B"])

    def test_partial_writes(self):
        c, tr = self.make()
        tr.max_write = 1
        c.hid_press("a", 4)
        c.hid_release("a", 4)
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_concurrent_producers_serialized(self):
        c, tr = self.make()
        def produce(n):
            c.hid_press(str(n), 4)
            c.hid_release(str(n), 4)
        with ThreadPoolExecutor(max_workers=16) as pool:
            futures = [pool.submit(produce, n) for n in range(16)]
            for future in futures:
                future.result(timeout=3)
        self.drained(c)
        edges = tr.edges()
        self.assertTrue(edges)
        self.assertEqual(edges, [(b"D", 4), (b"U", 4)] * (len(edges) // 2))
