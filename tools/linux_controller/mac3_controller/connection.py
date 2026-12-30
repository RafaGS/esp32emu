from serial.tools import list_ports

from .core.client import SerialClient
from .core.models import DeviceState as D
from .core.models import TransportState as T
from .profile_registry import DEFAULT_REGISTRY
from .inputs import OrderedCloseState
from .transports.serial import PySerialTransport
from .transports.discovery import discover_serial_devices
from .transports.configuration import resolve_transport_configuration, ResolutionStatus
from .transports.revalidation import revalidate_device, RevalidationStatus


class ConnectionManager:
    def __init__(self):
        self._profile = DEFAULT_REGISTRY.create("mac3")
        self.generation = 0
        self.client = self.inputs = None
        self.device = D.UNKNOWN
        self.warnings = []
        self._native_usb_session = None

    @staticmethod
    def ports():
        return sorted(p.device for p in list_ports.comports())

    def discover_devices(self):
        """Return the complete, read-only serial discovery snapshot."""
        return discover_serial_devices()

    def resolve_device_config(self, device, connection_profile=None, *, manual_config=None):
        """Resolve selected hardware and profile without opening a transport."""
        return resolve_transport_configuration(
            device, connection_profile, manual_config=manual_config
        )

    @property
    def profile(self):
        return self._profile

    @property
    def state(self):
        return self.client.state if self.client else T.DISCONNECTED

    @property
    def worker_finished(self):
        return (
            self.client is None
            or (
                self.client.closed.is_set()
                and not self.client.thread.is_alive()
            )
        )

    @property
    def usb_cleanup_pending(self):
        session = self._native_usb_session
        return (
            session is not None
            and not session.cleanup_complete
        )

    @property
    def ordered_close_state(self):
        if self.inputs and getattr(self.inputs, "ordered_keyboard", False) is True:
            state = self.inputs.ordered_close_state
            # A spontaneous terminal failure or forced abort did not prove END.
            if state is OrderedCloseState.IDLE and (
                self.inputs.stopped or self.client.closed.is_set()
            ):
                return OrderedCloseState.FAILED
            return state
        return OrderedCloseState.IDLE

    @property
    def ordered_closing(self):
        state = self.ordered_close_state
        return (state in (OrderedCloseState.DRAINING, OrderedCloseState.END_PENDING)
                or (state is not OrderedCloseState.IDLE and not self.worker_finished))

    @property
    def ordered_local_close_incomplete(self):
        return (self.ordered_close_state is not OrderedCloseState.IDLE
                and self.worker_finished
                and self.client.transport_close_succeeded is not True)

    @property
    def ordered_close_status(self):
        state = self.ordered_close_state
        if state is OrderedCloseState.IDLE:
            return None
        if state is OrderedCloseState.DRAINING:
            return "HID · liberando teclas"
        if state is OrderedCloseState.END_PENDING:
            return "HID · esperando END"
        remote = ("HID · END confirmado" if state is OrderedCloseState.END_ACKNOWLEDGED
                  else "HID · END no confirmado")
        if not self.worker_finished:
            return remote + " · cierre local pendiente"
        if self.ordered_local_close_incomplete or self.usb_cleanup_pending:
            return remote + " · cierre local incompleto"
        return remote + " · transporte cerrado"

    @property
    def connection_block_reason(self):
        if not self.worker_finished:
            return "Worker anterior todavía activo"

        if self.usb_cleanup_pending:
            return "Liberación USB anterior incompleta"

        if self.ordered_closing:
            return "Resultado de cierre HID pendiente"
        if self.ordered_local_close_incomplete:
            return "Cierre local HID incompleto · recuperación requerida"
        if self.ordered_close_state is OrderedCloseState.FAILED:
            return "END HID no confirmado · recuperación requerida"

        return None

    def _require_connection_slot(self):
        reason = self.connection_block_reason
        if reason:
            raise ValueError(reason)

    def select(self, profile):
        if self.client and not self.client.closed.is_set():
            raise ValueError("Sesión activa")
        self._profile = profile

    def connect_device(
        self, device, connection_profile, observer, *, selected_route=None, manual_config=None
    ):
        """Start a session for an explicitly selected discovery snapshot.

        The worker-owned PySerialTransport preflight takes a fresh snapshot and
        verifies identity and resolved parameters immediately before open().
        """
        self._require_connection_slot()

        from .inputs import InputEngine

        route = selected_route
        if route is None:
            if len(device.routes) != 1:
                raise ValueError("Debe seleccionar una ruta del dispositivo")
            route = device.routes[0]
        if route not in device.routes:
            raise ValueError("La ruta no pertenece al dispositivo seleccionado")
        if self.client and not self.client.closed.is_set():
            raise ValueError("Sesión activa")
        resolution = self.resolve_device_config(
            device, connection_profile, manual_config=manual_config
        )
        if resolution.status is not ResolutionStatus.VALID or resolution.config is None:
            raise ValueError(resolution.reason or resolution.status.value)
        config = resolution.config
        profile = resolution.profile

        def preflight():
            current = self.discover_devices()
            checked = revalidate_device(device, route, current)
            if checked.status is not RevalidationStatus.COHERENT or checked.current_device is None:
                raise OSError(checked.reason or "La identidad del dispositivo cambió")
            again = self.resolve_device_config(
                checked.current_device, profile, manual_config=manual_config
            )
            if again.status is not ResolutionStatus.VALID or again.config != config:
                raise OSError(again.reason or "La configuración del transporte cambió")

        self.poll()
        self.generation += 1
        transport = PySerialTransport(route, config, preflight=preflight)
        self.client = SerialClient(transport, config, self.generation)
        self.client.bus.subscribe(observer)
        self.inputs = InputEngine(self.client, self.profile, self.warnings)
        self.device = D.UNKNOWN
        self.client.start()

    def discover_usb_devices(self, config=None):
        """Read-only discovery; never open a USB handle."""
        from .transports.usb_configuration import LibUSBConfig
        from .transports.usb_discovery import discover_usb

        config = LibUSBConfig() if config is None else config
        return discover_usb(config)

    def connect_usb_device(
        self, device, observer, *, usb_config=None
    ):
        """Start an explicitly selected native USB session.

        USBSession owns acquisition and revalidation.
        SerialClient remains the only I/O worker.
        No fallback to a serial TTY is permitted.
        """
        from .core.models import TransportConfig
        from .inputs import InputEngine
        from .transports.usb_configuration import LibUSBConfig
        from .transports.usb_discovery import select_usb
        from .transports.usb_session import USBSession
        from .transports.usb_transport import LibUSBTransport

        if self.client:
            if not self.client.closed.is_set():
                raise ValueError("Sesión activa")

            if self.client.thread.is_alive():
                raise ValueError("Worker anterior todavía activo")

        self._require_connection_slot()

        usb_config = (
            LibUSBConfig()
            if usb_config is None
            else usb_config
        )

        if type(usb_config) is not LibUSBConfig:
            raise TypeError("Configuración USB no válida")

        if not device.compatible or not device.available:
            raise ValueError("Dispositivo USB no disponible")

        identity = device.instance.identity

        current = select_usb(
            self.discover_usb_devices(usb_config),
            identity,
        )

        if current != device:
            raise ValueError(
                "El dispositivo USB cambió; "
                "actualice el selector"
            )

        # Recheck the selected instance inside the worker.
        # A matching serial alone must not silently authorize
        # a replacement between GUI selection and acquisition.
        def discover_selected(config, **kwargs):
            from .transports.usb_discovery import discover_usb

            devices = discover_usb(config, **kwargs)
            selected = select_usb(devices, identity)

            if selected != device:
                raise ValueError(
                    "La instancia USB seleccionada cambió"
                )

            return devices

        config = TransportConfig(
            baudrate=921600,
            dtr=False,
            rts=False,
            inter_command_delay_s=0.1,
        )

        session = USBSession(
            identity,
            usb_config,
            discover=discover_selected,
        )

        transport = LibUSBTransport(session)

        self.poll()

        generation = self.generation + 1

        client = SerialClient(
            transport, config, generation
        )

        client.bus.subscribe(observer)

        inputs = InputEngine(
            client, self.profile, self.warnings
        )

        self.generation = generation
        self.client = client
        self.inputs = inputs
        self.device = D.UNKNOWN
        self._native_usb_session = session

        client.start()

    def connect(self, path, observer, transport=None):
        self._require_connection_slot()

        from .inputs import InputEngine

        self.select(self.profile)
        self.poll()
        self.generation += 1
        config = self.profile.config(path)
        self.client = SerialClient(
            transport or PySerialTransport(path, config), config, self.generation
        )
        self.client.bus.subscribe(observer)
        self.inputs = InputEngine(self.client, self.profile, self.warnings)
        self.device = D.UNKNOWN
        self.client.start()

    def disconnect(self, closing=False):
        if self.inputs:
            if getattr(self.inputs, "ordered_keyboard", False) is True:
                self.inputs.begin_ordered_close()
                return
            t = self.inputs.transaction
            if closing and t and hasattr(t.receiver, "closing"):
                t.receiver.closing.set()
            self.inputs.shutdown()
            self.client.stop()

    def poll(self):
        if not self.inputs:
            return
        self.inputs.poll()
        if self.state == T.ERROR:
            self.device = D.UNAVAILABLE
        elif self.state == T.DISCONNECTED:
            self.device = D.UNKNOWN
        elif self.state == T.CONNECTED:
            self.device = D.AVAILABLE if self.inputs.valid_capture else D.UNCONFIRMED
