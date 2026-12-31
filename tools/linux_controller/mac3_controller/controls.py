import tkinter as tk
from dataclasses import replace
from tkinter import ttk

from .layouts import release_for_layout, released
from .preferences import LAYOUTS, MODES


def preferred_port(ports, current=""):
    if current and current in ports:
        return current
    if "/dev/ttyACM1" in ports:
        return "/dev/ttyACM1"
    return ports[0] if ports else ""


class Options(ttk.Frame):
    def __init__(self, parent, app):
        super().__init__(parent, style="Panel.TFrame", padding=(10, 5))
        self.app = app
        self.layout = tk.StringVar(self, value=app.preferences.layout)
        self.mode = tk.StringVar(self, value=app.preferences.mode)
        self.layout_buttons = {}
        for label, values, variable, callback in (
            ("Teclado", LAYOUTS, self.layout, self.change_layout),
            ("Apariencia", MODES, self.mode, self.change_mode),
        ):
            ttk.Label(self, text=label, style="Panel.TLabel").pack(
                side="left", padx=(8, 10)
            )
            for value, text in values.items():
                button = ttk.Radiobutton(
                    self,
                    style="Toolbutton",
                    text=text,
                    value=value,
                    variable=variable,
                    command=callback,
                    takefocus=False,
                )
                button.pack(side="left", padx=1)
                if variable is self.layout:
                    self.layout_buttons[value] = button
            ttk.Frame(self, width=18, style="Panel.TFrame").pack(side="left")
        self.machine_label = ttk.Label(self, text="Mac3  /  1.1", style="Panel.TLabel")
        self.machine_label.pack(side="right", padx=6)

    def save(self, **changes):
        self.app.preferences = replace(self.app.preferences, **changes)
        try:
            self.app.preferences.save()
        except OSError as exc:
            self.app.log(f"No se pudieron guardar las preferencias · {exc}")

    def change_mode(self):
        if self.app.closing is not None:
            return
        value = self.mode.get()
        if value != self.app.preferences.mode:
            self.app.monitor.select(value)
            self.save(mode=value)

    def change_layout(self):
        app = self.app
        layout = self.layout.get()
        self.layout.set(app.preferences.layout)
        if app.switching or app.closing is not None or layout == app.preferences.layout:
            return
        engine = app.manager.inputs
        if engine and getattr(engine, "ordered_keyboard", False) is True:
            try:
                token = engine.begin_layout_change()
            except ValueError as exc:
                app.log(exc)
                return
            app.switching = True
            try:
                app.keyboard.cancel_gestures()
                app.log("Liberando teclas HID antes de cambiar la distribución…")
                self.finish_managed_layout(layout, token, engine)
            except Exception as exc:  # noqa: BLE001 - fail closed on UI errors
                engine.abort_layout_change(token)
                app.switching = False
                app.log(exc)
            return
        try:
            tickets = release_for_layout(app.manager.inputs)
        except ValueError as exc:
            app.log(exc)
            return
        app.switching = True
        if tickets:
            app.log("Liberando teclas antes de cambiar la distribución…")
        self.finish_layout(layout, tickets, app.manager.inputs)

    def finish_managed_layout(self, layout, token, engine):
        app = self.app
        if app.closing is not None:
            engine.abort_layout_change(token)
            return
        previous = app.preferences.layout
        rebuilt = False
        waiting = False
        try:
            if app.manager.inputs is not engine:
                raise ValueError("Cambio cancelado por nueva sesión")
            if not engine.layout_ready(token):
                self.after(20, self.finish_managed_layout, layout, token, engine)
                waiting = True
                return
            # Rebuild before releasing the UI-level gate; no nested event loop.
            rebuilt = True
            app.keyboard.rebuild(layout)
            self.layout.set(layout)
            engine.finish_layout_change(token)
        except Exception as exc:  # noqa: BLE001 - fail closed on UI errors
            engine.abort_layout_change(token)
            if rebuilt and app.manager.inputs is engine:
                try:
                    app.keyboard.rebuild(previous)
                    self.layout.set(previous)
                except Exception as restore_exc:  # noqa: BLE001
                    app.log(restore_exc)
            app.log(exc)
        else:
            # The UI layout has committed; saving follows the legacy policy.
            self.save(layout=layout)
        finally:
            # Pending barriers return above; keep their gate until the callback.
            if not waiting:
                app.switching = False
                app.keyboard.update_keys()

    def finish_layout(self, layout, tickets, engine):
        app = self.app
        if app.closing is not None:
            return
        try:
            if app.manager.inputs is not engine:
                raise ValueError("Cambio cancelado por nueva sesión")
            if not released(tickets):
                self.after(20, self.finish_layout, layout, tickets, engine)
                return
            app.keyboard.rebuild(layout)
            self.layout.set(layout)
            self.save(layout=layout)
        except ValueError as exc:
            app.log(exc)
        app.switching = False
        app.keyboard.update_keys()


def select_device(devices, connection_profile, previous_device=None, previous_route=None):
    """Select an unambiguous compatible device without probing hardware.

    Returns ``(device, route)`` or ``(None, None)``. An invalid previous
    selection is never silently replaced by another candidate.
    """
    from .transports.configuration import ResolutionStatus, resolve_transport_configuration
    from .transports.revalidation import RevalidationStatus, revalidate_device

    devices = tuple(devices)
    if previous_device is not None or previous_route is not None:
        if previous_device is None or previous_route is None:
            return None, None
        check = revalidate_device(previous_device, previous_route, devices)
        if check.status is not RevalidationStatus.COHERENT or check.current_device is None:
            return None, None
        result = resolve_transport_configuration(check.current_device, connection_profile)
        if result.status is ResolutionStatus.VALID:
            return check.current_device, previous_route
        return None, None

    candidates = []
    for device in devices:
        if device.conflicts or not device.routes:
            continue
        result = resolve_transport_configuration(device, connection_profile)
        if result.status is ResolutionStatus.VALID:
            candidates.extend((device, route) for route in device.routes)
    return candidates[0] if len(candidates) == 1 else (None, None)
