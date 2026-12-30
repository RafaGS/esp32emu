"""Read-only Linux sysfs discovery for direct USB transports.

Discovery never opens USB handles or serial ports.
Observed availability is not an ownership guarantee.
"""

from dataclasses import dataclass
from pathlib import Path
import re

from .usb_configuration import LibUSBConfig


DEFAULT_SYSFS = Path("/sys/bus/usb/devices")

TOPOLOGY_RE = re.compile(
    r"[1-9][0-9]*-[1-9][0-9]*(?:\.[1-9][0-9]*)*"
)


class USBDiscoveryError(RuntimeError):
    """Discovery could not produce a reliable result."""


class USBSelectionError(USBDiscoveryError):
    """The requested persistent identity is not unique."""


@dataclass(frozen=True, slots=True)
class USBIdentity:
    vid: int
    pid: int
    serial: str


@dataclass(frozen=True, slots=True)
class USBInstance:
    identity: USBIdentity
    topology: str
    sysfs_path: Path
    bus: int
    address: int
    configuration: int
    authorized: bool
    sysfs_dev: int
    sysfs_inode: int


@dataclass(frozen=True, slots=True)
class USBInterface:
    number: int
    interface_class: int
    subclass: int
    protocol: int
    alternate_setting: int
    driver: str | None


@dataclass(frozen=True, slots=True)
class USBEndpoint:
    address: int
    attributes: int
    max_packet_size: int

    @property
    def is_bulk(self):
        return (self.attributes & 3) == 2


@dataclass(frozen=True, slots=True)
class USBDevice:
    instance: USBInstance
    interfaces: tuple[USBInterface, ...]
    endpoints: tuple[USBEndpoint, ...]
    compatible: bool
    available: bool
    reasons: tuple[str, ...]


def _read(path):
    return path.read_text(encoding="utf-8").strip()


def _hex(path):
    return int(_read(path), 16)


def _decimal(path):
    return int(_read(path), 10)


def _driver(path):
    link = path / "driver"

    if link.is_symlink():
        return link.resolve(strict=True).name

    if link.exists():
        raise USBDiscoveryError(
            f"Unexpected driver entry: {link}"
        )

    return None


def _instance(path):
    stat = path.stat()

    identity = USBIdentity(
        vid=_hex(path / "idVendor"),
        pid=_hex(path / "idProduct"),
        serial=_read(path / "serial"),
    )

    authorized = _decimal(path / "authorized")

    if authorized not in (0, 1):
        raise USBDiscoveryError(
            f"Invalid authorization state: {path}"
        )

    bus = _decimal(path / "busnum")
    address = _decimal(path / "devnum")

    if bus <= 0 or not 1 <= address <= 127:
        raise USBDiscoveryError(
            f"Invalid USB bus/address: {path}"
        )

    return USBInstance(
        identity=identity,
        topology=path.name,
        sysfs_path=path.resolve(strict=True),
        bus=bus,
        address=address,
        configuration=_decimal(
            path / "bConfigurationValue"
        ),
        authorized=bool(authorized),
        sysfs_dev=stat.st_dev,
        sysfs_inode=stat.st_ino,
    )


def _interfaces(path, configuration):
    result = []
    paths = {}

    pattern = f"{path.name}:{configuration}.*"

    for entry in sorted(path.glob(pattern)):
        interface = USBInterface(
            number=_hex(entry / "bInterfaceNumber"),
            interface_class=_hex(
                entry / "bInterfaceClass"
            ),
            subclass=_hex(entry / "bInterfaceSubClass"),
            protocol=_hex(entry / "bInterfaceProtocol"),
            alternate_setting=_decimal(
                entry / "bAlternateSetting"
            ),
            driver=_driver(entry),
        )

        if interface.number in paths:
            raise USBDiscoveryError(
                "Duplicate active USB interface"
            )

        paths[interface.number] = entry
        result.append(interface)

    return tuple(result), paths


