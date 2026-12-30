from collections import deque

import pytest

from mac3_controller.core.hid_receiver import (
    HIDReceiveError,
    HIDReceiveTimeout,
    HIDResponseFramer,
    MAX_LOG_BYTES,
    MAX_RECEIVE_BYTES,
    receive_hid_response,
)


RESPONSES = [
    b"EMUHID VERSION 1 MANAGED\n",
    b"EMUHID VERSION 1 LEGACY\r\n",
    b"EMUHID SESSION 00000000000000010000000000000001\n",
    b"EMUHID OK\n",
    b"EMUHID ERROR BUSY\n",
    b"EMUHID ERROR TIMEOUT_UNCERTAIN\n",
]

LOG = b"I (12345) emu: running\n"
COLOR_LOG = b"\x1b[0;32mI (123) emu: ready\x1b[0m\r\n"


class Clock:
    def __init__(self):
        self.now = 1.0

    def __call__(self):
        return self.now

    def advance(self, delta):
        self.now += delta


class Transport:
    def __init__(self, chunks, clock, step=0.001):
        self.chunks = deque(chunks)
        self.clock = clock
        self.step = step
        self.calls = 0

    def read(self, size):
        assert size == 4096
        self.calls += 1
        self.clock.advance(self.step)

        if self.chunks:
            return self.chunks.popleft()

        return b""

    def write(self, data):
        raise AssertionError("receiver attempted write")


def receive(chunks, timeout=2.0, step=0.001):
    clock = Clock()
    transport = Transport(chunks, clock, step)

    return receive_hid_response(
        transport,
        timeout=timeout,
        clock=clock,
        idle=clock.advance,
    )


@pytest.mark.parametrize("response", RESPONSES)
def test_all_fragmentation_boundaries(response):
    wire = LOG + COLOR_LOG + response

    for cut in range(len(wire) + 1):
        assert receive(
            [wire[:cut], wire[cut:]]
        ) == response


@pytest.mark.parametrize("response", RESPONSES)
def test_one_byte_reads(response):
    wire = LOG + response

    assert receive(
        [bytes([byte]) for byte in wire]
    ) == response


@pytest.mark.parametrize("response", RESPONSES)
def test_empty_reads(response):
    assert receive(
        [b"", b"", LOG, b"", response]
    ) == response


@pytest.mark.parametrize("response", RESPONSES)
def test_complete_trailing_logs(response):
    assert receive(
        [response + LOG + COLOR_LOG]
    ) == response


@pytest.mark.parametrize("response", RESPONSES)
def test_duplicate_response(response):
    with pytest.raises(HIDReceiveError):
        receive([response + response])


@pytest.mark.parametrize("wire", [
    b"EMUHID OK extra\n",
    b"EMUHID VERSION 2 MANAGED\n",
    b"EMUHID ERROR UNKNOWN\n",
    b"EMUHID OK\x00\n",
    b"EMUHID OK\r\r\n",
    b"EMUHID SESSION 00000000000000000000000000000001\n",
    b"unexpected\n",
    b"EMUSCREEN END\n",
    b"EMUINFO Mac running\n",
    b"EMUHID OK\nunexpected\n",
    b"EMUHID OK\nEMUHID ERROR BUSY\n",
    b"prefix EMUHID OK\n",
])
def test_invalid_stream(wire):
    with pytest.raises(HIDReceiveError):
        receive([wire])


@pytest.mark.parametrize("wire", [
    b"",
    LOG,
    b"EMUHID OK",
    b"EMUHID OK\nI (",
])
def test_incomplete_stream(wire):
    with pytest.raises(HIDReceiveTimeout):
        receive([wire], timeout=0.05)


def test_partial_trailing_log_completed():
    assert receive([
        b"EMUHID OK\nI (",
        b"123) emu: running\n",
    ]) == b"EMUHID OK\n"


def test_late_response_rejected():
    with pytest.raises(HIDReceiveTimeout):
        receive(
            [b"EMUHID OK\n"],
            timeout=0.01,
            step=0.02,
        )


@pytest.mark.parametrize("timeout", [
    0, -1, 11, True, None, float("nan"), float("inf"),
])
def test_invalid_timeout(timeout):
    with pytest.raises(ValueError):
        receive([], timeout=timeout)


@pytest.mark.parametrize("value", [
    None, 1, bytearray(b"EMUHID OK\n"), b"x" * 4097,
])
def test_invalid_read_result(value):
    with pytest.raises(HIDReceiveError):
        receive([value])


def test_line_limit():
    framer = HIDResponseFramer()

    with pytest.raises(HIDReceiveError):
        framer.feed(b"x" * (MAX_LOG_BYTES + 1))


def test_total_byte_limit():
    framer = HIDResponseFramer()

    with pytest.raises(HIDReceiveError):
        framer.feed(
            LOG * (MAX_RECEIVE_BYTES // len(LOG) + 1)
        )


def test_response_framer_one_shot():
    framer = HIDResponseFramer()
    framer.feed(b"EMUHID OK\n")

    assert framer.ready
    assert framer.finish() == b"EMUHID OK\n"

    with pytest.raises(HIDReceiveError):
        framer.finish()

    with pytest.raises(HIDReceiveError):
        framer.feed(LOG)


def test_failed_framer_cannot_recover():
    framer = HIDResponseFramer()

    with pytest.raises(HIDReceiveError):
        framer.feed(b"invalid\n")

    with pytest.raises(HIDReceiveError):
        framer.feed(b"EMUHID OK\n")

    assert not framer.ready


def test_clock_rollback():
    values = iter([1.0, 0.9])

    with pytest.raises(HIDReceiveError):
        receive_hid_response(
            object(),
            clock=lambda: next(values),
        )


def test_frozen_clock_bounded():
    clock = Clock()
    transport = Transport([], clock, step=0)

    with pytest.raises(HIDReceiveError):
        receive_hid_response(
            transport,
            clock=clock,
            idle=lambda _: None,
        )

    assert transport.calls == 8192


def test_transport_exception_propagates():
    class Broken:
        def read(self, size):
            raise OSError("disconnected")

    with pytest.raises(OSError, match="disconnected"):
        receive_hid_response(Broken())


def test_repeated_reception():
    for _ in range(10000):
        assert receive(
            [LOG, b"EMUHID ", b"OK\n"]
        ) == b"EMUHID OK\n"
