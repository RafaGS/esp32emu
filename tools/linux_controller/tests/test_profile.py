import pytest

from mac3_controller.profile import Mac3Profile

p = Mac3Profile()


def test_layout():
    for row in p.layout:
        for key in row:
            assert p.key(key)
    assert p.key("A") == b"k 00"
    assert p.key("RShift", True) == b"K 38 1"
    assert p.key("ROption") == b"k 3A"
    assert p.config("/dev/ttyACM1").dtr and not p.config("/dev/ttyUSB0").dtr


@pytest.mark.parametrize("s", ["", " a", "ñ", "\\n", "\r", "x" * 126, "x" * 124 + "\n"])
def test_text(s):
    with pytest.raises(ValueError):
        p.text(s)
    assert len(p.text("x" * 123 + "\n")) == 127
    assert p.text("\t\b\\a") == b"T \t\b\\a"
