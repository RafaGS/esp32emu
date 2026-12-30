"""Managed common query worker: no physical transport or firmware access."""
import threading
import unittest
from unittest.mock import patch

from mac3_controller.core.client import SerialClient
from mac3_controller.core.hid_protocol import HIDOperation as H
from mac3_controller.core.managed_console_receiver import (
    CommonQuery as Q, InfoReply, ScreenReply, RemoteCaptureError,
)
from mac3_controller.core.models import (
    Operation, OperationKind as K, OperationState as S,
    TransportConfig, TransportState as T,
)

INFO = b"EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 100\n"
SCREEN = b"\nEMUSCREEN 1 1 1\nAAE=\nEMUSCREEN END\n"
TOKEN = b"8F13A621B39C045E0000000000000001"


class Transport:
    def __init__(self):
        self.commands = []
        self.pending = bytearray()
        self.reply = b""
        self.owner = None
        self.close_calls = 0
        self.caps = b"EMUHID VERSION 1 MANAGED\n"
        self.begin_reply = b"EMUHID SESSION " + TOKEN + b"\n"
        self.common_reply = None
        self.read_size = 4096
        self.write_size = 4096
        self.fail_write = False
        self.block_read = False
        self.entered = threading.Event()
        self.gate = threading.Event()
        self.common_read_pending = False

    def open(self):
        self.owner = threading.get_ident()

    def check(self):
        assert self.owner == threading.get_ident()

    def close(self):
        self.check()
        self.close_calls += 1

    def write(self, data):
        self.check()
        if self.fail_write:
            return 0
        n = min(len(data), self.write_size)
        self.pending.extend(data[:n])
        if self.pending.endswith(b"\n"):
            cmd = bytes(self.pending).rstrip(b"\r\n")
            self.pending.clear()
            self.commands.append(cmd)
            if cmd == b"H ?":
                self.reply = self.caps
            elif cmd == b"H B":
                self.reply = self.begin_reply
            elif cmd in (b"i", b"s", b"L"):
                self.common_read_pending = True
                self.reply = self.common_reply if self.common_reply is not None else (
                    INFO if cmd == b"i" else SCREEN
                )
            else:
                self.reply = b"EMUHID OK\n"
        return n

    def read(self, size):
        self.check()
        if self.common_read_pending and self.block_read:
            self.entered.set()
            assert self.gate.wait(4)
            self.block_read = False
        n = min(size, self.read_size)
        chunk, self.reply = self.reply[:n], self.reply[n:]
        if not self.reply:
            self.common_read_pending = False
        return chunk

    def poll(self):
        return self.read(4096)


