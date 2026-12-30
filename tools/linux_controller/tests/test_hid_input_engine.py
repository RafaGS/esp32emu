"""E2.4-B3.1: managed input and gesture routing without physical USB."""
import unittest
from types import SimpleNamespace
from unittest.mock import Mock

import test_hid_ordered_serialclient as previous
from mac3_controller.core.client import HIDFocusState as F
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.models import OperationKind as K
from mac3_controller.inputs import InputEngine, KeyboardEngine
from mac3_controller.keyboard import KeyboardPanel
from mac3_controller.layouts import release_for_layout
from mac3_controller.profile import Mac3Profile


class TestManagedInputEngine(unittest.TestCase):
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

    def test_explicit_mode_agreement(self):
        c, _ = self.make()
        with self.assertRaises(ValueError):
            InputEngine(c, Mac3Profile(), [])
        legacy = InputEngine(Mock(ordered_hid_enabled=False), Mac3Profile(), [])
        self.assertIsInstance(legacy.keyboard, KeyboardEngine)
        with self.assertRaises(ValueError):
            InputEngine(Mock(ordered_hid_enabled=False), Mac3Profile(), [], ordered_keyboard=True)

    def test_begin_gate(self):
        e, c, tr = self.engine(activate=False)
        self.assertFalse(e.enabled)
        with self.assertRaises(ValueError):
            e.keyboard.tap("A")
        self.submit(c, H.CAPABILITIES)
        self.submit(c, H.BEGIN)
        self.assertTrue(e.enabled)
        e.keyboard.tap("A")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_exact_positions_and_owner_projection(self):
        e, c, tr = self.engine()
        k = e.keyboard
        k.hold("Shift", "pad")
        k.toggle("RShift")
        self.drained(c, frozenset({0xe1, 0xe5}))
        self.assertEqual(k.leases, {"Shift": frozenset({("Shift", "pad")}),
                                    "RShift": frozenset({("RShift", "sticky")})})
        k.leases.clear()
        self.assertEqual(len(k.leases), 2)
        k.release_all()
        self.drained(c)
        self.assertEqual(set(tr.edges()), {(b"D", 0xe1), (b"D", 0xe5),
                                           (b"U", 0xe1), (b"U", 0xe5)})

    def test_combo_and_taps(self):
        e, c, tr = self.engine()
        e.keyboard.combo(["Command"], "A")
        e.keyboard.tap("B")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xe3), (b"D", 4), (b"U", 4),
                                      (b"U", 0xe3), (b"D", 5), (b"U", 5)])

    def test_legacy_paths_rejected(self):
        e, c, tr = self.engine()
        for f, args in [(e.keyboard.text, ("a",)), (e.mouse.move, (1, 2)),
                        (e.mouse.button, (True,)), (e.capture, ()),
                        (e.send, (K.KEY_TAP, b"x")), (release_for_layout, (e,))]:
            with self.assertRaises(ValueError):
                f(*args)
        self.assertEqual(tr.edges(), [])
        self.assertEqual(e.mouse.dx, 0)
        self.assertEqual(e.pending, [])

    def test_focus_drains_and_waits_for_ack(self):
        e, c, tr = self.engine()
        old = e.keyboard
        old.hold("A", "pad")
        self.drained(c, frozenset({4}))
        tr.block = b"U"
        e.focus(False)
        self.assertTrue(tr.entered.wait(2))
        e.focus(True)
        self.assertFalse(e.enabled)
        self.assertIs(e.keyboard, old)
        with self.assertRaises(ValueError):
            old.tap("B")
        tr.gate.set()
        self.eventually(lambda: self.snapshot(c).focus_state is F.SUSPENDED)
        e.poll()
        self.assertTrue(e.enabled)
        self.assertIsNot(e.keyboard, old)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_stale_producer_cannot_release_new_owner(self):
        e, c, tr = self.engine()
        old = e.keyboard
        e.focus(False)
        e.focus(True)
        new = e.keyboard
        new.hold("A", "pad")
        self.drained(c, frozenset({4}))
        with self.assertRaises(ValueError):
            old.release("A", "pad")
        self.assertEqual(new.leases["A"], frozenset({("A", "pad")}))
        new.release("A", "pad")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])

    def test_blur_before_begin_is_terminal(self):
        e, c, tr = self.engine(activate=False)
        e.focus(False)
        self.assertTrue(e.stopped)
        self.assertFalse(e.enabled)
        self.assertTrue(e.warnings)
        e.focus(True)
        self.assertFalse(e.enabled)
        self.wait_closed(c)

    def test_shutdown_terminal_no_legacy(self):
        e, c, tr = self.engine()
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        e.shutdown()
        e.shutdown()
        self.assertTrue(e.stopped)
        self.assertFalse(e.enabled)
        self.assertEqual(len(e.warnings), 1)
        self.wait_closed(c)

    def panel(self, e):
        panel = SimpleNamespace(app=SimpleNamespace(manager=SimpleNamespace(inputs=e),
            call=lambda f, *a: f(*a)), profile=e.profile,
            pressed=None, held=None, _pressed_keyboard=None, _held_keyboard=None,
            hit=lambda event: event, paint=Mock())
        return panel

    def test_late_left_release_ignored(self):
        e, c, tr = self.engine()
        panel = self.panel(e)
        KeyboardPanel.press(panel, "A")
        e.focus(False)
        e.focus(True)
        KeyboardPanel.click(panel, "A")
        self.assertEqual(tr.edges(), [])
        KeyboardPanel.press(panel, "B")
        KeyboardPanel.click(panel, "B")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 5), (b"U", 5)])

    def test_late_right_release_ignored(self):
        e, c, tr = self.engine()
        panel = self.panel(e)
        KeyboardPanel.hold(panel, "A")
        self.drained(c, frozenset({4}))
        e.focus(False)
        self.eventually(lambda: self.snapshot(c).focus_state is F.SUSPENDED)
        e.focus(True)
        e.keyboard.hold("A", "pad")
        self.drained(c, frozenset({4}))
        KeyboardPanel.release(panel, None)
        self.assertIn("A", e.keyboard.leases)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4), (b"D", 4)])

    def test_caps_is_tap_not_sticky(self):
        e, c, tr = self.engine()
        panel = self.panel(e)
        KeyboardPanel.press(panel, "Caps")
        KeyboardPanel.click(panel, "Caps")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0x39), (b"U", 0x39)])
        self.assertEqual(e.keyboard.leases, {})
