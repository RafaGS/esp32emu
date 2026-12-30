"""Preferencias visuales. Nunca se persiste el estado de una sesión."""

import json
import os
from dataclasses import dataclass
from pathlib import Path
from tempfile import NamedTemporaryFile

LAYOUTS = {"ES": "ES · Español ISO", "US": "US · Inglés ANSI"}
MODES = {"system": "Sistema", "light": "Claro", "dark": "Oscuro"}


def config_path():
    root = Path(os.environ.get("XDG_CONFIG_HOME", ""))
    if not root.is_absolute():
        root = Path.home() / ".config"
    return root / "mac3-controller" / "settings.json"


@dataclass(frozen=True)
class Preferences:
    layout: str = "ES"
    mode: str = "system"

    @classmethod
    def load(cls):
        try:
            data = json.loads(config_path().read_text(encoding="utf-8"))
        except (OSError, ValueError, RecursionError):
            return cls()
        if (
            not isinstance(data, dict)
            or type(data.get("version")) is not int
            or data["version"] != 1
        ):
            return cls()
        layout, mode = data.get("layout"), data.get("mode")
        return cls(
            layout if isinstance(layout, str) and layout in LAYOUTS else "ES",
            mode if isinstance(mode, str) and mode in MODES else "system",
        )

    def save(self):
        path = config_path()
        path.parent.mkdir(parents=True, exist_ok=True)
        temp = None
        try:
            with NamedTemporaryFile(
                "w", encoding="utf-8", dir=path.parent, delete=False
            ) as out:
                temp = Path(out.name)
                json.dump({"version": 1, "layout": self.layout, "mode": self.mode}, out)
                out.flush()
                os.fsync(out.fileno())
            os.replace(temp, path)
        finally:
            if temp is not None:
                temp.unlink(missing_ok=True)
