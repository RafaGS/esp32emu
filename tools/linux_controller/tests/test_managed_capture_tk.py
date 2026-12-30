"""Managed capture UI against a synthetic worker; no USB or physical keyboard."""
import gc
import os
import tempfile
import time
import tkinter as tk
import unittest
from types import SimpleNamespace
from unittest.mock import patch, Mock

import test_hid_managed_tk as gui
import test_hid_common_cycle_worker as cycle
from mac3_controller.connection import ConnectionManager
from mac3_controller.core.client import HIDFocusState as F
from mac3_controller.core.models import DeviceState as D, TransportState as T
from mac3_controller.inputs import InputEngine, OrderedCloseState as C
from mac3_controller.preferences import Preferences
from mac3_controller.ui import MainWindow


class TestManagedCaptureTk(unittest.TestCase):
    def setUp(self):
        gc.collect()
        was_enabled = gc.isenabled()
        gc.disable()
        self.addCleanup(gui.TestManagedTk.restore_gc, self, was_enabled)

    destroy_root = staticmethod(gui.TestManagedTk.destroy_root)
    stop_fixture_worker = gui.TestManagedTk.stop_fixture_worker
    pump = gui.TestManagedTk.pump
    focus = gui.TestManagedTk.focus
    gesture = gui.TestManagedTk.gesture
    click = gui.TestManagedTk.click
    drained = gui.TestManagedTk.drained
    snapshot = gui.TestManagedTk.snapshot
    make = cycle.TestCommonCycleWorker.make
    wait = cycle.TestCommonCycleWorker.wait

    def diagnostic(self):
        return (f"state={self._client.state}; snap={self.snapshot(self._client)}; "
                f"commands={self._tr.commands}; callbacks={self.errors}")

    def window(self, opt_in=True):
        config = tempfile.TemporaryDirectory()
        self.addCleanup(config.cleanup)
        env = patch.dict(os.environ, {"XDG_CONFIG_HOME": config.name})
        env.start()
        self.addCleanup(env.stop)
        Preferences("ES", "dark").save()
        c, tr = self.make()

        def inject(manager, path, observer, transport):
            self.assertEqual(path, "DEMO")
            manager.generation = c.generation
            manager.client = c
            manager.inputs = InputEngine(c, manager.profile, manager.warnings,
                                         ordered_keyboard=True, managed_capture=opt_in)
            manager.device = D.UNKNOWN
            c.bus.subscribe(observer)

        root = tk.Tk()
        self.addCleanup(self.destroy_root, root)
        self.addCleanup(self.stop_fixture_worker, c, tr)
        errors = []
        root.report_callback_exception = lambda *args: errors.append(args)
        with patch.object(ConnectionManager, "connect", inject):
            app = MainWindow(root, True)
        self.addCleanup(app.monitor.stop)
        self.errors = errors
        self.addCleanup(self.assertEqual, errors, [])
        self._root, self._engine, self._client, self._tr = root, app.manager.inputs, c, tr
        with patch.object(root, "focus_displayof", return_value=root):
            root.update()
            root.focus_force()
            root.update()
        self.assertTrue(app.enabled)
        self.pump(root, lambda: str(app.snap.cget("state")) ==
                  ("normal" if opt_in else "disabled"))
        return root, app, app.manager.inputs, c, tr

    def test_opt_out_preserves_existing_ordered_ui(self):
        root, app, e, c, tr = self.window(False)
        self.assertFalse(app.lcd_snap.winfo_manager())
        app.capture()
        app.capture(lcd=True)
        self.assertIsNone(app.ticket)
        self.assertEqual(tr.commands, [b"H ?", b"H B"])

    def test_screen_drains_gesture_and_resumes_with_new_keyboard(self):
        root, app, e, c, tr = self.window()
        self.gesture(app, "A", "<ButtonPress-3>")
        self.drained(c, frozenset({4}))
        old = e.keyboard
        tr.block_on = b"s"
        app.snap.invoke()
        self.assertIsNone(app.keyboard.held)
        ticket = app.ticket
        self.pump(root, tr.entered.is_set)
        self.assertFalse(app.enabled)
        self.assertEqual(str(app.send.cget("state")), "disabled")
        self.assertEqual(str(app.lcd_snap.cget("state")), "disabled")
        self.gesture(app, "A", "<ButtonRelease-3>")
        self.click(app, "B")
        tr.gate.set()
        self.pump(root, lambda: app.ticket is None and app.enabled)
        self.assertTrue(ticket.replacement_begin_acknowledged)
        self.assertIsNot(old, e.keyboard)
        self.assertEqual(app.viewer.image.size, (1, 1))
        self.assertEqual(app.viewer.image.getpixel((0, 0)), (0, 0, 8))
        self.assertEqual([x.split()[:2] for x in tr.commands],
                         [[b"H", b"?"], [b"H", b"B"], [b"H", b"D"],
                          [b"H", b"U"], [b"H", b"E"], [b"s"], [b"H", b"B"]])

    def test_lcd_button_and_shortcut_outside_disabled_mousepad(self):
        root, app, e, c, tr = self.window()
        self.assertTrue(app.lcd_snap.winfo_manager())
        app.lcd_snap.invoke()
        self.pump(root, lambda: app.ticket is None and app.enabled)
        self.assertIn(b"L", tr.commands)
        with patch.object(root, "focus_displayof", return_value=root), \
                patch.object(app.pad, "inside", return_value=False):
            app.shortcut(None)
        self.assertIsNotNone(app.ticket)
        self.pump(root, lambda: app.ticket is None and app.enabled)
        self.assertEqual([x for x in tr.commands if x in (b"s", b"L")], [b"L", b"s"])

    def test_cancel_view_waits_and_preserves_old_image(self):
        root, app, e, c, tr = self.window()
        app.snap.invoke()
        self.pump(root, lambda: app.ticket is None and app.enabled)
        image = app.viewer.image
        tr.block_on = b"L"
        app.lcd_snap.invoke()
        ticket = app.ticket
        self.pump(root, tr.entered.is_set)
        app.snap.invoke()
        self.pump(root, lambda: str(app.snap.cget("state")) == "disabled")
        self.assertIs(app.ticket, ticket)
        self.assertTrue(ticket.cancelled.is_set())
        self.assertFalse(ticket.done.is_set())
        tr.gate.set()
        self.pump(root, lambda: app.ticket is None and app.enabled)
        self.assertIs(app.viewer.image, image)
        self.assertTrue(ticket.replacement_begin_acknowledged)
        self.assertEqual(tr.commands.count(b"L"), 1)

    def test_focus_loss_during_capture_does_not_readmit_keys(self):
        root, app, e, c, tr = self.window()
        tr.block_on = b"s"
        app.snap.invoke()
        self.pump(root, tr.entered.is_set)
        self.focus(root, False)
        tr.gate.set()
        self.pump(root, lambda: app.ticket is None, focused=False)
        self.assertFalse(app.enabled)
        self.assertIs(self.snapshot(c).focus_state, F.SUSPENDED)
        self.focus(root, True)
        self.pump(root, lambda: app.enabled)
        self.assertIs(self.snapshot(c).focus_state, F.ACTIVE)

    def test_remote_capture_error_recovers_without_image(self):
        root, app, e, c, tr = self.window()
        tr.overrides[b"s"] = b"EMUSCREEN ERROR presenter busy\n"
        app.snap.invoke()
        self.pump(root, lambda: app.ticket is None and app.enabled)
        self.assertIsNone(app.viewer.image)
        self.assertIn("presenter busy", app.console.get("1.0", "end"))
        self.assertEqual(tr.commands.count(b"s"), 1)

    def test_disconnect_during_rotation_does_not_publish_or_reconnect(self):
        root, app, e, c, tr = self.window()
        tr.block_on = b"s"
        app.snap.invoke()
        ticket = app.ticket
        self.pump(root, tr.entered.is_set)
        app.connect()
        self.assertTrue(ticket.cancelled.is_set())
        self.assertFalse(app.manager.worker_finished)
        self.assertIs(e.ordered_close_state, C.FAILED)
        tr.gate.set()
        self.pump(root, lambda: app.manager.worker_finished and app.ticket is None)
        self.assertIsNone(app.viewer.image)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertIn("END HID no confirmado", app.manager.connection_block_reason)
        self.assertEqual(tr.commands.count(b"s"), 1)


