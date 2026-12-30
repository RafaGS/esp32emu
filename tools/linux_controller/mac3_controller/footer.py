import tkinter as tk
import webbrowser
from tkinter import font, ttk

URL = "https://minibots.wordpress.com"


class Footer(ttk.Frame):
    def __init__(self, parent):
        super().__init__(parent, padding=(12, 3), style="Panel.TFrame")
        self.status = ttk.Label(self, style="Panel.TLabel")
        self.status.pack(side="left")
        families = set(font.families(parent))
        family = next(
            (
                f
                for f in ("Nunito", "Trebuchet MS", "Verdana", "DejaVu Sans")
                if f in families
            ),
            "sans-serif",
        )
        self.word = font.Font(root=parent, family=family, size=-22, weight="bold")
        self.small = font.Font(root=parent, family=family, size=-11)
        start = self.small.measure("by") + 8
        split = start + self.word.measure("mini") - 1
        self.logo = tk.Canvas(
            self,
            height=34,
            width=split + self.word.measure("bots") + 3,
            highlightthickness=0,
            cursor="hand2",
        )
        self.logo.pack(side="right")
        for text, face, x in (
            ("by", self.small, 0),
            ("mini", self.word, start),
            ("bots", self.word, split),
        ):
            self.logo.create_text(
                x,
                24 - face.metrics("ascent"),
                text=text,
                anchor="nw",
                font=face,
                tags=text,
            )
        self.logo.bind("<Button-1>", lambda e: webbrowser.open(URL))
        self.logo.bind(
            "<Enter>", lambda e: self.logo.itemconfigure("by", fill=self.palette.accent)
        )
        self.logo.bind(
            "<Leave>",
            lambda e: self.logo.itemconfigure("by", fill=self.palette.secondary),
        )

    def recolor(self, p):
        self.palette = p
        self.logo.configure(bg=p.panel)
        for tag, color in (("by", p.secondary), ("mini", p.text), ("bots", p.accent)):
            self.logo.itemconfigure(tag, fill=color)