class TestManagedCommonSerialClient(unittest.TestCase):
    def make(self, *, negotiate=True, managed=True, ordered=True, separator=b"\n", caps=None):
        tr = Transport()
        if caps is not None:
            tr.caps = caps
        c = SerialClient(tr, TransportConfig(115200, False, False,
                         command_separator=separator, inter_command_delay_s=0),
                         managed_hid=managed, ordered_hid=ordered,
                         stream_boundary_confirmed=managed)
        def cleanup():
            tr.gate.set()
            c.stop()
            self.assertTrue(c.closed.wait(5))
            c.thread.join(1)
            self.assertEqual(tr.close_calls, 1)
        self.addCleanup(cleanup)
        c.start()
        self.assertTrue(c.ready.wait(3))
        if negotiate:
            self.wait(c.submit_hid(H.CAPABILITIES), S.ACKNOWLEDGED)
        return c,tr

    def wait(self,t,state):
        self.assertTrue(t.done.wait(4))
        self.assertEqual(t.result.state,state,t.result)
        return t

    def test_info_then_explicit_begin(self):
        c,tr=self.make()
        t=self.wait(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
        self.assertIsInstance(t.common_response,InfoReply)
        self.assertEqual(t.result.bytes_written,2)
        self.assertIsNone(t.hid_response)
        self.assertIsNone(t.frame)
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.assertEqual(tr.commands,[b"H ?",b"i",b"H B"])
        self.assertTrue(c.hid_ownership_snapshot().accepting)

    def test_both_capture_queries_with_fragmented_io(self):
        c,tr=self.make(separator=b"\r\n")
        tr.read_size=1
        tr.write_size=1
        for query in (Q.MACHINE_SCREEN,Q.LCD_SCREEN):
            t=self.wait(c.submit_common(query),S.ACKNOWLEDGED)
            self.assertEqual(t.common_response,ScreenReply(1,1,1,b"\x00\x01"))
            self.assertEqual(t.result.bytes_written,3)
        self.assertEqual(tr.commands,[b"H ?",b"s",b"L"])

    def test_before_negotiation_rejected(self):
        c,tr=self.make(negotiate=False)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.assertEqual(tr.commands,[])

    def test_legacy_firmware_rejected(self):
        c,tr=self.make(caps=b"EMUHID VERSION 1 LEGACY\n")
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?"])

    def test_legacy_client_rejected(self):
        c,tr=self.make(negotiate=False,managed=False,ordered=False)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.wait(c.submit(Operation(K.MANAGED_COMMON_QUERY,b"i",session_generation=1)),S.REJECTED)
        self.assertEqual(tr.commands,[])

    def test_invalid_query_and_raw_bypass(self):
        c,tr=self.make()
        self.wait(c.submit_common(b"r"),S.REJECTED)
        self.wait(c.submit(Operation(K.RAW,b"i",session_generation=1)),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?"])

    def test_active_hid_rejects_all_common_queries(self):
        c,tr=self.make()
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        for q in Q:
            self.wait(c.submit_common(q),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])

    def test_end_does_not_reopen_window(self):
        c,tr=self.make()
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.wait(c.submit_hid(H.END),S.ACKNOWLEDGED)
        self.wait(c.submit_common(Q.LCD_SCREEN),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H E "+TOKEN])

    def test_inflight_query_blocks_competing_admission(self):
        c,tr=self.make()
        tr.block_read=True
        t=c.submit_common(Q.MACHINE_SCREEN)
        self.assertTrue(tr.entered.wait(3))
        self.assertIsNone(t.common_response)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.wait(c.submit_hid(H.BEGIN),S.REJECTED)
        tr.gate.set()
        self.wait(t,S.ACKNOWLEDGED)
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.assertEqual(tr.commands,[b"H ?",b"s",b"H B"])

    def test_remote_capture_error_allows_later_explicit_query(self):
        c,tr=self.make()
        tr.common_reply=b"EMUSCREEN ERROR presenter busy\n"
        t=self.wait(c.submit_common(Q.LCD_SCREEN),S.FAILED)
        self.assertIsInstance(t.common_response,RemoteCaptureError)
        tr.common_reply=None
        self.wait(c.submit_common(Q.INFO),S.ACKNOWLEDGED)
        self.assertEqual(c.state,T.CONNECTED)
        self.assertEqual(tr.commands,[b"H ?",b"L",b"i"])

    def test_invalid_stream_faults_and_prevents_begin(self):
        c,tr=self.make()
        tr.common_reply=SCREEN+b"EMUHID OK\n"
        t=self.wait(c.submit_common(Q.MACHINE_SCREEN),S.FAILED)
        self.assertIsNone(t.common_response)
        self.assertTrue(c.closed.wait(3))
        self.assertEqual(c.state,T.ERROR)
        self.wait(c.submit_hid(H.BEGIN),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"s"])

    def test_partial_idle_line_prevents_write(self):
        c,tr=self.make()
        # Establish a partial idle line under the same scheduler lock,
        # as if the worker had read it just before the transaction.
        with c.lock:
            c._hid_idle_line.extend(b"I (1)")
            t=c.submit_common(Q.INFO)
        self.wait(t,S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertFalse(t.result.write_attempted)
        self.assertEqual(tr.commands,[b"H ?"])

    def test_write_no_progress_faults(self):
        c,tr=self.make()
        tr.fail_write=True
        t=self.wait(c.submit_common(Q.INFO),S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertTrue(t.result.write_attempted)
        self.assertEqual(t.result.bytes_written,0)
        self.assertEqual(tr.commands,[b"H ?"])

    def test_timeout_faults_without_retry(self):
        c,tr=self.make()
        tr.common_reply=b""
        with patch("mac3_controller.core.client.COMMON_INFO_TIMEOUT",0.05):
            t=self.wait(c.submit_common(Q.INFO),S.FAILED)
            self.assertTrue(c.closed.wait(3))
        self.assertEqual(t.result.error_code,"HIDReceiveTimeout")
        self.assertEqual(tr.commands,[b"H ?",b"i"])

    def test_stop_during_read_faults_and_closes(self):
        c,tr=self.make()
        tr.block_read=True
        t=c.submit_common(Q.LCD_SCREEN)
        self.assertTrue(tr.entered.wait(3))
        c.stop()
        tr.gate.set()
        self.wait(t,S.FAILED)
        self.assertTrue(c.closed.wait(3))
        self.assertEqual(c.state,T.ERROR)
        self.assertEqual(tr.commands,[b"H ?",b"L"])

    def test_nonordered_explicit_end_does_not_reopen_window(self):
        c,tr=self.make(ordered=False)
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.wait(c.submit_hid(H.END),S.ACKNOWLEDGED)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H E "+TOKEN])

    def test_queued_begin_cannot_reopen_window_on_caps_ack(self):
        c,tr=self.make(negotiate=False)
        with c.lock:
            caps=c.submit_hid(H.CAPABILITIES)
            begin=c.submit_hid(H.BEGIN)
        self.wait(caps,S.ACKNOWLEDGED)
        self.wait(begin,S.ACKNOWLEDGED)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        self.assertEqual(tr.commands,[b"H ?",b"H B"])
        self.assertTrue(c.hid_ownership_snapshot().accepting)

    def test_begin_remote_busy_still_closes_common_window(self):
        c,tr=self.make()
        tr.begin_reply=b"EMUHID ERROR BUSY\n"
        self.wait(c.submit_hid(H.BEGIN),S.FAILED)
        self.wait(c.submit_common(Q.INFO),S.REJECTED)
        tr.begin_reply=b"EMUHID SESSION "+TOKEN+b"\n"
        self.wait(c.submit_hid(H.BEGIN),S.ACKNOWLEDGED)
        self.assertEqual(tr.commands,[b"H ?",b"H B",b"H B"])