class TestManagedCaptureView(unittest.TestCase):
    def make_view(self):
        app = MainWindow.__new__(MainWindow)
        owner = SimpleNamespace(stopped=False)
        app.manager = SimpleNamespace(inputs=owner, state=T.CONNECTED, ordered_closing=False)
        app._managed_capture_owner = owner
        app.closing = None
        app.viewer = SimpleNamespace(show=Mock())
        app.call = lambda func, *args: func(*args)
        ticket = Mock()
        ticket.done.is_set.return_value = True
        ticket.frame = object()
        app.ticket = ticket
        return app, ticket

    def test_current_completed_view_is_published_once(self):
        app, ticket = self.make_view()
        app.poll_capture_view()
        app.poll_capture_view()
        app.viewer.show.assert_called_once_with(ticket.frame)
        self.assertIsNone(app.ticket)

    def test_stale_session_is_discarded(self):
        app, ticket = self.make_view()
        app.manager.inputs = object()
        app.poll_capture_view()
        ticket.cancel.assert_called_once()
        app.viewer.show.assert_not_called()
        self.assertIsNone(app.ticket)

    def test_closing_suppresses_completed_view(self):
        app, ticket = self.make_view()
        app.closing = time.monotonic()
        def cancel():
            ticket.frame = None
        ticket.cancel.side_effect = cancel
        app.poll_capture_view()
        ticket.cancel.assert_called_once()
        app.viewer.show.assert_not_called()

    def test_transport_failure_suppresses_completed_view(self):
        app, ticket = self.make_view()
        app.manager.state = T.ERROR
        def cancel():
            ticket.frame = None
        ticket.cancel.side_effect = cancel
        app.poll_capture_view()
        ticket.cancel.assert_called_once()
        app.viewer.show.assert_not_called()
