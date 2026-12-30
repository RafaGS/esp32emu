"""Consulta del escritorio sin tocar Tk ni las preferencias del usuario."""

import os
import json
import subprocess
from queue import Empty, SimpleQueue
from threading import Event, Thread

CINNAMON = "org.cinnamon.desktop.interface"
GNOME = "org.gnome.desktop.interface"


# Optional test-runner context. Only the read-only gsettings subprocess
# sees these desktop paths; application preferences remain isolated.
_CONTEXT_KEYS=("HOME","XDG_CONFIG_HOME","XDG_DATA_HOME","XDG_CACHE_HOME")
def desktop_read_env(environ=None):
    environ=os.environ if environ is None else environ
    raw=environ.get("LINUX_CONTROLLER_DESKTOP_CONTEXT")
    if raw is None:
        return None
    context=json.loads(raw)
    if type(context) is not dict or set(context)!=set(_CONTEXT_KEYS):
        raise ValueError("Invalid desktop context")
    env=dict(environ)
    env.pop("LINUX_CONTROLLER_DESKTOP_CONTEXT",None)
    for key in _CONTEXT_KEYS:
        value=context[key]
        if value is None:
            env.pop(key,None)
        elif type(value) is str and value.startswith("/") and "\x00" not in value:
            env[key]=value
        else:
            raise ValueError("Invalid desktop path")
    return env


def setting(schema, key):
    try:
        result = subprocess.run(
            ["gsettings", "get", schema, key],
            capture_output=True,
            timeout=0.6,
            check=True,
            text=True,
            env=desktop_read_env(),
        )
    except (OSError, subprocess.SubprocessError, UnicodeError, ValueError):
        return ""
    return result.stdout.strip().strip("'").lower()


def _scheme(value):
    value=value.strip().lower()
    if value in ("prefer-dark","dark"):
        return "dark"
    if value in ("prefer-light","light"):
        return "light"
    return None


def _gtk(value):
    name=value.strip().lower()
    if "dark" in name or "black" in name:
        return "dark"
    if "light" in name or name in ("adwaita","mint-y","mint-x","materia"):
        return "light"
    return None


def detect(read=setting, desktop=None):
    desktop = os.environ.get("XDG_CURRENT_DESKTOP", "") if desktop is None else desktop
    # Cinnamon tracks the active GTK theme; an unrelated GNOME preference
    # must not override a recognized Cinnamon theme.
    schemas=(CINNAMON,GNOME) if "cinnamon" in desktop.lower() else (GNOME,CINNAMON)
    for schema in schemas:
        checks=((_gtk,"gtk-theme"),(_scheme,"color-scheme")) if schema==CINNAMON else ((_scheme,"color-scheme"),(_gtk,"gtk-theme"))
        for interpret,key in checks:
            choice=interpret(read(schema,key))
            if choice:
                return choice
    return "dark"


class ThemeMonitor:
    def __init__(self, root, apply):
        self.root = root
        self.apply = apply
        self.timer = self.stop_event = None
        self.current = None

    def stop(self):
        if self.stop_event is not None:
            self.stop_event.set()
            self.stop_event = None
        if self.timer is not None:
            self.root.after_cancel(self.timer)
            self.timer = None

    def select(self, mode):
        self.stop()
        if mode != "system":
            self._show(mode)
            return
        self._show(self.current or "dark")
        stop = self.stop_event = Event()
        results = SimpleQueue()

        def run():
            while not stop.is_set():

                def read(schema, key):
                    return "" if stop.is_set() else setting(schema, key)

                value = detect(read)
                if stop.is_set():
                    return
                results.put(value)
                if stop.wait(4):
                    return

        def poll():
            if stop.is_set():
                return
            try:
                self._show(results.get_nowait())
            except Empty:
                pass
            self.timer = self.root.after(200, poll)

        Thread(target=run, daemon=True, name="desktop-theme").start()
        poll()

    def _show(self, theme):
        if theme != self.current:
            self.apply(theme)
            self.current = theme
