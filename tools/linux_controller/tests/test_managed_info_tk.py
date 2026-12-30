"""Synthetic managed INFO presented in real Tk, without a hardware connection."""
import unittest

import test_managed_capture_tk as gui
from mac3_controller.core.client import HIDFocusState as F


class TestManagedInfoTk(unittest.TestCase):
    # Reuse the proven fixture, not its test methods.
    setUp = gui.TestManagedCaptureTk.setUp
    destroy_root = staticmethod(gui.TestManagedCaptureTk.destroy_root)
    stop_fixture_worker = gui.TestManagedCaptureTk.stop_fixture_worker
    pump = gui.TestManagedCaptureTk.pump
    focus = gui.TestManagedCaptureTk.focus
    gesture = gui.TestManagedCaptureTk.gesture
    click = gui.TestManagedCaptureTk.click
    drained = gui.TestManagedCaptureTk.drained
    snapshot = gui.TestManagedCaptureTk.snapshot
    make = gui.TestManagedCaptureTk.make
    wait = gui.TestManagedCaptureTk.wait
    diagnostic = gui.TestManagedCaptureTk.diagnostic
    window = gui.TestManagedCaptureTk.window

    def test_info_button_hidden_without_opt_in(self):
        root,app,e,c,tr=self.window(False)
        self.assertFalse(app.info_snap.winfo_manager())
        app.request_info()
        self.assertIsNone(app.ticket)
        self.assertNotIn(b"i",tr.commands)

    def test_info_logs_typed_fields_without_replacing_capture(self):
        root,app,e,c,tr=self.window()
        self.pump(root,lambda:str(app.info_snap.cget("state"))=="normal")
        app.snap.invoke()
        self.pump(root,lambda:app.ticket is None and app.enabled)
        image=app.viewer.image
        app.info_snap.invoke()
        self.pump(root,lambda:app.ticket is None and app.enabled)
        self.assertIs(app.viewer.image,image)
        self.assertIn("EMUINFO Mac running · 640×480 @ 60 Hz · firma 0000008b · frames 100",
                      app.console.get("1.0","end"))
        self.assertEqual(tr.commands.count(b"i"),1)

    def test_info_blocks_other_controls_and_cancellation_hides_result(self):
        root,app,e,c,tr=self.window()
        tr.block_on=b"i"
        self.pump(root,lambda:str(app.info_snap.cget("state"))=="normal")
        app.info_snap.invoke()
        self.pump(root,tr.entered.is_set)
        self.assertEqual(str(app.info_snap.cget("state")),"disabled")
        self.assertEqual(str(app.lcd_snap.cget("state")),"disabled")
        self.assertEqual(str(app.send.cget("state")),"disabled")
        self.assertFalse(app.enabled)
        app.snap.invoke()
        self.pump(root,lambda:str(app.snap.cget("state"))=="disabled")
        tr.gate.set()
        self.pump(root,lambda:app.ticket is None and app.enabled)
        self.assertNotIn("EMUINFO Mac running",app.console.get("1.0","end"))
        self.assertIsNone(app.viewer.image)
        self.assertFalse(e.valid_capture)
        self.assertEqual(tr.commands.count(b"i"),1)

    def test_info_focus_loss_keeps_keyboard_suspended(self):
        root,app,e,c,tr=self.window()
        tr.block_on=b"i"
        self.pump(root,lambda:str(app.info_snap.cget("state"))=="normal")
        app.info_snap.invoke()
        self.pump(root,tr.entered.is_set)
        self.focus(root,False)
        tr.gate.set()
        self.pump(root,lambda:app.ticket is None,focused=False)
        self.assertIs(self.snapshot(c).focus_state,F.SUSPENDED)
        self.assertFalse(app.enabled)
        self.focus(root,True)
        self.pump(root,lambda:app.enabled)
