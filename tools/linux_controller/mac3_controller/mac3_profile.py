"""Macintosh-specific profile, key positions and legacy console codec."""
import os
from types import MappingProxyType
from .core.models import (
    DEFAULT_MAC3_USB_NATIVE,
    DEFAULT_MAC3_USB_UART,
    MachineCapabilities,
)

# HID usages 04..64 and 67. Non-US 32 shares the backslash position.
CODES = {
    "ISO": 0x0A,  # main/main.c:257, HID 0x64
    "A": 0x00,
    "B": 0x0B,
    "C": 0x08,
    "D": 0x02,
    "E": 0x0E,
    "F": 0x03,
    "G": 0x05,
    "H": 0x04,
    "I": 0x22,
    "J": 0x26,
    "K": 0x28,
    "L": 0x25,
    "M": 0x2E,
    "N": 0x2D,
    "O": 0x1F,
    "P": 0x23,
    "Q": 0x0C,
    "R": 0x0F,
    "S": 0x01,
    "T": 0x11,
    "U": 0x20,
    "V": 0x09,
    "W": 0x0D,
    "X": 0x07,
    "Y": 0x10,
    "Z": 0x06,
    "1": 0x12,
    "2": 0x13,
    "3": 0x14,
    "4": 0x15,
    "5": 0x17,
    "6": 0x16,
    "7": 0x1A,
    "8": 0x1C,
    "9": 0x19,
    "0": 0x1D,
    "Return": 0x24,
    "Esc": 0x35,
    "Delete": 0x33,
    "Tab": 0x30,
    "Space": 0x31,
    "-": 0x1B,
    "=": 0x18,
    "[": 0x21,
    "]": 0x1E,
    "\\": 0x2A,
    ";": 0x29,
    "'": 0x27,
    "`": 0x32,
    ",": 0x2B,
    ".": 0x2F,
    "/": 0x2C,
    "Caps": 0x39,
    "F1": 0x7A,
    "F2": 0x78,
    "F3": 0x63,
    "F4": 0x76,
    "F5": 0x60,
    "F6": 0x61,
    "F7": 0x62,
    "F8": 0x64,
    "F9": 0x65,
    "F10": 0x6D,
    "F11": 0x67,
    "F12": 0x6F,
    "F13": 0x69,
    "F14": 0x6B,
    "F15": 0x71,
    "Help": 0x72,
    "Home": 0x73,
    "PgUp": 0x74,
    "Del": 0x75,
    "End": 0x77,
    "PgDn": 0x79,
    "Right": 0x7C,
    "Left": 0x7B,
    "Down": 0x7D,
    "Up": 0x7E,
    "Clear": 0x47,
    "KP/": 0x4B,
    "KP*": 0x43,
    "KP-": 0x4E,
    "KP+": 0x45,
    "Enter": 0x4C,
    "KP1": 0x53,
    "KP2": 0x54,
    "KP3": 0x55,
    "KP4": 0x56,
    "KP5": 0x57,
    "KP6": 0x58,
    "KP7": 0x59,
    "KP8": 0x5B,
    "KP9": 0x5C,
    "KP0": 0x52,
    "KP.": 0x41,
    "KP=": 0x51,
    "Control": 0x3B,
    "Shift": 0x38,
    "Option": 0x3A,
    "Command": 0x37,
}


class Mac3Profile:
    machine_id = "mac3"
    name = "Macintosh · Mac3"
    version = "1.1"
    capabilities = MachineCapabilities(
        keyboard=True, mouse_relative=True, screen_capture=True, text_input=True
    )
    layout = tuple(
        tuple(row.split())
        for row in (
            "Esc F1 F2 F3 F4 F5 F6 F7 F8 F9 F10 F11 F12 F13 F14 F15",
            "` 1 2 3 4 5 6 7 8 9 0 - = Delete Help Home PgUp Clear KP= KP/ KP*",
            "Tab Q W E R T Y U I O P [ ] \\ Del End PgDn KP7 KP8 KP9 KP-",
            "Caps A S D F G H J K L ; ' Return KP4 KP5 KP6 KP+",
            "Shift Z X C V B N M , . / RShift Up KP1 KP2 KP3 Enter",
            "Control Option Command Space RCommand ROption RControl Left Down Right KP0 KP.",
        )
    )
    locks = frozenset({"Caps"})
    # Qualified Mac3 behavior. Other profiles must define their own policy.
    managed_one_shot_modifiers = ("Shift","RShift","Control","RControl","Option","ROption","Command","RCommand")
    managed_latched_locks = frozenset({"Caps"})
    supported_keyboard_layouts = ("US", "ES")
    keyboard_geometry = "mac3_extended"

    def keyboard_rows(self, layout):
        if layout not in self.supported_keyboard_layouts:
            raise ValueError("Distribución de teclado no soportada")
        result = [list(row) for row in self.layout]
        if layout == "ES":
            result[2].remove("\\")
            result[3].insert(result[3].index("Return"), "\\")
            result[4].insert(1, "ISO")
        return tuple(tuple(row) for row in result)

    def managed_positions(self):
        from .core.hid_keyboard import LOGICAL_USAGES
        return frozenset(
            name for name, usage in LOGICAL_USAGES.items()
            if self.modifiers.get(name, name) in self.keys
            and (0x04 <= usage <= 0x64 or usage == 0x67 or 0xE0 <= usage <= 0xE7)
        )
    keys = MappingProxyType(CODES)
    modifiers = MappingProxyType(
        {
            side + k: k
            for k in ("Shift", "Control", "Option", "Command")
            for side in ("", "R")
        }
    )

    def config(self, path):
        return (
            DEFAULT_MAC3_USB_NATIVE
            if "usbmodem" in path
            or os.path.basename(os.path.realpath(path)).startswith("ttyACM")
            else DEFAULT_MAC3_USB_UART
        )

    def key(self, name, down=None):
        code = self.keys[self.modifiers.get(name, name)]
        return (
            f"k {code:02X}" if down is None else f"K {code:02X} {int(down)}"
        ).encode()

    def text(self, text):
        if (
            not text
            or text.startswith(" ")
            or "\\n" in text
            or any(not (" " <= c <= "~" or c in "\n\t\b") for c in text)
        ):
            raise ValueError(
                "Texto US no representable, espacio inicial o escape ambiguo"
            )
        data = b"T " + text.replace("\n", "\\n").encode("ascii")
        if len(data) > 127:
            raise ValueError("Máximo 125 bytes con escapes")
        return data

    def mouse(self, x, y, button):
        return f"m {x} {y} {int(button)}".encode("ascii")

    def capture(self):
        from .screen import ScreenCapture

        return b"s", ScreenCapture(machine_id=self.machine_id)
