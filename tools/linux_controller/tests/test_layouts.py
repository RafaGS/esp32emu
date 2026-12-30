import pytest

from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig
from mac3_controller.inputs import InputEngine
from mac3_controller.keyboard import positions
from mac3_controller.layouts import (
    KEY_COLORS,
    category,
    release_for_layout,
    released,
    rows,
)
from mac3_controller.profile import Mac3Profile
from mac3_controller.transports.simulated import SimulatedTransport

profile = Mac3Profile()


def test_layouts():
    us = rows(profile, "US")
    es = rows(profile, "ES")
    assert tuple(tuple(k.name for k in row) for row in us) == profile.layout
    assert {k.name for row in es for k in row} == {
        k.name for row in us for k in row
    } | {"ISO"}
    assert es[4][1].name == "ISO" and es[4][2].label == "Z"
    assert es[3][-6].label == "Ç"
    for layout in (us, es):
        boxes = list(positions(layout, 910))
        assert len(boxes) == len({k.name for k, *_ in boxes})
        for key, x, y, r, b in boxes:
            assert profile.key(key.name)
            assert 0 <= x < r <= 911 and 0 <= y < b <= 260


@pytest.mark.parametrize(
    "label,shift,command",
    [
        ("Ñ", "", b"k 29"),
        ("Ç", "", b"k 2A"),
        ("´", "¨", b"k 27"),
        ("<", ">", b"k 0A"),
        ("¡", "¿", b"k 18"),
        ("º", "ª", b"k 32"),
        ("`", "^", b"k 21"),
        ("+", "*", b"k 1E"),
        ("-", "_", b"k 2C"),
        ("'", "?", b"k 1B"),
    ],
)
def test_verified_positions(label, shift, command):
    (key,) = [
        k
        for row in rows(profile, "ES")
        for k in row
        if k.label == label and k.shift == shift
    ]
    assert profile.key(key.name) == command
    assert category(key.name) == "print"
    with pytest.raises(ValueError):
        profile.text("Ñç")


def test_semantic_colors():
    assert KEY_COLORS == {
        "arrow": ("#D4A373", "#111111"),
        "print": ("#E0E0E0", "#111111"),
        "control": ("#6C7A89", "#FFFFFF"),
    }
    for name in ("Up", "Down", "Left", "Right"):
        assert category(name) == "arrow"
    for name in (
        "Control",
        "RShift",
        "F1",
        "Esc",
        "Home",
        "Delete",
        "Space",
        "Tab",
        "Return",
        "Caps",
    ):
        assert category(name) == "control"
    for name in ("A", ";", "ISO", "1", "KP3"):
        assert category(name) == "print"


def test_switch_shared_modifiers():
    c = SerialClient(
        SimulatedTransport(), TransportConfig(1, False, False, inter_command_delay_s=0)
    )
    c.start()
    assert c.ready.wait(1)
    try:
        engine = InputEngine(c, profile, [])
        with c.lock:
            engine.keyboard.hold("Shift", 1)
            engine.keyboard.hold("RShift", 2)
            tickets = release_for_layout(engine)
            assert len(tickets) == 1 and not released(tickets)
        assert tickets[0].done.wait(1) and released(tickets)
        assert c.transport.writes == (b"K 38 1\n", b"K 38 0\n")
        assert not engine.keyboard.leases
        engine.keyboard.hold("Option", 1)
        engine.transaction = object()
        with pytest.raises(ValueError):
            release_for_layout(engine)
        assert engine.keyboard.leases
        engine.transaction = None
        engine.shutdown()
    finally:
        c.stop()
        assert c.closed.wait(1)