def _endpoints(path):
    if path is None:
        return ()

    result = []
    addresses = set()

    for entry in sorted(path.glob("ep_*")):
        endpoint = USBEndpoint(
            address=_hex(entry / "bEndpointAddress"),
            attributes=_hex(entry / "bmAttributes"),
            max_packet_size=_hex(
                entry / "wMaxPacketSize"
            ),
        )

        if endpoint.address in addresses:
            raise USBDiscoveryError(
                "Duplicate USB endpoint"
            )

        addresses.add(endpoint.address)
        result.append(endpoint)

    return tuple(result)


def _inspect(path, config):
    before = _instance(path)

    interfaces, paths = _interfaces(
        path,
        before.configuration,
    )

    endpoints = _endpoints(
        paths.get(config.data_interface)
    )

    after = _instance(path)

    if before != after:
        raise USBDiscoveryError(
            f"USB instance changed during discovery: {path}"
        )

    by_number = {
        item.number: item
        for item in interfaces
    }

    control = by_number.get(config.control_interface)
    data = by_number.get(config.data_interface)

    reasons = []

    if not before.identity.serial:
        reasons.append("MISSING_SERIAL")

    if before.configuration != 1:
        reasons.append("UNSUPPORTED_CONFIGURATION")

    if (
        control is None
        or control.interface_class != 0x02
        or control.subclass != 0x02
        or control.alternate_setting != 0
    ):
        reasons.append("INVALID_CDC_CONTROL_INTERFACE")

    if (
        data is None
        or data.interface_class != 0x0A
        or data.alternate_setting != 0
    ):
        reasons.append("INVALID_CDC_DATA_INTERFACE")

    by_address = {
        item.address: item
        for item in endpoints
    }

    for address in (
        config.endpoint_out,
        config.endpoint_in,
    ):
        endpoint = by_address.get(address)

        if (
            endpoint is None
            or not endpoint.is_bulk
            or endpoint.max_packet_size != 64
        ):
            reasons.append(
                f"INVALID_BULK_ENDPOINT_{address:02X}"
            )

    compatible = not reasons

    if not before.authorized:
        reasons.append("DEVICE_NOT_AUTHORIZED")

    if control is not None and data is not None:
        if (
            control.driver != "cdc_acm"
            or data.driver != "cdc_acm"
        ):
            reasons.append(
                "CDC_DRIVER_STATE_NOT_SUPPORTED"
            )

    if any(
        item.driver is not None
        for item in interfaces
        if item.number not in (
            config.control_interface,
            config.data_interface,
        )
    ):
        reasons.append("OTHER_INTERFACE_BOUND")

    return USBDevice(
        instance=before,
        interfaces=interfaces,
        endpoints=endpoints,
        compatible=compatible,
        available=compatible and not reasons,
        reasons=tuple(reasons),
    )


def discover_usb(
    config=None,
    *,
    sysfs_root=DEFAULT_SYSFS,
):
    """Return matching devices without acquiring resources.

    A disappearing or malformed matching device aborts the
    snapshot instead of silently selecting another device.
    """

    config = config or LibUSBConfig()
    root = Path(sysfs_root)
    devices = []

    try:
        entries = sorted(root.iterdir())

        for path in entries:
            if not TOPOLOGY_RE.fullmatch(path.name):
                continue

            vid = _hex(path / "idVendor")
            pid = _hex(path / "idProduct")

            if (vid, pid) != (config.vid, config.pid):
                continue

            device = _inspect(path, config)

            identity = device.instance.identity

            if (identity.vid, identity.pid) != (vid, pid):
                raise USBDiscoveryError(
                    "USB identity changed during discovery"
                )

            devices.append(device)

    except (OSError, ValueError) as exc:
        raise USBDiscoveryError(
            f"Cannot complete USB discovery: {exc}"
        ) from exc

    return tuple(devices)


def select_usb(devices, identity):
    """Select one exact persistent identity.

    Ambiguity is rejected before considering availability.
    """

    if not identity.serial:
        raise USBSelectionError(
            "A nonempty USB serial is required"
        )

    matches = [
        item for item in devices
        if item.instance.identity == identity
    ]

    if len(matches) != 1:
        raise USBSelectionError(
            f"Expected one USB identity, found {len(matches)}"
        )

    device = matches[0]

    if not device.available:
        raise USBSelectionError(
            f"USB device unavailable: {device.reasons}"
        )

    return device
