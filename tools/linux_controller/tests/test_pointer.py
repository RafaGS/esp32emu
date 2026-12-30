"""Regresiones locales de MLC-001. No miden entrega de eventos del servidor."""

import struct
from types import SimpleNamespace
from unittest.mock import Mock, call

import pytest
from Xlib import X
from Xlib.ext import xinput as xi

from mac3_controller import pointer


@pytest.fixture
def connection(monkeypatch):
    display = Mock()
    display.display.get_extension_major.return_value = 131
    display.query_extension.return_value.major_opcode = 131
    window = display.screen.return_value.root.create_window.return_value
    window.grab_pointer.return_value = X.GrabSuccess
    query = Mock(return_value=SimpleNamespace(major_version=2, minor_version=2))
    monkeypatch.setattr(pointer.display, "Display", lambda: display)
    monkeypatch.setattr(xi, "XIQueryVersion", query)
    return display, query


def test_explicit_xi22(connection):
    d, query = connection
    p = pointer.RelativePointer()
    d.xinput_query_version.assert_not_called()
    d.display.get_extension_major.assert_called_once_with(xi.extname)
    query.assert_called_once_with(
        display=d.display, opcode=131, major_version=2, minor_version=2
    )
    d.screen.return_value.root.xinput_select_events.assert_called_once_with(
        [(xi.AllMasterDevices, xi.RawMotionMask)]
    )
    d.close.assert_not_called()
    p.close()
    d.close.assert_called_once_with()


@pytest.mark.parametrize("version", [(1, 9), (2, 0), (2, 1)])
def test_old_server(connection, version):
    d, query = connection
    query.return_value = SimpleNamespace(
        major_version=version[0], minor_version=version[1]
    )
    with pytest.raises(RuntimeError, match=r"XInput 2\.2"):
        pointer.RelativePointer()
    d.screen.assert_not_called()
    d.close.assert_called_once_with()


def test_failed_negotiation(connection):
    d, query = connection
    query.side_effect = OSError("XIQueryVersion")
    with pytest.raises(OSError, match="XIQueryVersion"):
        pointer.RelativePointer()
    d.screen.assert_not_called()
    d.close.assert_called_once_with()


def raw(mask, *values):
    # GenericEvent sin los primeros 10 bytes. Valores procesados deliberadamente distintos.
    data = bytearray(22)
    struct.pack_into("=H", data, 12, 1)
    data += mask.to_bytes(4, "little")
    data += struct.pack("=iI", 99, 0) * len(values)
    for value in values:
        data += struct.pack("=iI", *divmod(int(value * 2**32), 2**32))
    return SimpleNamespace(
        type=35, extension=131, evtype=xi.RawMotion, data=bytes(data)
    )


@pytest.mark.parametrize(
    "event,expected",
    [
        (raw(1, 7), [7, 0]),
        (raw(2, -8), [0, -8]),
        (raw(3, -4, 9), [-4, 9]),
        (raw(3, 3.5, -1.25), [3.5, -1.25]),
        (raw(7, -2, -3, 20), [-2, -3]),
        (raw(4, 4), [0, 0]),
    ],
)
def test_raw_axes(event, expected):
    assert pointer.delta(event.data) == expected


def drain(p, engine, *events):
    p.d.pending_events.side_effect = [1] * len(events) + [0]
    p.d.next_event.side_effect = events
    p.drain(engine)


def test_fractional_motion_across_polls(connection):
    p = pointer.RelativePointer()
    engine = Mock(enabled=True)
    for _ in range(3):
        drain(p, engine, raw(3, 0.25, -0.25))
    engine.mouse.move.assert_not_called()
    drain(p, engine, raw(3, 0.75, -0.75), raw(3, 0.5, -0.5))
    assert engine.mouse.move.call_args_list == [call(1, -1), call(1, -1)]
    assert p.rx == p.ry == 0


def test_button_order_and_suspension(connection):
    p = pointer.RelativePointer()
    engine = Mock(enabled=True)
    down = SimpleNamespace(type=X.ButtonPress, detail=1)
    up = SimpleNamespace(type=X.ButtonRelease, detail=1)
    right = SimpleNamespace(type=X.ButtonPress, detail=3)
    drain(p, engine, right, down, raw(3, 2, -1), up, down)
    engine.enabled = False
    drain(p, engine, raw(1, 5), up, down)
    assert engine.mouse.mock_calls == [
        call.button(True),
        call.move(2, -1),
        call.button(False),
        call.button(True),
        call.button(False),
    ]
