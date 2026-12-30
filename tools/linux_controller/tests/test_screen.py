import pytest

from mac3_controller.core.errors import CaptureInvalid, CaptureTimeout
from mac3_controller.screen import ScreenCapture
from mac3_controller.simulator import Mac3Simulator, dump

good = b"EMUSCREEN 2 1 2\n+AAH4A==\nEMUSCREEN END\n"


def test_received():
    t = Mac3Simulator(
        good.replace(b"\n", b"\r\n").replace(b"+AA", b"I (123) hi\r\n+AA"), fragment=1
    )
    t.open()
    t.write(b"s\n")
    f = ScreenCapture()(t)
    assert (f.width, f.height) == (2, 2)
    assert f.pixels == bytes([255, 0, 0, 0, 255, 0]) * 2


@pytest.mark.parametrize(
    "data",
    [
        good[:-1],
        good[:-14],
        good.replace(b"+", b"?"),
        good.replace(b"==", b"="),
        good.replace(b"2 1", b"3 1"),
        good.replace(b"2 1", b"1281 1"),
        good.replace(b"1 2", b"1 0"),
        good.replace(b"1 2", b"1 1281"),
        good + good,
        b"EMUSCREEN END\n",
        good.replace(b"2 1", b"0 1"),
    ],
)
def test_bad(data):
    with pytest.raises(CaptureInvalid):
        ScreenCapture().decode(data)


def test_limits():
    t = Mac3Simulator(b"")
    t.open()
    with pytest.raises(CaptureTimeout):
        ScreenCapture(timeout=0.005)(t)
    with pytest.raises(CaptureInvalid):
        ScreenCapture(max_bytes=8).decode(good)
    assert ScreenCapture().decode(dump(49, 13)).height == 13
