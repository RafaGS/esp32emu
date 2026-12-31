import tkinter as tk
from queue import SimpleQueue
from time import monotonic
from tkinter import filedialog, ttk

from PIL import Image, ImageTk

from . import __version__
from .connection import ConnectionManager
from .controls import Options, preferred_port, select_device
from .core.models import TransportState as T
from .core.managed_console_receiver import CommonQuery
from .desktop import ThemeMonitor
from .footer import Footer
from .keyboard import KeyboardPanel
from .pointer import RelativePointer
from .preferences import Preferences
from .simulator import Mac3Simulator
from .styles import apply_theme
from .transports.configuration import (
    ConnectionProfile,
    ResolutionStatus,
)


NATIVE_USB = "USB nativo (libusb)"

CONNECTION_PROFILES = {
    "Waveshare UART": ConnectionProfile.WAVESHARE_UART,
    "USB Serial/JTAG": ConnectionProfile.USB_SERIAL_JTAG,
}


class ScreenViewer(ttk.Frame):
    def __init__(self, parent, app):
        super().__init__(parent)
        self.app = app
        self.image = self.zoom = None
        bar = ttk.Frame(self)
        bar.pack(fill="x")
        for label, func in (
            ("Ajustar", lambda: self.scale(None)),
            ("100%", lambda: self.scale(1)),
            ("−", lambda: self.step(0.8)),
            ("+", lambda: self.step(1.25)),
            ("Guardar PNG", self.save),
        ):
            ttk.Button(bar, text=label, command=func).pack(side="left")
        self.canvas = tk.Canvas(self, highlightthickness=0, height=220)
        self.canvas.pack(fill="both", expand=True)
        self.canvas.bind("<Configure>", self.draw)
        self.canvas.bind("<Button-1>", lambda e: self.canvas.scan_mark(e.x, e.y))
        self.canvas.bind(
            "<B1-Motion>", lambda e: self.canvas.scan_dragto(e.x, e.y, gain=1)
        )

    def show(self, frame):
        self.image = Image.frombytes("RGB", (frame.width, frame.height), frame.pixels)
        self.draw()

    def step(self, factor):
        if self.image:
            self.scale(max(0.1, min(4, self.factor * factor)))

    def scale(self, value):
        self.zoom = value
        self.draw()

    def draw(self, event=None):
        if not self.image:
            return
        c = self.canvas
        w, h = c.winfo_width(), c.winfo_height()
        self.factor = self.zoom or min(w / self.image.width, h / self.image.height)
        x, y = (max(1, int(v * self.factor)) for v in self.image.size)
        self.photo = ImageTk.PhotoImage(
            self.image.resize((x, y), Image.Resampling.NEAREST)
        )
        c.delete("all")
        c.create_image(max(w, x) // 2, max(h, y) // 2, image=self.photo)
        c.configure(scrollregion=(0, 0, max(w, x), max(h, y)))

    def save(self):
        if not self.image:
            return self.app.log("Todavía no hay captura")
        path = filedialog.asksaveasfilename(
            defaultextension=".png", filetypes=[("PNG", "*.png")]
        )
        if path:
            self.app.call(self.image.save, path, "PNG")


class MousePad(tk.Label):
    def __init__(self, parent, app):
        super().__init__(
            parent, width=29, highlightthickness=2, bd=0, font=("DejaVu Sans", -14)
        )
        self.app = app
        self.pointer = None
        self.bind("<ButtonRelease-1>", self.enter)
        self.leave()

    def enter(self, event):
        if self.app.legacy_controls_enabled and self.inside() and not self.pointer:
            self.focus_set()
            self.pointer = self.app.call(RelativePointer)
            if self.pointer:
                self.config(
                    text="Puntero capturado\nEsc para salir\nCtrl+Shift+S · Capturar",
                    highlightbackground=self.app.palette.accent,
                )

    def inside(self):
        x, y = self.winfo_pointerxy()
        return (
            0 <= x - self.winfo_rootx() < self.winfo_width()
            and 0 <= y - self.winfo_rooty() < self.winfo_height()
            and (self.pointer is not None or self.winfo_containing(x, y) == self)
        )

    def leave(self, event=None):
        if self.pointer:
            pointer, self.pointer = self.pointer, None
            self.app.call(pointer.close)
            mouse = self.app.manager.inputs.mouse
            self.app.manager.client.invalidate(motion_only=True)
            mouse.discard()
            self.app.call(mouse.button, False)
        self.config(
            text="MousePad\nClic para capturar\nEsc para salir",
            highlightbackground=self.app.palette.pad
            if self.app.palette
            else self.cget("bg"),
        )


class MainWindow:
    def __init__(self, root, demo=False, *, manager_factory=None, keyboard_factory=None, mousepad_factory=None, options_factory=None, viewer_factory=None):
        self.root = root
        self.demo = demo
        self.manager = (ConnectionManager if manager_factory is None else manager_factory)()
        self.port_options = {}
        self.selected_device = None
        self.selected_route = None
        self.selection_lost = False
        self.connection_resolution = None
        self.preferences = Preferences.load()
        self.switching = False
        self.palette = None
        self.style = ttk.Style(root)
        self.style.theme_use("clam")
        self.monitor = ThemeMonitor(root, lambda value: apply_theme(self, value))
        self.events = SimpleQueue()
        self.closing = self.ticket = None
        self._managed_capture_owner = None
        root.title(f"Mac3 Linux Controller {__version__}" + (" · DEMO" if demo else ""))
        width = min(1190, max(910, root.winfo_screenwidth() - 40))
        height = min(840, max(690, root.winfo_screenheight() - 90))
        root.geometry(f"{width}x{height}")
        root.minsize(910, 690)
        self.footer = Footer(root)
        self.footer.pack(side="bottom", fill="x")
        self.status = self.footer.status
        top = ttk.Frame(root, padding=6)
        top.pack(fill="x")
        ttk.Label(top, text="Dispositivo").pack(side="left", padx=(6, 8))
        self.port = ttk.Combobox(
            top, state="readonly", width=21 if demo else 45
        )
        self.port.pack(side="left")
        ttk.Button(
            top, text="Actualizar", command=self.refresh
        ).pack(side="left")

        ttk.Label(
            top,
            text="Perfil" if demo else "Transporte",
        ).pack(side="left", padx=(12, 8))

        self.profiles = ttk.Combobox(
            top,
            state="readonly",
            values=(
                [self.manager.profile.name]
                if demo else [NATIVE_USB, *CONNECTION_PROFILES]
            ),
        )
        self.profiles.current(0)
        self.profiles.pack(side="left")

        self.link = ttk.Button(
            top,
            command=lambda: self.call(self.connect),
            text="Conectar",
            state="normal" if demo else "disabled",
        )
        self.link.pack(side="left")

        if not demo:
            self.port.bind(
                "<<ComboboxSelected>>", self.port_changed
            )
            self.profiles.bind(
                "<<ComboboxSelected>>", self.profile_changed
            )
            self.config_status = ttk.Label(
                root, text="Selecciona un dispositivo"
            )
            self.config_status.pack(
                fill="x", padx=12, pady=(0, 4)
            )
        self.options = (Options if options_factory is None else options_factory)(root, self)
        self.options.pack(fill="x")
        log_panel = ttk.Frame(root, padding=(8, 4))
        log_panel.pack(side="bottom", fill="x")
        self.console = tk.Text(
            log_panel,
            height=4,
            state="disabled",
            bd=0,
            padx=8,
            pady=4,
            font=("DejaVu Sans Mono", -12),
        )
        scroll = ttk.Scrollbar(log_panel, command=self.console.yview)
        scroll.pack(side="right", fill="y")
        self.console.configure(yscrollcommand=scroll.set)
        self.console.pack(side="left", fill="x", expand=True)
        self.keyboard = (KeyboardPanel if keyboard_factory is None else keyboard_factory)(root, self)
        self.keyboard.pack(side="bottom", fill="x")
        row = ttk.Frame(root, padding=5)
        row.pack(side="bottom", fill="x")
        ttk.Label(row, text="Texto US").pack(side="left")
        self.entry = tk.Text(
            row, height=2, width=28, bd=0, padx=7, pady=3, highlightthickness=1
        )
        self.entry.pack(side="left", fill="x", expand=True)
        self.send = ttk.Button(
            row, text="Enviar", command=lambda: self.call(self.submit)
        )
        self.send.pack(side="left")
        self.snap = ttk.Button(row, text="Capturar", command=self.capture)
        self.snap.pack(side="left")
        self.lcd_snap = ttk.Button(row, text="Capturar LCD",
                                   command=lambda: self.capture(lcd=True))
        self.info_snap = ttk.Button(row, text="Información", command=self.request_info)
        center = ttk.Frame(root, padding=5)
        center.pack(fill="both", expand=True)
        self.pad = (MousePad if mousepad_factory is None else mousepad_factory)(center, self)
        self.pad.pack(side="left", fill="both", padx=5)
        self.viewer = (ScreenViewer if viewer_factory is None else viewer_factory)(center, self)
        self.viewer.pack(side="left", fill="both", expand=True)
        root.bind("<Escape>", self.pad.leave)
        root.bind("<Control-Shift-S>", self.shortcut)
        root.bind("<FocusOut>", lambda e: root.after_idle(self.focus))
        root.bind("<FocusIn>", lambda e: self.focus())
        root.protocol("WM_DELETE_WINDOW", self.close)
        self.monitor.select(self.preferences.mode)
        self.refresh()
        self.log(
            "Clic izquierdo · pulsar o fijar modificador / Caps   |   Derecho · mantener   |   Sin ACK de entrada"
        )
        if demo:
            self.connect()
        self.tick()

    @property
    def enabled(self):
        return bool(
            self.manager.inputs
            and self.manager.inputs.enabled
            and self.closing is None
            and not self.switching
        )

    @property
    def legacy_controls_enabled(self):
        return self.enabled and not getattr(self.manager.inputs, "ordered_keyboard", False)

    @property
    def managed_capture_mode(self):
        engine = self.manager.inputs
        return bool(engine and getattr(engine, "ordered_keyboard", False) is True
                    and getattr(engine, "managed_capture", False) is True)

    @property
    def capture_controls_enabled(self):
        if self.managed_capture_mode:
            return self.enabled and self.manager.inputs.capture_enabled is True
        return self.legacy_controls_enabled

    def log(self, line):
        self.console.configure(state="normal")
        self.console.insert("end", str(line) + "\n")
        if int(self.console.index("end").split(".")[0]) > 300:
            self.console.delete("1.0", "20.0")
        self.console.see("end")
        self.console.configure(state="disabled")

    def call(self, fn, *args):
        try:
            return fn(*args)
        except Exception as exc:  # noqa: BLE001 - boundary reports failures
            self.log(str(exc) or repr(exc))

    def native_usb_selected(self):
        return (
            not self.demo
            and self.profiles.get() == NATIVE_USB
        )

    def refresh_native_usb(self):
        previous = self.selected_device

        try:
            devices = tuple(
                self.manager.discover_usb_devices()
            )
        except Exception as exc:
            self.port_options = {}
            self.selected_device = None
            self.selected_route = None
            self.connection_resolution = None
            self.selection_lost = (
                self.selection_lost or previous is not None
            )
            self.port.configure(values=[])
            self.port.set("")
            self.config_status.config(
                text=f"Error de descubrimiento USB: {exc}"
            )
            return

        from collections import Counter

        identities = Counter(
            device.instance.identity
            for device in devices
        )

        self.port_options = {}
        selected = None
        selected_label = ""

        for device in devices:
            identity = device.instance.identity

            if (
                not device.compatible
                or not device.available
                or not identity.serial
                or identities[identity] != 1
            ):
                continue

            label = (
                f"{identity.vid:04x}:{identity.pid:04x}"
                f" · {identity.serial}"
                f" · {device.instance.topology}"
            )

            self.port_options[label] = (device, None)

            if (
                not self.selection_lost
                and previous == device
            ):
                selected = device
                selected_label = label

        if previous is not None and selected is None:
            self.selection_lost = True

        # No automatic replacement of a lost selection.
        # Auto-selection is allowed only on a fresh context.
        if (
            previous is None
            and not self.selection_lost
            and len(self.port_options) == 1
        ):
            selected_label, choice = next(
                iter(self.port_options.items())
            )
            selected = choice[0]

        self.selected_device = selected
        self.selected_route = None
        self.connection_resolution = None

        self.port.configure(
            values=list(self.port_options)
        )
        self.port.set(selected_label)
        self.update_connection_status()

    def refresh(self):
        if not self.manager.worker_finished:
            return

        if self.demo:
            ports = ["DEMO"]
            choice = preferred_port(ports, self.port.get())
            self.port.configure(values=ports)
            self.port.set(choice)
            return

        if self.native_usb_selected():
            self.refresh_native_usb()
            return

        profile = CONNECTION_PROFILES.get(self.profiles.get())
        previous = self.selected_device

        try:
            devices = tuple(self.manager.discover_devices())
        except Exception as exc:
            self.port_options = {}
            self.selected_device = None
            self.selected_route = None
            self.connection_resolution = None
            self.selection_lost = self.selection_lost or previous is not None
            self.port.configure(values=[])
            self.port.set("")
            self.config_status.config(
                text=f"Error de descubrimiento: {exc}"
            )
            return

        if self.selection_lost:
            selected, route = None, None
        else:
            selected, route = select_device(
                devices,
                profile,
                self.selected_device,
                self.selected_route,
            )

        if previous is not None and selected is None:
            self.selection_lost = True

        self.port_options = {}
        selected_label = ""

        for device in devices:
            if not device.routes:
                continue

            if device == selected and route in device.routes:
                device_route = route
            else:
                device_route = next(
                    (
                        item for item in device.routes
                        if item.startswith("/dev/serial/by-id/")
                    ),
                    device.routes[0],
                )

            metadata = device.metadata
            description = (
                (metadata.description or metadata.product)
                if metadata is not None else None
            ) or "Dispositivo serie"

            usb_id = ""
            if (
                metadata is not None
                and metadata.vid is not None
                and metadata.pid is not None
            ):
                usb_id = f" [{metadata.vid:04x}:{metadata.pid:04x}]"

            node = device.canonical_path or device_route
            base_label = f"{node} · {description}{usb_id}"

            if device.conflicts:
                base_label += " · CONFLICTO"

            label = base_label
            suffix = 2
            while label in self.port_options:
                label = f"{base_label} ({suffix})"
                suffix += 1

            self.port_options[label] = (device, device_route)

            if device == selected and device_route == route:
                selected_label = label

        self.selected_device = selected
        self.selected_route = route

        self.port.configure(values=list(self.port_options))
        self.port.set(selected_label)
        self.update_connection_status()

    def port_changed(self, event=None):
        if self.demo:
            return

        if not self.manager.worker_finished:
            return

        choice = self.port_options.get(self.port.get())

        if choice is None:
            self.selected_device = None
            self.selected_route = None
        else:
            self.selected_device, self.selected_route = choice
            self.selection_lost = False

        self.update_connection_status()

    def profile_changed(self, event=None):
        if self.demo:
            return

        if not self.manager.worker_finished:
            return

        # El cambio explícito de perfil crea otro contexto de selección.
        self.selected_device = None
        self.selected_route = None
        self.selection_lost = False
        self.refresh()

    def update_connection_status(self):
        if self.demo:
            return

        self.connection_resolution = None

        if self.selected_device is None:
            message = (
                "Selección invalidada · selecciona un dispositivo"
                if self.selection_lost
                else "Selecciona un dispositivo compatible"
            )
            self.config_status.config(text=message)
            return

        if self.native_usb_selected():
            device = self.selected_device
            identity = device.instance.identity

            self.config_status.config(
                text=(
                    "LibUSB Bulk IN/OUT"
                    f" · {identity.serial}"
                    " · Sin apertura TTY"
                )
            )
            return

        profile = CONNECTION_PROFILES.get(self.profiles.get())
        result = self.manager.resolve_device_config(
            self.selected_device, profile
        )
        self.connection_resolution = result

        if result.status is not ResolutionStatus.VALID:
            self.config_status.config(
                text=f"{result.status.name} · {result.reason}"
            )
            return

        cfg = result.config
        self.config_status.config(
            text=(
                f"{cfg.baudrate} baudios · "
                f"DTR={int(cfg.dtr)} · RTS={int(cfg.rts)}"
            )
        )

    def physical_connection_ready(self):
        if self.demo or self.selection_lost:
            return False

        device = self.selected_device
        route = self.selected_route

        if self.native_usb_selected():
            return bool(
                device is not None
                and device.compatible
                and device.available
                and route is None
                and self.port_options.get(
                    self.port.get()
                ) == (device, None)
            )

        profile = CONNECTION_PROFILES.get(self.profiles.get())
        result = self.connection_resolution

        return bool(
            device is not None
            and route
            and route in device.routes
            and not device.conflicts
            and profile is not None
            and self.port_options.get(self.port.get()) == (device, route)
            and result is not None
            and result.status is ResolutionStatus.VALID
            and result.profile is profile
            and result.config is not None
        )

    def connect(self):
        m = self.manager

        if self.closing is not None or m.state == T.DISCONNECTING or getattr(m, "ordered_closing", False) is True:
            return

        if m.client and not m.client.closed.is_set():
            if getattr(m.inputs, "ordered_keyboard", False) is True:
                self.keyboard.cancel_gestures()
            self.pad.leave()
            if getattr(self, "_managed_capture_owner", None) is not None and self.ticket:
                self.ticket.cancel()
            m.disconnect()
            return

        if m.connection_block_reason:
            self.log(m.connection_block_reason)
            return

        if self.demo:
            if self.port.get():
                self.keyboard.cancel_gestures()
                m.connect(
                    self.port.get(),
                    self.events.put,
                    Mac3Simulator(),
                )
            else:
                self.log("Selecciona un puerto")
            return

        if self.selected_device is None or self.selection_lost:
            self.log("Selecciona un dispositivo compatible")
            return

        # Recalcular la configuración en el momento de conectar.
        # El worker conserva su propia revalidación física.
        self.update_connection_status()

        if not self.physical_connection_ready():
            self.log("Selección o perfil de transporte no válido")
            return

        if self.native_usb_selected():
            self.keyboard.cancel_gestures()
            m.connect_usb_device(
                self.selected_device,
                self.events.put,
            )
            return

        device = self.selected_device
        route = self.selected_route
        profile = CONNECTION_PROFILES[self.profiles.get()]

        self.keyboard.cancel_gestures()
        m.connect_device(
            device,
            profile,
            self.events.put,
            selected_route=route,
        )

    def focus(self):
        m = self.manager
        if not m.inputs:
            return
        active = self.root.focus_displayof() is not None
        if not active:
            self.keyboard.cancel_gestures()
            self.pad.leave()
        if m.inputs.focused != active:
            m.inputs.focus(active)

    def submit(self):
        if self.legacy_controls_enabled:
            self.manager.inputs.keyboard.text(self.entry.get("1.0", "end-1c"))
            self.entry.delete("1.0", "end")
            self.log("Texto en cola · espera a que termine en el Mac")

    def shortcut(self, event):
        if self.root.focus_displayof() and (self.managed_capture_mode is True or self.pad.inside()):
            self.capture()

    def capture(self, *, lcd=False):
        if self.closing is not None:
            return
        if self.ticket:
            if not lcd:
                self.ticket.cancel()
                if (getattr(self, "_managed_capture_owner", None) is not None
                        and getattr(self.ticket, "query", None) is CommonQuery.INFO):
                    self.log("Vista cancelada · esperando al final de la consulta")
                else:
                    self.log("Vista cancelada · esperando al final del volcado")
            return
        if not self.capture_controls_enabled:
            return
        if self.managed_capture_mode:
            engine = self.manager.inputs
            # Retire GUI gestures before the engine revokes ownership.
            # A late button release must not target a replacement producer.
            self.keyboard.cancel_gestures()
            self.pad.leave()
            ticket = self.call(lambda: engine.capture(lcd=lcd))
            if ticket is not None:
                self.ticket = ticket
                self._managed_capture_owner = engine
                self.log("Captura HID · suspendiendo entradas")
        elif not lcd:
            self.ticket = self.call(self.manager.inputs.capture)

    def request_info(self):
        if (self.ticket or self.closing is not None or not self.managed_capture_mode
                or not self.enabled or self.manager.inputs.info_enabled is not True):
            return
        engine = self.manager.inputs
        self.keyboard.cancel_gestures()
        self.pad.leave()
        ticket = self.call(engine.request_info)
        if ticket is not None:
            self.ticket = ticket
            self._managed_capture_owner = engine
            self.log("Información HID · suspendiendo entradas")

    def poll_capture_view(self):
        ticket = self.ticket
        if ticket is None:
            return
        owner = getattr(self, "_managed_capture_owner", None)
        if owner is not None:
            if self.manager.inputs is not owner:
                # A retired session cannot publish into a new window session.
                ticket.cancel()
                self.ticket = self._managed_capture_owner = None
                return
            if (self.closing is not None or owner.stopped
                    or self.manager.state != T.CONNECTED
                    or self.manager.ordered_closing):
                ticket.cancel()
        if ticket.done.is_set():
            if owner is not None and getattr(ticket, "query", None) is CommonQuery.INFO:
                info = ticket.info
                if info is not None:
                    self.log(f"EMUINFO {info.machine} {info.state} · "
                             f"{info.width}×{info.height} @ {info.hz} Hz · "
                             f"firma {info.signature:08x} · {info.detail}")
            elif ticket.frame:
                self.call(self.viewer.show, ticket.frame)
            self.ticket = self._managed_capture_owner = None

    def update_capture_controls(self):
        owner = getattr(self, "_managed_capture_owner", None)
        cancelled = bool(self.ticket and owner is not None
                         and self.ticket.cancelled.is_set())
        info_pending = bool(self.ticket and owner is not None
                            and getattr(self.ticket, "query", None) is CommonQuery.INFO)
        self.snap.config(
            text=(("Esperando información…" if info_pending else "Esperando captura…") if cancelled
                  else "Cancelar vista" if self.ticket else "Capturar"),
            state="normal" if self.closing is None and not cancelled
            and (self.ticket or self.capture_controls_enabled) else "disabled",
        )
        lcd_button = getattr(self, "lcd_snap", None)
        if lcd_button is not None:
            if self.managed_capture_mode:
                if not lcd_button.winfo_manager():
                    lcd_button.pack(side="left")
                lcd_button.config(state="normal" if not self.ticket
                                  and self.capture_controls_enabled else "disabled")
            elif lcd_button.winfo_manager():
                lcd_button.pack_forget()
        info_button = getattr(self, "info_snap", None)
        if info_button is not None:
            if self.managed_capture_mode:
                if not info_button.winfo_manager():
                    info_button.pack(side="left")
                info_button.config(state="normal" if not self.ticket and self.enabled
                                   and self.manager.inputs.info_enabled is True else "disabled")
            elif info_button.winfo_manager():
                info_button.pack_forget()

    def tick(self):
        m = self.manager
        if self.pad.pointer:
            try:
                self.pad.pointer.drain(m.inputs)
            except Exception as exc:  # noqa: BLE001 - boundary reports failures
                self.log(exc)
                self.pad.leave()
        # Only close on a snapshot whose final release results we have polled.
        idle = m.worker_finished
        self.call(m.poll)
        self.poll_capture_view()
        while not self.events.empty():
            event = self.events.get()
            self.log(
                f"{event.event_type.name} {event.data['kind']} {event.data['detail']}"
            )
        while m.warnings:
            warning = m.warnings.pop(0)
            self.log(warning)
            if self.closing:
                import sys

                print(warning, file=sys.stderr)
        if idle:
            self.pad.leave()
        ordered_status = getattr(m, "ordered_close_status", None)
        ordered_status = ordered_status if isinstance(ordered_status, str) else None
        ordered_closing = getattr(m, "ordered_closing", False) is True
        local_incomplete = getattr(m, "ordered_local_close_incomplete", False) is True
        if self.closing is not None and m.usb_cleanup_pending:
            # Do not destroy the window while USB cleanup
            # is incomplete. Keep the error visible.
            if idle or monotonic() > self.closing:
                self.status.config(
                    text=(ordered_status + " · recuperación USB requerida"
                          if ordered_status else "Cierre USB incompleto · recuperación requerida")
                )
                if ordered_status:
                    self.link.config(state="disabled")
                self.root.after(100, self.tick)
                return

        if self.closing is not None and ordered_status and (
            local_incomplete or (idle and ordered_closing)
            or (not idle and monotonic() > self.closing)
        ):
            # A GUI timeout is not evidence that the I/O owner has exited.
            self.status.config(text=ordered_status + " · recuperación/espera requerida")
            self.link.config(state="disabled")
            self.root.after(100, self.tick)
            return
        if self.closing is not None and (idle or monotonic() > self.closing):
            if not idle:
                import sys

                print(
                    "Cierre incompleto · posibles entradas retenidas", file=sys.stderr
                )
            if ordered_status:
                self.log(ordered_status)
            self.root.destroy()
            return
        status_text = ordered_status or f"{m.state.name} · {m.device.name}"

        if idle and m.usb_cleanup_pending:
            status_text += " · Liberación USB incompleta"

        self.status.config(text=status_text)
        self.link.config(
            text="Cerrando HID…" if ordered_closing else ("Conectar" if idle else "Desconectar"),
            state="disabled"
            if (
                self.closing is not None
                or m.state == T.DISCONNECTING
                or ordered_closing
                or (idle and m.connection_block_reason)
                or (
                    idle
                    and not self.demo
                    and not self.physical_connection_ready()
                )
            )
            else "normal",
        )
        for box in (self.port, self.profiles):
            box.config(state="readonly" if idle else "disabled")
        self.update_capture_controls()
        self.send.config(state="normal" if self.legacy_controls_enabled else "disabled")
        self.keyboard.update_keys()
        self.root.after(20, self.tick)

    def close(self):
        if self.closing is None:
            self.monitor.stop()
            if getattr(self.manager.inputs, "ordered_keyboard", False) is True:
                self.keyboard.cancel_gestures()
            self.pad.leave()
            if getattr(self, "_managed_capture_owner", None) is not None and self.ticket:
                self.ticket.cancel()
            self.manager.disconnect(closing=True)
            self.closing = monotonic() + 15
            if self.ticket and not self.ticket.done.is_set():
                self.log("Cerrando · agotando el flujo antes de liberar entradas")
