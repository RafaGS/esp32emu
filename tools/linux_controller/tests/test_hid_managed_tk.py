"""E2.4-B3.2-R1: real Tk widgets/bindings with a synthetic HID transport.

No native USB, serial device, or physical keyboard is used. Focus-display
queries are controlled to test the Tk handlers deterministically.
A missing graphical display is a failure, not a skip.
"""
import gc
import os
import tempfile
import time
import tkinter as tk
import unittest
from unittest.mock import patch

import test_hid_ordered_serialclient as previous
from mac3_controller.connection import ConnectionManager
from mac3_controller.core.client import HIDFocusState as F
from mac3_controller.core.models import DeviceState as D
from mac3_controller.inputs import InputEngine, OrderedCloseState as C
from mac3_controller.preferences import Preferences
from mac3_controller.ui import MainWindow


class TestManagedTk(unittest.TestCase):
    def setUp(self):
        # Tk's Tcl interpreter and Variable finalizers are thread-affine.
        # Collect cycles on the main test thread before starting any worker;
        # defer cyclic GC only for the lifetime of this synthetic fixture.
        gc.collect()
        was_enabled = gc.isenabled()
        gc.disable()
        self.addCleanup(self.restore_gc, was_enabled)
        previous.TestOrderedSerialClient.setUp(self)

    def restore_gc(self, was_enabled):
        self._root = self._engine = self._client = self._tr = None
        try:
            gc.collect()
        finally:
            if was_enabled:
                gc.enable()

    cleanup_clients = previous.TestOrderedSerialClient.cleanup_clients
    make = previous.TestOrderedSerialClient.make
    submit = previous.TestOrderedSerialClient.submit
    eventually = previous.TestOrderedSerialClient.eventually
    snapshot = previous.TestOrderedSerialClient.snapshot

    def window(self):
        config = tempfile.TemporaryDirectory()
        self.addCleanup(config.cleanup)
        env = patch.dict(os.environ, {"XDG_CONFIG_HOME": config.name})
        env.start()
        self.addCleanup(env.stop)
        Preferences("ES", "dark").save()
        c, tr = self.make()

        def inject(manager, path, observer, transport):
            # The real ConnectionManager is retained. Only the demo factory
            # is replaced; no production connection path is enabled.
            self.assertEqual(path, "DEMO")
            manager.generation = c.generation
            manager.client = c
            manager.inputs = InputEngine(c, manager.profile, manager.warnings,
                                         ordered_keyboard=True)
            manager.device = D.UNKNOWN
            c.bus.subscribe(observer)

        root = tk.Tk()
        self.addCleanup(self.destroy_root, root)
        self.addCleanup(self.stop_fixture_worker, c, tr)
        errors = []
        root.report_callback_exception = lambda *args: errors.append(args)
        with patch.object(ConnectionManager, "connect", inject):
            app = MainWindow(root, True)
        # LIFO: join the worker BEFORE teardown of the interpreter.
        self.addCleanup(app.monitor.stop)
        self.errors = errors
        self.addCleanup(self.assertEqual, errors, [])
        self._root, self._engine, self._client, self._tr = root, app.manager.inputs, c, tr
        # Map actual widgets, while making focus state deterministic during
        # construction and initial window-manager events.
        with patch.object(root, "focus_displayof", return_value=root):
            root.update()
            root.focus_force()
            root.update()
        self.assertIs(app.manager.client, c)
        self.assertTrue(app.enabled)
        self.assertTrue(app.keyboard.winfo_ismapped())
        self.assertIn("ISO", app.keyboard.boxes)
        return root, app, app.manager.inputs, c, tr

    def stop_fixture_worker(self, c, tr):
        tr.gate.set()
        c.stop()
        self.assertTrue(c.closed.wait(5), "fixture worker did not close")
        c.thread.join(1)
        self.assertFalse(c.thread.is_alive())
        self.assertEqual(tr.close_calls, 1)

    @staticmethod
    def destroy_root(root):
        try:
            if root.winfo_exists():
                # Prevent scheduled callbacks from leaking to later Tk roots.
                for timer in root.tk.splitlist(root.tk.call("after", "info")):
                    root.after_cancel(timer)
                root.destroy()
        except tk.TclError:
            pass

    def diagnostic(self):
        return (f"state={self._client.state!r}; "
                f"snapshot={self.snapshot(self._client)!r}; "
                f"focused={self._engine.focused}; "
                f"enabled={self._engine.enabled}; "
                f"worker_alive={self._client.thread.is_alive()}; "
                f"edges={self._tr.edges()!r}; callbacks={self.errors!r}")

    def pump(self, root, condition, *, focused=None, timeout=3):
        # Run the actual Tk mainloop while the worker advances. Preserve the
        # original deadline; do not make a blocked wait pass by extending it.
        if focused is None:
            focused = self._engine.focused
        limit = time.monotonic() + timeout
        result = []
        timer = None

        def check():
            nonlocal timer
            timer = None
            try:
                if condition():
                    result.append(True)
                    root.quit()
                elif time.monotonic() >= limit:
                    result.append(False)
                    root.quit()
                else:
                    timer = root.after(2, check)
            except BaseException as exc:
                result.append(exc)
                root.quit()

        with patch.object(root, "focus_displayof",
                          return_value=root if focused else None):
            timer = root.after(0, check)
            try:
                root.mainloop()
            finally:
                if timer is not None:
                    root.after_cancel(timer)
            # Process any focus events already queued with the same query.
            root.update()
        if result and isinstance(result[0], BaseException):
            raise result[0]
        self.assertEqual(result, [True], self.diagnostic())
        self.assertEqual(self.errors, [])

    def drained(self, c, confirmed=frozenset()):
        def ready():
            snap = self.snapshot(c)
            return (snap is not None and snap.confirmed == confirmed
                    and snap.pending is None and snap.queued_count == 0)
        self.pump(self._root, ready)

    def focus(self, root, active):
        with patch.object(root, "focus_displayof",
                          return_value=root if active else None):
            root.event_generate("<FocusIn>" if active else "<FocusOut>")
            root.update()
        self.assertEqual(self.errors, [])

    def gesture(self, app, key, event):
        x, y, r, b, _ = app.keyboard.boxes[key]
        app.keyboard.event_generate(event, x=(x + r) // 2, y=(y + b) // 2)
        self.assertEqual(self.errors, [])

    def click(self, app, key):
        self.gesture(app, key, "<ButtonPress-1>")
        self.gesture(app, key, "<ButtonRelease-1>")

    def test_tk_keyboard_click_hold_sticky_and_caps(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.click(app, "RShift")
        self.click(app, "ISO")
        self.click(app, "Caps")
        self.drained(c, frozenset({0xe1, 0xe5}))
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"D", 0xe5),
                                      (b"D", 0x64), (b"U", 0x64),
                                      (b"D", 0x39), (b"U", 0x39)])
        self.gesture(app, "A", "<ButtonPress-3>")
        self.assertEqual(app.keyboard.held, "A")
        self.drained(c, frozenset({0xe1, 0xe5, 4}))
        self.gesture(app, "A", "<ButtonRelease-3>")
        self.click(app, "RShift")
        self.click(app, "Shift")
        self.drained(c)
        self.assertEqual(tr.edges()[-4:], [(b"D", 4), (b"U", 4),
                                           (b"U", 0xe5), (b"U", 0xe1)])
        self.assertEqual(e.keyboard.leases, {})

    def test_focus_in_waits_for_release_ack_and_fences_old_click(self):
        root, app, e, c, tr = self.window()
        self.gesture(app, "A", "<ButtonPress-3>")
        self.drained(c, frozenset({4}))
        self.gesture(app, "B", "<ButtonPress-1>")
        self.assertEqual(app.keyboard.pressed, "B")
        old = e.keyboard
        tr.block = b"U"
        self.focus(root, False)
        self.pump(root, tr.entered.is_set, focused=False, timeout=2)
        self.assertFalse(e.focused)
        self.assertIsNone(app.keyboard.held)
        self.assertIsNone(app.keyboard.pressed)
        self.focus(root, True)
        self.assertTrue(e.focused)
        self.assertFalse(app.enabled)
        self.assertIs(e.keyboard, old)
        self.click(app, "C")
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4)])
        tr.gate.set()
        self.pump(root, lambda: app.enabled)
        self.assertIsNot(e.keyboard, old)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        self.gesture(app, "A", "<ButtonRelease-3>")
        self.gesture(app, "B", "<ButtonRelease-1>")
        self.click(app, "D")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 4), (b"U", 4),
                                      (b"D", 7), (b"U", 7)])

    def test_repeated_focus_out_no_early_resume(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Command")
        self.drained(c, frozenset({0xe3}))
        tr.block = b"U"
        self.focus(root, False)
        self.pump(root, tr.entered.is_set, focused=False, timeout=2)
        self.focus(root, True)
        self.focus(root, False)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        tr.gate.set()
        self.pump(root, lambda: self.snapshot(c).focus_state is F.SUSPENDED,
                  focused=False)
        self.assertFalse(app.enabled)
        self.click(app, "A")
        self.assertEqual(tr.edges(), [(b"D", 0xe3), (b"U", 0xe3)])
        self.focus(root, True)
        self.pump(root, lambda: app.enabled)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        self.assertIs(self.snapshot(c).focus_state, F.ACTIVE)
        self.gesture(app, "A", "<ButtonPress-1>")
        self.assertEqual(app.keyboard.pressed, "A", self.diagnostic())
        self.gesture(app, "A", "<ButtonRelease-1>")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xe3), (b"U", 0xe3),
                                      (b"D", 4), (b"U", 4)])

    def test_controls_and_layout_blocked_in_real_window(self):
        root, app, e, c, tr = self.window()
        self.pump(root, lambda: str(app.send.cget("state")) == "disabled"
                  and str(app.snap.cget("state")) == "disabled")
        app.entry.insert("1.0", "test")
        app.submit()
        app.capture()
        self.assertEqual(app.entry.get("1.0", "end-1c"), "test")
        self.assertIsNone(app.ticket)
        with patch.object(app.pad, "inside", return_value=True),              patch("mac3_controller.ui.RelativePointer") as physical_pointer:
            app.pad.event_generate("<ButtonRelease-1>")
            physical_pointer.assert_not_called()
        self.assertIsNone(app.pad.pointer)
        self.focus(root, False)
        app.options.layout.set("US")
        app.options.change_layout()
        self.assertEqual(app.preferences.layout, "ES")
        self.assertEqual(app.options.layout.get(), "ES")
        self.assertEqual(Preferences.load().layout, "ES")
        self.assertIn("ISO", app.keyboard.boxes)
        self.assertFalse(app.switching)
        self.assertEqual(tr.ops(), [b"?", b"B"])

    def test_release_failure_prevents_gui_readmission(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"U"
        tr.fail = b"U"
        self.focus(root, False)
        self.pump(root, tr.entered.is_set, focused=False, timeout=2)
        self.focus(root, True)
        tr.gate.set()
        self.pump(root, lambda: e.stopped)
        self.assertFalse(app.enabled)
        self.assertFalse(self.snapshot(c).accepting)
        self.assertIsNone(self.snapshot(c).confirmed)
        self.click(app, "B")
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])
        self.pump(root, c.closed.is_set, timeout=2)

    def test_window_close_is_terminal_not_graceful_end(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        # The old terminal-close contract is now tested on release failure.
        tr.fail = b"U"
        with patch.object(root, "destroy") as destroy:
            app.close()
            self.pump(root, lambda: destroy.called)
        self.assertTrue(c.closed.is_set())
        self.assertTrue(e.stopped)
        self.assertIs(e.ordered_close_state, C.FAILED)
        self.assertFalse(app.enabled)
        self.assertEqual(self.snapshot(c).focus_state, F.TERMINAL)
        self.assertIsNone(self.snapshot(c).confirmed)
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])
        self.assertNotIn(b"E", tr.ops())
        self.assertTrue(c.transport_close_succeeded)
        self.assertEqual(tr.close_calls, 1)

    def test_layout_barrier_tk_wait_ack_before_rebuild(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.gesture(app, "A", "<ButtonPress-3>")
        self.drained(c, frozenset({0xe1, 4}))
        tr.block = b"U"
        old = e.keyboard
        app.options.layout.set("US")
        app.options.change_layout()
        self.pump(root, tr.entered.is_set, timeout=2)
        self.assertTrue(app.switching)
        self.assertFalse(app.enabled)
        self.assertIsNone(app.keyboard.held)
        self.assertEqual(app.preferences.layout, "ES")
        self.assertEqual(Preferences.load().layout, "ES")
        self.assertIn("ISO", app.keyboard.boxes)
        self.click(app, "B")
        tr.gate.set()
        self.pump(root, lambda: not app.switching and app.enabled)
        self.assertEqual(app.preferences.layout, "US")
        self.assertEqual(Preferences.load().layout, "US")
        self.assertNotIn("ISO", app.keyboard.boxes)
        self.assertIsNot(e.keyboard, old)
        self.gesture(app, "A", "<ButtonRelease-3>")
        self.click(app, "B")
        self.drained(c)
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"D", 4),
                                      (b"U", 4), (b"U", 0xe1),
                                      (b"D", 5), (b"U", 5)])

    def test_layout_barrier_tk_blur_keeps_gate_after_rebuild(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"U"
        app.options.layout.set("US")
        app.options.change_layout()
        self.pump(root, tr.entered.is_set, timeout=2)
        self.focus(root, False)
        tr.gate.set()
        self.pump(root, lambda: not app.switching, focused=False)
        self.assertEqual(app.preferences.layout, "US")
        self.assertFalse(app.enabled)
        self.assertIs(self.snapshot(c).focus_state, F.SUSPENDED)
        self.assertEqual(self.snapshot(c).focus_epoch, 1)
        self.click(app, "A")
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])
        self.focus(root, True)
        self.pump(root, lambda: app.enabled)
        self.click(app, "A")
        self.drained(c)
        self.assertEqual(tr.edges()[-2:], [(b"D", 4), (b"U", 4)])

    def test_layout_barrier_tk_failed_ack_preserves_layout(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = tr.fail = b"U"
        app.options.layout.set("US")
        app.options.change_layout()
        self.pump(root, tr.entered.is_set, timeout=2)
        tr.gate.set()
        self.pump(root, lambda: not app.switching and e.stopped)
        self.assertEqual(app.preferences.layout, "ES")
        self.assertEqual(Preferences.load().layout, "ES")
        self.assertEqual(app.options.layout.get(), "ES")
        self.assertIn("ISO", app.keyboard.boxes)
        self.assertFalse(app.enabled)
        self.assertIsNone(self.snapshot(c).confirmed)
        self.click(app, "A")
        self.assertEqual(tr.edges(), [(b"D", 0xe1), (b"U", 0xe1)])

    def test_layout_barrier_tk_failed_rebuild_is_terminal(self):
        root, app, e, c, tr = self.window()
        rebuild = app.keyboard.rebuild
        def fail_us(layout):
            if layout == "US":
                raise RuntimeError("Injected redraw failure")
            return rebuild(layout)
        with patch.object(app.keyboard, "rebuild", side_effect=fail_us):
            app.options.layout.set("US")
            app.options.change_layout()
        self.pump(root, lambda: e.stopped and not app.switching)
        self.assertFalse(app.enabled)
        self.assertEqual(app.preferences.layout, "ES")
        self.assertEqual(Preferences.load().layout, "ES")
        self.assertIn("ISO", app.keyboard.boxes)
        self.assertEqual(tr.edges(), [])

    def test_ordered_close_tk_disconnect_waits_for_end(self):
        root, app, e, c, tr = self.window()
        self.gesture(app, "A", "<ButtonPress-3>")
        self.drained(c, frozenset({4}))
        tr.block = b"E"
        app.connect()
        self.pump(root, tr.entered.is_set, timeout=2)
        self.assertIsNone(app.keyboard.held)
        self.assertFalse(app.enabled)
        self.assertTrue(app.manager.ordered_closing)
        self.assertEqual(e.ordered_close_state, C.END_PENDING)
        self.pump(root, lambda: str(app.link.cget("state")) == "disabled")
        self.assertIn("esperando END", app.manager.ordered_close_status)
        self.assertIsNone(c.transport_close_succeeded)
        self.assertFalse(c.closed.is_set())
        app.connect()
        self.focus(root, True)
        self.gesture(app, "A", "<ButtonRelease-3>")
        self.assertEqual(tr.ops(), [b"?", b"B", b"D", b"U", b"E"])
        tr.gate.set()
        self.pump(root, lambda: app.manager.worker_finished
                  and str(app.link.cget("state")) == "normal")
        self.assertIs(e.ordered_close_state, C.END_ACKNOWLEDGED)
        self.assertTrue(c.transport_close_succeeded)
        self.assertIsNone(app.manager.connection_block_reason)
        self.assertIn("END confirmado", app.manager.ordered_close_status)
        self.assertIn("transporte cerrado", app.manager.ordered_close_status)
        self.assertEqual(tr.ops(), [b"?", b"B", b"D", b"U", b"E"])

    def test_ordered_close_tk_window_timeout_does_not_destroy_pending_worker(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"E"
        with patch.object(root, "destroy") as destroy:
            app.close()
            self.pump(root, tr.entered.is_set, timeout=2)
            app.closing = time.monotonic() - 1
            self.pump(root, lambda: "espera requerida" in str(app.status.cget("text")))
            destroy.assert_not_called()
            self.assertFalse(c.closed.is_set())
            self.assertIs(e.ordered_close_state, C.END_PENDING)
            tr.gate.set()
            self.pump(root, lambda: destroy.called)
            destroy.assert_called_once_with()
        self.assertTrue(app.manager.worker_finished)
        self.assertIs(e.ordered_close_state, C.END_ACKNOWLEDGED)
        self.assertTrue(c.transport_close_succeeded)

    def test_ordered_close_tk_end_ack_local_close_failure(self):
        root, app, e, c, tr = self.window()
        original = tr.close
        def fail_close():
            original()
            raise OSError("injected local close failure")
        tr.close = fail_close
        with patch.object(root, "destroy") as destroy:
            app.close()
            self.pump(root, lambda: app.manager.ordered_local_close_incomplete
                      and "cierre local incompleto" in str(app.status.cget("text")))
            destroy.assert_not_called()
            self.assertIs(e.ordered_close_state, C.END_ACKNOWLEDGED)
            self.assertTrue(c.ordered_end_acknowledged)
            self.assertIs(c.transport_close_succeeded, False)
            self.assertIn("recuperación requerida", app.manager.connection_block_reason)
            self.assertEqual(str(app.link.cget("state")), "disabled")
        self.assertEqual(tr.close_calls, 1)

    def test_ordered_close_tk_takeover_pending_layout(self):
        root, app, e, c, tr = self.window()
        self.click(app, "Shift")
        self.drained(c, frozenset({0xe1}))
        tr.block = b"U"
        app.options.layout.set("US")
        app.options.change_layout()
        self.pump(root, tr.entered.is_set, timeout=2)
        self.assertTrue(app.switching)
        app.connect()
        self.assertTrue(app.manager.ordered_closing)
        self.assertIs(e.ordered_close_state, C.DRAINING)
        tr.gate.set()
        self.pump(root, lambda: app.manager.worker_finished and not app.switching)
        self.assertEqual(app.preferences.layout, "ES")
        self.assertEqual(Preferences.load().layout, "ES")
        self.assertIn("ISO", app.keyboard.boxes)
        self.assertIs(e.ordered_close_state, C.END_ACKNOWLEDGED)
        self.assertEqual(tr.ops(), [b"?", b"B", b"D", b"U", b"E"])

    def test_ordered_close_tk_failed_end_blocks_reconnect(self):
        root, app, e, c, tr = self.window()
        tr.fail = b"E"
        app.connect()
        self.pump(root, lambda: app.manager.worker_finished
                  and str(app.link.cget("state")) == "disabled")
        self.assertIs(e.ordered_close_state, C.FAILED)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertTrue(c.transport_close_succeeded)
        self.assertIn("END HID no confirmado", app.manager.connection_block_reason)
        app.connect()
        self.assertIs(app.manager.client, c)
        self.assertEqual(tr.ops(), [b"?", b"B", b"E"])

    def test_ordered_close_tk_end_ack_does_not_prove_local_worker_exit(self):
        from threading import Event
        root, app, e, c, tr = self.window()
        original = tr.close
        entered, gate = Event(), Event()
        def delayed_close():
            entered.set()
            assert gate.wait(4), "test close gate was not released"
            original()
        tr.close = delayed_close
        try:
            with patch.object(root, "destroy") as destroy:
                app.close()
                self.pump(root, entered.is_set, timeout=2)
                self.assertIs(e.ordered_close_state, C.END_ACKNOWLEDGED)
                self.assertIsNone(c.transport_close_succeeded)
                self.assertFalse(app.manager.worker_finished)
                self.assertIn("cierre local pendiente", app.manager.ordered_close_status)
                app.closing = time.monotonic() - 1
                self.pump(root, lambda: "espera requerida" in str(app.status.cget("text")))
                destroy.assert_not_called()
                gate.set()
                self.pump(root, lambda: destroy.called)
        finally:
            gate.set()
        self.assertTrue(c.transport_close_succeeded)
        self.assertTrue(app.manager.worker_finished)

    def test_ordered_close_tk_spontaneous_failure_blocks_reconnect(self):
        root, app, e, c, tr = self.window()
        tr.fail = b"D"
        self.click(app, "A")
        self.pump(root, lambda: app.manager.worker_finished
                  and str(app.link.cget("state")) == "disabled")
        self.assertIs(app.manager.ordered_close_state, C.FAILED)
        self.assertFalse(c.ordered_end_acknowledged)
        self.assertTrue(c.transport_close_succeeded)
        self.assertIn("END HID no confirmado", app.manager.connection_block_reason)
        app.connect()
        self.assertIs(app.manager.client, c)
        self.assertEqual(tr.ops(), [b"?", b"B", b"D"])
