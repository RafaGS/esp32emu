"""Machine-independent logical keyboard positions to USB HID usages.

The mapping describes keyboard positions, not generated characters.
No ADB, guest layout, transport, GUI or session dependency is required.
"""

from types import MappingProxyType

from .hid_protocol import valid_usage


def _build_mapping():
    mapping = {
        chr(ord("A") + index): 0x04 + index
        for index in range(26)
    }

    mapping.update({
        key: 0x1E + index
        for index, key in enumerate("1234567890")
    })

    mapping.update({
        "Return": 0x28,
        "Esc": 0x29,
        "Delete": 0x2A,
        "Tab": 0x2B,
        "Space": 0x2C,
        "-": 0x2D,
        "=": 0x2E,
        "[": 0x2F,
        "]": 0x30,
        "\\": 0x31,
        "NonUSHash": 0x32,
        ";": 0x33,
        "'": 0x34,
        "`": 0x35,
        ",": 0x36,
        ".": 0x37,
        "/": 0x38,
        "Caps": 0x39,
        "PrintScreen": 0x46,
        "ScrollLock": 0x47,
        "Pause": 0x48,
        "Insert": 0x49,
        "Home": 0x4A,
        "PgUp": 0x4B,
        "Del": 0x4C,
        "End": 0x4D,
        "PgDn": 0x4E,
        "Right": 0x4F,
        "Left": 0x50,
        "Down": 0x51,
        "Up": 0x52,
        "Clear": 0x53,
        "KP/": 0x54,
        "KP*": 0x55,
        "KP-": 0x56,
        "KP+": 0x57,
        "Enter": 0x58,
        "KP0": 0x62,
        "KP.": 0x63,
        "ISO": 0x64,
        "Menu": 0x65,
        "KP=": 0x67,
        "Help": 0x75,
        "Control": 0xE0,
        "Shift": 0xE1,
        "Option": 0xE2,
        "Command": 0xE3,
        "RControl": 0xE4,
        "RShift": 0xE5,
        "ROption": 0xE6,
        "RCommand": 0xE7,
    })

    mapping.update({
        f"F{index}": 0x3A + index - 1
        for index in range(1, 13)
    })

    mapping.update({
        f"F{index}": 0x68 + index - 13
        for index in range(13, 25)
    })

    mapping.update({
        f"KP{index}": 0x59 + index - 1
        for index in range(1, 10)
    })

    if len(set(mapping.values())) != len(mapping):
        raise RuntimeError("Duplicate keyboard usage")

    if not all(valid_usage(value) for value in mapping.values()):
        raise RuntimeError("Unsupported keyboard usage")

    return MappingProxyType(mapping)


LOGICAL_USAGES = _build_mapping()


def logical_usage(name: str) -> int:
    """Resolve an exact logical position or reject it without fallback."""

    if type(name) is not str:
        raise ValueError("Invalid logical keyboard position")

    try:
        return LOGICAL_USAGES[name]
    except KeyError:
        raise ValueError(
            f"Unsupported logical keyboard position: {name!r}"
        ) from None
