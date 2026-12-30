"""XI2 raw valuators on a private X connection. No MotionNotify warping."""

import struct

from Xlib import X, display
from Xlib.ext import xinput as xi


def delta(data):
    # GenericEvent.data starts at byte 10 of xXIRawEvent.
    mask_len = 4 * struct.unpack_from("=H", data, 12)[0]
    mask = int.from_bytes(data[22 : 22 + mask_len], "little")
    offset = 22 + mask_len + 8 * mask.bit_count()
    result = []
    for bit in (1, 2):
        value = 0
        if mask & bit:
            whole, fraction = struct.unpack_from("=iI", data, offset)
            value = whole + fraction / 2**32
            offset += 8
        result.append(value)
    return result


class RelativePointer:
    def __init__(self):
        self.d = display.Display()
        try:
            version = xi.XIQueryVersion(
                display=self.d.display,
                opcode=self.d.display.get_extension_major(xi.extname),
                major_version=2,
                minor_version=2,
            )
            if (version.major_version, version.minor_version) < (2, 2):
                raise RuntimeError(
                    "La captura relativa requiere XInput 2.2"
                )
            self.opcode = self.d.query_extension("XInputExtension").major_opcode
            root = self.d.screen().root
            p = root.query_pointer()
            window = root.create_window(
                p.root_x,
                p.root_y,
                1,
                1,
                0,
                0,
                X.InputOnly,
                X.CopyFromParent,
                override_redirect=True,
            )
            window.map()
            root.xinput_select_events([(xi.AllMasterDevices, xi.RawMotionMask)])
            status = window.grab_pointer(
                False,
                X.ButtonPressMask | X.ButtonReleaseMask,
                X.GrabModeAsync,
                X.GrabModeAsync,
                window,
                X.NONE,
                X.CurrentTime,
            )
            if status != X.GrabSuccess:
                raise RuntimeError("No se pudo capturar el puntero")
            self.d.sync()
            self.rx = self.ry = 0
        except Exception:
            self.close()
            raise

    def close(self):
        self.d.close()

    def drain(self, engine):
        for _ in range(512):
            if not self.d.pending_events():
                break
            e = self.d.next_event()
            if e.type in (X.ButtonPress, X.ButtonRelease) and e.detail == 1:
                if engine.enabled or e.type == X.ButtonRelease:
                    engine.mouse.button(e.type == X.ButtonPress)
            elif (
                engine.enabled
                and e.type == 35
                and e.extension == self.opcode
                and e.evtype == xi.RawMotion
            ):
                dx, dy = delta(e.data)
                self.rx += dx
                self.ry += dy
                x, y = int(self.rx), int(self.ry)
                self.rx -= x
                self.ry -= y
                if x or y:
                    engine.mouse.move(x, y)
