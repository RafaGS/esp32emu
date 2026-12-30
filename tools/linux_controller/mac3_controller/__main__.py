import argparse
import tkinter as tk

from . import __version__
from .ui import MainWindow


def main():
    parser = argparse.ArgumentParser(description=f"Mac3 Linux Controller {__version__}")
    parser.add_argument("--demo", action="store_true", help="Simulador sin hardware")
    args = parser.parse_args()
    try:
        root = tk.Tk()
    except tk.TclError as exc:
        parser.error(str(exc))
    MainWindow(root, args.demo)
    root.mainloop()


if __name__ == "__main__":
    main()
