"""Superficie de teclado. Solo envía identificadores lógicos al motor."""

import tkinter as tk

from .core.hid_keyboard import LOGICAL_USAGES
from .layouts import KEY_COLORS, category, rows

# Primer identificador de cada bloque. Las filas ES y US tienen distinta longitud.
NAV = (None, "Help", "Del", None, "Up", "Left")
NUM = (None, "Clear", "KP7", "KP4", "KP1", "KP0")
WIDTHS = {
    "Tab": 1.5,
    "Delete": 2,
    "Return": 2,
    "Caps": 1.75,
    "Shift": 1.8,
    "RShift": 2.4,
    "Space": 6,
    "Command": 1.8,
    "RCommand": 1.8,
    "Control": 1.6,
    "RControl": 1.6,
    "Option": 1.5,
    "ROption": 1.5,
    "KP0": 2,
}


def positions(keys, width):
    unit = width / 22.6
    for i, row in enumerate(keys):
        names = [key.name for key in row]
        pad = names.index(NUM[i]) if NUM[i] else len(names)
        nav = names.index(NAV[i]) if NAV[i] else pad
        for group, left, span in (
            (row[:nav], 0, 15),
            (row[nav:pad], 16.3 if i == 4 else 15.3, 1 if i == 4 else 3),
            (row[pad:], 18.6, 4),
        ):
            if not group:
                continue
            if i == 0:
                for j, key in enumerate(group):
                    x = 0 if not j else 1.65 + (j - 1) * 1.1 + ((j - 1) // 4) * 0.21
                    yield key, x * unit, 0, (x + 1.05) * unit, 37
                continue
            weights = [WIDTHS.get(k.name, 1) for k in group]
            step = unit * span / sum(weights)
            x = unit * left
            for key, weight in zip(group, weights, strict=True):
                yield key, x, 37 + (i - 1) * 44, x + weight * step, 37 + i * 44
                x += weight * step


class KeyboardPanel(tk.Canvas):
    def __init__(self, parent, app):
        super().__init__(parent, height=260, highlightthickness=0, bd=0)
        self.app = app
        self.profile = app.manager.profile
        self.palette = None
        self.boxes = {}
        self.hover = self.pressed = self.held = None
        self._pressed_keyboard = self._held_keyboard = None
        self.state_cache = None
        self.rebuild(app.preferences.layout)
        self.bind("<Configure>", lambda e: self.draw())
        self.bind("<Motion>", lambda e: self.highlight(self.hit(e)))
        self.bind("<Leave>", lambda e: self.highlight(None))
        self.bind("<ButtonPress-1>", self.press)
        self.bind("<ButtonRelease-1>", self.click)
        self.bind("<ButtonPress-3>", self.hold)
        self.bind("<ButtonRelease-3>", self.release)

    def cancel_gestures(self):
        # The engine revokes leases on focus loss and disconnect. A late
        # ButtonRelease must never act on the next session.
        self.hover = self.pressed = self.held = None
        self._pressed_keyboard = self._held_keyboard = None
        self.config(cursor="")
        self.state_cache = None

    def rebuild(self, layout):
        self.key_rows = rows(self.profile, layout)
        self.cancel_gestures()
        self.draw()

    def hit(self, event):
        for name, (x, y, r, b, _) in self.boxes.items():
            if x <= event.x <= r and y <= event.y <= b and self.allowed(name):
                return name
        return None

    def allowed(self, name):
        engine = self.app.manager.inputs
        if engine and getattr(engine, "ordered_keyboard", False) is True:
            return self.app.enabled and name in LOGICAL_USAGES
        return (
            self.app.enabled
            and self.profile.modifiers.get(name, name) in self.profile.keys
        )

    def highlight(self, name):
        if self.hover != name:
            old, self.hover = self.hover, name
            self.config(cursor="hand2" if name else "")
            self.paint(old)
            self.paint(name)

    def press(self, event):
        self.pressed = self.hit(event)
        self._pressed_keyboard = self.app.manager.inputs.keyboard if self.pressed else None
        self.paint(self.pressed)

    def click(self, event):
        name, self.pressed = self.pressed, None
        producer, self._pressed_keyboard = self._pressed_keyboard, None
        if name and name == self.hit(event) and producer is self.app.manager.inputs.keyboard:
            k = producer
            managed = getattr(self.app.manager.inputs, "ordered_keyboard", False) is True
            sticky = name in self.profile.modifiers or (not managed and name in self.profile.locks)
            self.app.call(k.toggle if sticky else k.tap, name)
        self.paint(name)

    def hold(self, event):
        name = self.hit(event)
        if name and name not in self.profile.locks and not self.held:
            keyboard = self.app.manager.inputs.keyboard
            self.app.call(keyboard.hold, name, "pad")
            if (name, "pad") in keyboard.leases.get(keyboard.canonical(name), ()):
                self.held = name
                self._held_keyboard = keyboard
            self.paint(name)

    def release(self, event):
        name, self.held = self.held, None
        producer, self._held_keyboard = self._held_keyboard, None
        engine = self.app.manager.inputs
        if name:
            if engine and producer is engine.keyboard:
                self.app.call(producer.release, name, "pad")
            self.paint(name)

    def draw(self):
        if not self.palette:
            return
        self.delete("all")
        self.boxes.clear()
        for key, x, y, r, b in positions(
            self.key_rows, max(1, self.winfo_width() - 12)
        ):
            self.boxes[key.name] = (round(x) + 8, y + 3, round(r) + 4, b - 3, key)
            self.paint(key.name)

    def paint(self, name):
        if name not in self.boxes:
            return
        x, y, r, b, key = self.boxes[name]
        tag = "key" + str(ord(name)) if len(name) == 1 else "key" + name
        self.delete(tag)
        engine = self.app.manager.inputs
        active = engine and engine.keyboard.canonical(name) in engine.keyboard.leases
        enabled = self.allowed(name)
        down = active or (enabled and self.pressed == name)
        offset = 2 if down else -1 if enabled and self.hover == name else 0
        bg, fg = KEY_COLORS[category(name)]

        def shape(top, bottom, fill, edge, width):
            points = (
                x + 5,
                top,
                r - 5,
                top,
                r,
                top,
                r,
                top + 5,
                r,
                bottom - 5,
                r,
                bottom,
                r - 5,
                bottom,
                x + 5,
                bottom,
                x,
                bottom,
                x,
                bottom - 5,
                x,
                top + 5,
                x,
                top,
            )
            self.create_polygon(
                points, smooth=True, fill=fill, outline=edge, width=width, tags=tag
            )

        shape(y + 2, b + 2, self.palette.shadow, "", 0)
        y += offset
        b += offset
        edge = (
            self.palette.accent
            if active or (enabled and self.hover == name)
            else self.palette.shadow
        )
        shape(y, b, bg, edge, 3 if active else 1)
        if not enabled:
            self.create_rectangle(
                x + 2,
                y + 2,
                r - 2,
                b - 2,
                outline="",
                fill=self.palette.panel,
                stipple="gray25",
                tags=tag,
            )
        size = min(14, max(9, int((r - x - 3) / (max(1, len(key.label)) * 0.61))))
        self.create_text(
            (x + r) / 2,
            (y + b) / 2 + (3 if key.shift else 0),
            text=key.label,
            fill=fg,
            font=("DejaVu Sans", -size, "bold" if len(key.label) == 1 else "normal"),
            tags=tag,
        )
        if key.shift:
            self.create_text(
                r - 5,
                y + 2,
                anchor="ne",
                text=key.shift,
                fill=fg,
                font=("DejaVu Sans", -10),
                tags=tag,
            )

    def update_keys(self):
        engine = self.app.manager.inputs
        state = (
            self.app.enabled,
            frozenset(engine.keyboard.leases) if engine else frozenset(),
        )
        if engine and engine.stopped and (self.held or self.pressed):
            self.cancel_gestures()
        if self.state_cache != state:
            previous, self.state_cache = self.state_cache, state
            if not previous or previous[0] != state[0]:
                if not state[0]:
                    self.hover = self.pressed = None
                    self._pressed_keyboard = None
                    self.config(cursor="")
                self.draw()
            else:
                changed = previous[1] ^ state[1]
                for name in self.boxes:
                    if (engine.keyboard.canonical(name) if engine else self.profile.modifiers.get(name, name)) in changed:
                        self.paint(name)
