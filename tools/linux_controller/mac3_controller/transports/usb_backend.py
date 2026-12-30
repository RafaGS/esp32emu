"""Low-level, single-use PyUSB session adapter.

No USB access occurs at module import time.

This adapter does not authorize interface ownership.
The transport lifecycle must perform external revalidation
and maintain its independent ownership ledger.
"""

from dataclasses import dataclass
from enum import Enum, auto
from threading import Lock

from .usb_configuration import LibUSBConfig
from .usb_discovery import USBInstance
from .usb_execution import USBExecutionGate


class USBBackendError(RuntimeError):
    """USB backend contract violation."""


class BackendState(Enum):
    NEW = auto()
    SELECTED = auto()
    OPEN = auto()
    VERIFIED = auto()
    CDC_DETACHED = auto()
    DATA_CLAIMED = auto()
    DATA_RELEASED = auto()
    CDC_RESTORED = auto()
    FAULTED = auto()
    DISPOSED = auto()
    DISPOSE_FAILED = auto()


@dataclass(frozen=True, slots=True, eq=False)
class _BackendReservation:
    """Irreversible backend reservation."""

    owner: object
    config: LibUSBConfig
    execution_gate: USBExecutionGate


class PyUSBBackend:
    """Single-use adapter for one selected USB instance.

    The transport worker must be the sole caller.

    Dependencies can be injected for hardware-free tests.
    """

    def __init__(
        self,
        config=None,
        *,
        core=None,
        util=None,
        libusb1=None,
    ):
        if config is None:
            config = LibUSBConfig()

        if type(config) is not LibUSBConfig:
            raise TypeError("Expected LibUSBConfig")

        self._config = config

        supplied = (
            core is not None,
            util is not None,
            libusb1 is not None,
        )

        if any(supplied) and not all(supplied):
            raise ValueError(
                "All backend dependencies must be supplied"
            )

        self._core = core
        self._util = util
        self._libusb1 = libusb1

        self._device = None
        self._instance = None
        self._state = BackendState.NEW
        self._dispose_attempted = False
        self._owner_lock = Lock()
        self._reservation = None

    @property
    def config(self) -> LibUSBConfig:
        """Effective immutable USB configuration."""
        return self._config

    @property
    def state(self):
        return self._state

    @property
    def instance(self):
        return self._instance

    @property
    def has_local_reference(self):
        return self._device is not None


    def reserve(
        self,
        owner,
        *,
        config: LibUSBConfig,
        execution_gate: USBExecutionGate,
    ):
        """Reserve this adapter for one owner, configuration and gate.

        Reservation is irreversible and performs no USB I/O.
        The lock protects reservation, not USB operations.
        """
        if owner is None:
            raise USBBackendError(
                "Owner token required"
            )

        if type(execution_gate) is not USBExecutionGate:
            raise TypeError("Expected USBExecutionGate")

        with self._owner_lock:
            if (
                self._reservation is not None
                or self._state is not BackendState.NEW
                or self._device is not None
                or self._instance is not None
                or self._dispose_attempted
            ):
                raise USBBackendError(
                    "Backend unavailable for reservation"
                )

            if config is not self._config:
                raise USBBackendError(
                    "Backend configuration identity mismatch"
                )

            reservation = _BackendReservation(
                owner=owner,
                config=config,
                execution_gate=execution_gate,
            )

            self._reservation = reservation

    def _require_owner(self, owner):
        """Reject unauthorized calls without state changes."""
        with self._owner_lock:
            reservation = self._reservation

            if (
                reservation is None
                or reservation.owner is not owner
            ):
                raise USBBackendError(
                    "Unauthorized backend owner"
                )

            return reservation

    def _require_state(self, *allowed):
        if self._state not in allowed:
            raise USBBackendError(
                f"Invalid backend state: {self._state.name}"
            )

    def _load_dependencies(self):
        if self._core is not None:
            return

        try:
            import usb.core
            import usb.util
            import usb.backend.libusb1
        except ImportError as exc:
            raise USBBackendError(
                "PyUSB is not installed"
            ) from exc

        self._core = usb.core
        self._util = usb.util
        self._libusb1 = usb.backend.libusb1

    @staticmethod
    def _expected_ports(instance):
        bus_text, ports_text = instance.topology.split("-", 1)

        if int(bus_text) != instance.bus:
            raise USBBackendError(
                "Inconsistent USB topology"
            )

        return tuple(
            int(part)
            for part in ports_text.split(".")
        )

    @classmethod
    def _matches(cls, device, instance):
        ports = device.port_numbers

        return (
            device.idVendor == instance.identity.vid
            and device.idProduct == instance.identity.pid
            and device.bus == instance.bus
            and device.address == instance.address
            and ports is not None
            and tuple(ports) == cls._expected_ports(instance)
        )

    def select(self, instance: USBInstance, *, owner, permit):
        """Select a Device object without intentional handle open."""

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "select",
        ):

            self._require_state(BackendState.NEW)

            try:
                if not isinstance(instance, USBInstance):
                    raise TypeError("USBInstance required")

                if not instance.authorized:
                    raise USBBackendError(
                        "USB device is not authorized"
                    )

                if instance.configuration != 1:
                    raise USBBackendError(
                        "Unsupported USB configuration"
                    )

                if not instance.identity.serial:
                    raise USBBackendError(
                        "Missing USB serial number"
                    )

                if (
                    instance.identity.vid,
                    instance.identity.pid,
                ) != (
                    self._config.vid,
                    self._config.pid,
                ):
                    raise USBBackendError(
                        "Unexpected VID/PID"
                    )

                self._expected_ports(instance)
                self._load_dependencies()

                backend = self._libusb1.get_backend()

                if backend is None:
                    raise USBBackendError(
                        "libusb1 backend unavailable"
                    )

                candidates = tuple(
                    self._core.find(
                        find_all=True,
                        backend=backend,
                        idVendor=instance.identity.vid,
                        idProduct=instance.identity.pid,
                        bus=instance.bus,
                        address=instance.address,
                    )
                )

                matches = [
                    device
                    for device in candidates
                    if self._matches(device, instance)
                ]

                if len(matches) != 1:
                    raise USBBackendError(
                        f"Expected one USB candidate; "
                        f"found {len(matches)}"
                    )

                self._device = matches[0]
                self._instance = instance
                self._state = BackendState.SELECTED

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def open_handle(self, *, owner, permit):
        """Force handle opening via a public read-only query.

        The caller must register HANDLE acquisition before
        calling this method.

        A raised exception does not prove that the handle
        was never opened.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "open_handle",
        ):

            self._require_state(BackendState.SELECTED)

            try:
                active = self._device.is_kernel_driver_active(
                    self._config.control_interface
                )

                self._state = BackendState.OPEN

                return bool(active)

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def verify_descriptors(self, *, owner, permit):
        """Verify identity and active USB descriptor layout.

        This does not replace external sysfs revalidation.
        No configuration changes are permitted.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "verify_descriptors",
        ):

            self._require_state(BackendState.OPEN)

            try:
                device = self._device
                config = self._config

                if not self._matches(device, self._instance):
                    raise USBBackendError(
                        "USB instance attributes changed"
                    )

                if device.serial_number != (
                    self._instance.identity.serial
                ):
                    raise USBBackendError(
                        "USB serial number mismatch"
                    )

                active = device.get_active_configuration()

                if active.bConfigurationValue != 1:
                    raise USBBackendError(
                        "Unexpected active configuration"
                    )

                interfaces = {}
                endpoint_owners = {}
                data_endpoints = {}

                for interface in active:
                    number = interface.bInterfaceNumber

                    if interface.bAlternateSetting != 0:
                        raise USBBackendError(
                            "Unsupported alternate setting"
                        )

                    if number in interfaces:
                        raise USBBackendError(
                            "Duplicate interface number"
                        )

                    interfaces[number] = interface

                    for endpoint in interface:
                        address = endpoint.bEndpointAddress

                        if address in endpoint_owners:
                            raise USBBackendError(
                                "Duplicate endpoint address"
                            )

                        endpoint_owners[address] = number

                        if number == config.data_interface:
                            data_endpoints[address] = endpoint

                if len(interfaces) != active.bNumInterfaces:
                    raise USBBackendError(
                        "Incomplete interface descriptor set"
                    )

                control = interfaces.get(
                    config.control_interface
                )

                data = interfaces.get(
                    config.data_interface
                )

                if (
                    control is None
                    or control.bInterfaceClass != 0x02
                    or control.bInterfaceSubClass != 0x02
                ):
                    raise USBBackendError(
                        "Invalid CDC control interface"
                    )

                if (
                    data is None
                    or data.bInterfaceClass != 0x0A
                ):
                    raise USBBackendError(
                        "Invalid CDC data interface"
                    )

                for address in (
                    config.endpoint_out,
                    config.endpoint_in,
                ):
                    endpoint = data_endpoints.get(address)

                    if (
                        endpoint is None
                        or endpoint.bmAttributes & 3 != 2
                        or endpoint.wMaxPacketSize != 64
                    ):
                        raise USBBackendError(
                            f"Invalid Bulk endpoint {address:#04x}"
                        )

                self._state = BackendState.VERIFIED

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def detach_cdc(self, *, owner, permit):
        """Detach the configured CDC control interface.

        Caller must authorize the operation through its
        ownership ledger and revalidate the USB instance.

        Successful return does not prove that both CDC
        interfaces are now unbound in sysfs.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "detach_cdc",
        ):

            self._require_state(BackendState.VERIFIED)

            try:
                self._device.detach_kernel_driver(
                    self._config.control_interface
                )

                self._state = BackendState.CDC_DETACHED

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def claim_data(self, *, owner, permit):
        """Claim the configured CDC data interface.

        Caller must confirm the preceding detach and
        revalidate the instance and driver state.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "claim_data",
        ):

            self._require_state(
                BackendState.CDC_DETACHED
            )

            try:
                self._util.claim_interface(
                    self._device,
                    self._config.data_interface,
                )

                self._state = BackendState.DATA_CLAIMED

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def release_data(self, *, owner, permit):
        """Explicitly release a confirmed data claim.

        Caller must authorize release through the
        ownership ledger and revalidate the instance.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "release_data",
        ):

            self._require_state(
                BackendState.DATA_CLAIMED
            )

            try:
                self._util.release_interface(
                    self._device,
                    self._config.data_interface,
                )

                self._state = BackendState.DATA_RELEASED

            except BaseException:
                self._state = BackendState.FAULTED
                raise

    def restore_cdc(self, *, owner, permit):
        """Attempt to restore the CDC control driver.

        Caller must confirm ownership of the detach,
        identity continuity and that interfaces are free.

        Successful return is not external verification
        of driver restoration.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "restore_cdc",
        ):

            self._require_state(
                BackendState.CDC_DETACHED,
                BackendState.DATA_RELEASED,
            )

            try:
                self._device.attach_kernel_driver(
                    self._config.control_interface
                )

                self._state = BackendState.CDC_RESTORED

            except BaseException:
                self._state = BackendState.FAULTED
                raise


    def bulk_read(self, size, *, owner, permit):
        """Read confirmed bytes from the claimed CDC data interface."""

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit, "bulk_read"
        ):
            if self._state is not BackendState.DATA_CLAIMED:
                raise USBBackendError(
                    "Bulk read requires claimed data interface"
                )

            if (
                type(size) is not int
                or not 1 <= size <= self._config.read_chunk_size
            ):
                raise ValueError("Invalid Bulk read size")

            from .usb_configuration import timeout_ms

            try:
                received = self._device.read(
                    self._config.endpoint_in,
                    size,
                    timeout=timeout_ms(
                        self._config.read_timeout_s
                    ),
                )
            except self._core.USBTimeoutError:
                return b""

            result = bytes(received)

            if len(result) > size:
                raise USBBackendError(
                    "Invalid Bulk read result length"
                )

            return result

    def bulk_write(self, data, *, owner, permit):
        """Write once and return only the confirmed byte count."""

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit, "bulk_write"
        ):
            if self._state is not BackendState.DATA_CLAIMED:
                raise USBBackendError(
                    "Bulk write requires claimed data interface"
                )

            if type(data) is not bytes:
                raise TypeError("Bulk write requires bytes")

            if not data:
                raise ValueError("Empty Bulk write")

            from .usb_configuration import timeout_ms

            # No automatic retry: an exception may leave the
            # externally observed write outcome uncertain.
            written = self._device.write(
                self._config.endpoint_out,
                data,
                timeout=timeout_ms(
                    self._config.write_timeout_s
                ),
            )

            if (
                type(written) is not int
                or not 1 <= written <= len(data)
            ):
                raise USBBackendError(
                    "Invalid or zero-progress Bulk write result"
                )

            return written

    def dispose(self, *, owner, permit):
        """Attempt local cleanup once.

        A successful return is not proof of external
        interface release or driver restoration.

        No operation may reopen this adapter afterward.
        """

        reservation = self._require_owner(owner)

        with reservation.execution_gate.backend_operation(
            permit,
            "dispose",
        ):

            if self._state is BackendState.DISPOSED:
                return

            if self._dispose_attempted:
                raise USBBackendError(
                    "Previous disposal attempt failed"
                )

            self._dispose_attempted = True

            try:
                if self._device is not None:
                    self._util.dispose_resources(
                        self._device
                    )

            except BaseException:
                self._state = BackendState.DISPOSE_FAILED

                # Preserve the local reference for diagnostics.
                raise

            self._device = None
            self._state = BackendState.DISPOSED
