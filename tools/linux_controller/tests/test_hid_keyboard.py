import pytest

from mac3_controller.core.hid_keyboard import (
    LOGICAL_USAGES,
    logical_usage,
)
from mac3_controller.core.hid_protocol import (
    HIDOperation,
    HIDToken,
    encode_command,
    valid_usage,
)
from mac3_controller.layouts import rows
from mac3_controller.profile import Mac3Profile


# Independent expected HID position table.
EXPECTED = {}

for first, names in (
    (0x04, "A B C D E F G H I J K L M N O P Q R S T U V W X Y Z"),
    (0x1E, "1 2 3 4 5 6 7 8 9 0"),
    (0x28, "Return Esc Delete Tab Space - = [ ] \\ NonUSHash ; ' ` , . / Caps"),
    (0x3A, "F1 F2 F3 F4 F5 F6 F7 F8 F9 F10 F11 F12"),
    (0x46, "PrintScreen ScrollLock Pause Insert Home PgUp Del End PgDn Right Left Down Up"),
    (0x53, "Clear KP/ KP* KP- KP+ Enter KP1 KP2 KP3 KP4 KP5 KP6 KP7 KP8 KP9 KP0 KP. ISO Menu"),
    (0x67, "KP= F13 F14 F15 F16 F17 F18 F19 F20 F21 F22 F23 F24"),
    (0x75, "Help"),
    (0xE0, "Control Shift Option Command RControl RShift ROption RCommand"),
):
    for offset, name in enumerate(names.split()):
        assert name not in EXPECTED
        EXPECTED[name] = first + offset


@pytest.mark.parametrize(
    "name,expected",
    tuple(EXPECTED.items()),
)
def test_exact_usage(name, expected):
    assert logical_usage(name) == expected
    assert valid_usage(expected)


def test_exact_mapping_inventory():
    assert dict(LOGICAL_USAGES) == EXPECTED


def test_mapping_is_immutable():
    with pytest.raises(TypeError):
        LOGICAL_USAGES["A"] = 0


def test_no_duplicate_usages():
    assert len(LOGICAL_USAGES) == len(set(LOGICAL_USAGES.values()))


@pytest.mark.parametrize("layout", ["ES", "US"])
def test_all_graphical_positions_supported(layout):
    profile = Mac3Profile()

    names = {
        key.name
        for row in rows(profile, layout)
        for key in row
    }

    assert names
    assert names <= LOGICAL_USAGES.keys()


@pytest.mark.parametrize(
    "name",
    [
        "", "a", "ñ", "Ñ", "Ç", "á", "é",
        "!", "@", "€", "A ", " A", "F25",
        "KP10", "Unknown", "Mouse", "A\n",
        None, True, False, 4, 4.0, b"A", [], {},
    ],
)
def test_unsupported_positions_fail_closed(name):
    with pytest.raises(ValueError):
        logical_usage(name)


@pytest.mark.parametrize(
    "left,right",
    [
        ("Control", "RControl"),
        ("Shift", "RShift"),
        ("Option", "ROption"),
        ("Command", "RCommand"),
    ],
)
def test_modifier_sides_remain_distinct(left, right):
    assert logical_usage(right) == logical_usage(left) + 4


def test_keypad_and_main_keyboard_are_distinct():
    for index in range(10):
        assert logical_usage(str(index)) != logical_usage(f"KP{index}")

    assert logical_usage("Return") != logical_usage("Enter")
    assert logical_usage(".") != logical_usage("KP.")
    assert logical_usage("/") != logical_usage("KP/")


def test_backslash_positions_are_distinct():
    assert logical_usage("\\") == 0x31
    assert logical_usage("NonUSHash") == 0x32
    assert logical_usage("ISO") == 0x64


@pytest.mark.parametrize(
    "name,usage",
    tuple(EXPECTED.items()),
)
@pytest.mark.parametrize(
    "operation,opcode",
    [
        (HIDOperation.DOWN, "D"),
        (HIDOperation.UP, "U"),
    ],
)
def test_mapping_to_wire(name, usage, operation, opcode):
    token = HIDToken(1, 2)

    wire = encode_command(
        operation,
        token=token,
        usage=logical_usage(name),
    )

    assert wire == (
        f"H {opcode} {1:016X}{2:016X} {usage:02X}\n"
    ).encode("ascii")


def test_legacy_profile_preserved():
    profile = Mac3Profile()

    assert profile.key("A", True) == b"K 00 1"
    assert profile.key("A", False) == b"K 00 0"
    assert profile.key("A") == b"k 00"

    assert profile.key("Shift", True) == b"K 38 1"
    assert profile.key("RShift", True) == b"K 38 1"

    assert logical_usage("Shift") == 0xE1
    assert logical_usage("RShift") == 0xE5
