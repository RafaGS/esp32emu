from dataclasses import dataclass


@dataclass(frozen=True)
class Palette:
    background: str
    panel: str
    pad: str
    text: str
    secondary: str
    shadow: str
    accent: str = "#00BFA5"


PALETTES = {
    "light": Palette("#EDEDED", "#FFFFFF", "#D7DADD", "#222222", "#666666", "#A5ABB0"),
    "dark": Palette("#1A1A1A", "#2D2D2D", "#1E1E1E", "#FFFFFF", "#AAAAAA", "#101010"),
}


def apply_theme(app, theme):
    p = PALETTES[theme]
    app.palette = p
    style = app.style
    app.root.configure(bg=p.background)
    style.configure(
        ".",
        background=p.background,
        foreground=p.text,
        fieldbackground=p.panel,
        bordercolor=p.shadow,
        lightcolor=p.background,
        darkcolor=p.background,
        troughcolor=p.background,
        arrowcolor=p.text,
        focuscolor=p.accent,
        selectbackground=p.accent,
        selectforeground="#111111",
    )
    style.configure("Panel.TFrame", background=p.panel)
    style.configure("Panel.TLabel", background=p.panel, foreground=p.secondary)
    style.configure("TButton", background=p.panel, padding=(9, 5), width=0)
    style.configure("Toolbutton", background=p.panel, padding=(10, 5), relief="flat")
    for kind in ("TButton", "Toolbutton"):
        style.map(
            kind,
            background=[
                ("disabled", p.background),
                ("selected", p.accent),
                ("pressed", p.accent),
                ("active", p.pad),
            ],
            foreground=[
                ("disabled", p.secondary),
                ("selected", "#111111"),
                ("pressed", "#111111"),
                ("active", p.text),
            ],
            bordercolor=[("active", p.accent), ("selected", p.accent)],
        )
    style.configure("TCombobox", padding=5)
    style.map(
        "TCombobox",
        fieldbackground=[("disabled", p.background), ("readonly", p.panel)],
        background=[("active", p.pad), ("readonly", p.panel)],
        foreground=[("disabled", p.secondary), ("readonly", p.text)],
        selectbackground=[("readonly", p.panel)],
        selectforeground=[("disabled", p.secondary), ("readonly", p.text)],
        arrowcolor=[("disabled", p.secondary), ("!disabled", p.text)],
    )
    style.configure(
        "Vertical.TScrollbar", background=p.pad, arrowcolor=p.text, troughcolor=p.panel
    )
    style.map(
        "Vertical.TScrollbar", background=[("active", p.accent), ("pressed", p.accent)]
    )
    for opt, color in (
        ("background", p.panel),
        ("foreground", p.text),
        ("selectBackground", p.accent),
        ("selectForeground", "#111111"),
    ):
        app.root.option_add("*TCombobox*Listbox." + opt, color)
    for box in (app.port, app.profiles):
        # Actualizar también listas desplegables que Tk ya haya creado.
        popup = box.tk.call("ttk::combobox::PopdownWindow", box)
        path = f"{popup}.f.l"
        if box.tk.call("winfo", "exists", path):
            box.tk.call(
                path,
                "configure",
                "-background",
                p.panel,
                "-foreground",
                p.text,
                "-selectbackground",
                p.accent,
                "-selectforeground",
                "#111111",
            )
    for widget in (app.console, app.entry):
        widget.configure(
            bg=p.panel,
            fg=p.text,
            insertbackground=p.text,
            selectbackground=p.accent,
            selectforeground="#111111",
            highlightbackground=p.panel,
            highlightcolor=p.accent,
        )
    app.pad.configure(
        bg=p.pad,
        fg=p.text,
        highlightbackground=p.accent if app.pad.pointer else p.pad,
        highlightcolor=p.accent,
    )
    app.viewer.canvas.configure(bg=p.panel)
    app.keyboard.configure(bg=p.background)
    app.keyboard.palette = p
    app.keyboard.draw()
    app.footer.recolor(p)
