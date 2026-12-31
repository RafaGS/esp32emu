"""Leyendas de posición. Los identificadores son los de la distribución US."""

from dataclasses import dataclass

from .core.models import OperationState, TransportState

ARROWS = {"Left": "←", "Right": "→", "Up": "↑", "Down": "↓"}
PRINTABLE = (
    frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789`-=[]\\;',./")
    | {"ISO"}
    | {"KP" + k for k in "0123456789./*-+="}
)
KEY_COLORS = {
    "print": ("#E0E0E0", "#111111"),
    "arrow": ("#D4A373", "#111111"),
    "control": ("#6C7A89", "#FFFFFF"),
}
US_SHIFT = dict(zip("1234567890`-=[]\\;',./", '!@#$%^&*()~_+{}|:"<>?', strict=True))
ES_SYMBOLS = {
    "`": "ºª",
    "-": "'?",
    "=": "¡¿",
    "[": "`^",
    "]": "+*",
    ";": "Ñ",
    "'": "´¨",
    "\\": "Ç",
    "ISO": "<>",
    ",": ",;",
    ".": ".:",
    "/": "-_",
    **dict(
        zip(
            "1234567890",
            ("1!", '2"', "3·", "4$", "5%", "6&", "7/", "8(", "9)", "0="),
            strict=True,
        )
    ),
}
LABELS = {
    **ARROWS,
    "RShift": "Shift",
    "RControl": "Control",
    "ROption": "Option",
    "RCommand": "Command",
}


def category(key):
    if key in ARROWS:
        return "arrow"
    return "print" if key in PRINTABLE else "control"


@dataclass(frozen=True)
class Key:
    name: str
    label: str
    shift: str = ""


def legend(name, layout):
    if layout == "ES" and name in ES_SYMBOLS:
        symbols = ES_SYMBOLS[name]
        return Key(name, symbols[0], symbols[1:])
    return Key(name, LABELS.get(name, name.removeprefix("KP")), US_SHIFT.get(name, ""))


def rows(profile, layout):
    # Geometry is profile-owned; this layer only converts positions to legends.
    if layout not in profile.supported_keyboard_layouts:
        raise ValueError("Distribución de teclado no soportada")
    return tuple(tuple(legend(key, layout) for key in row)
                 for row in profile.keyboard_rows(layout))


def release_for_layout(engine):
    """El hilo de Tk conserva los tickets hasta resolver todas las liberaciones."""
    if not engine:
        return ()
    if getattr(engine, "ordered_keyboard", False) is True:
        raise ValueError("Cambio de distribución HID pendiente de barrera confirmada")
    if engine.client.closed.is_set():
        if engine.transmitted or engine.keyboard.leases:
            raise ValueError(
                "Estado remoto incierto. Revisa las teclas antes de reconectar."
            )
        return ()
    if (
        engine.client.state != TransportState.CONNECTED
        or engine.transaction
        or engine.mouse.pressed
    ):
        raise ValueError("Espera al final de la operación y suelta el botón del ratón.")
    engine.keyboard.release_all()
    return tuple(t for t, key, release in engine.pending if release and key != "Mouse")


def released(tickets):
    if not all(t.done.is_set() for t in tickets):
        return False
    for t in tickets:
        if t.result.state != OperationState.UNCONFIRMED and not (
            t.dependency and t.dependency.result.state == OperationState.REJECTED
        ):
            raise ValueError(
                "Liberación incierta. Se conserva la distribución anterior."
            )
    return True
