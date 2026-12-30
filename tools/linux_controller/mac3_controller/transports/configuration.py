"""Pure resolution of an explicit connection profile for discovered hardware."""
from dataclasses import dataclass
from enum import Enum
from .discovery import HardwareClass, PhysicalSerialDevice, RouteState
from ..core.models import TransportConfig, DEFAULT_MAC3_USB_NATIVE, DEFAULT_MAC3_USB_UART


class ConnectionProfile(Enum):
    WAVESHARE_UART = "waveshare-uart"
    USB_SERIAL_JTAG = "usb-serial-jtag"


class ResolutionStatus(Enum):
    VALID = "valid"
    INCOMPATIBLE = "incompatible"
    MANUAL_REQUIRED = "manual-required"
    UNUSABLE = "unusable"


@dataclass(frozen=True, slots=True)
class ConfigurationResolution:
    status: ResolutionStatus
    profile: ConnectionProfile | None = None
    config: TransportConfig | None = None
    reason: str = ""


def resolve_transport_configuration(
    device: PhysicalSerialDevice,
    profile: ConnectionProfile | None = None,
    *,
    manual_config: TransportConfig | None = None,
) -> ConfigurationResolution:
    """Resolve parameters without probing or opening the selected route."""
    if device.route_state is not RouteState.RESOLVED or not device.canonical_path:
        return ConfigurationResolution(ResolutionStatus.UNUSABLE, reason="route is not resolved")
    if device.hardware is HardwareClass.CONFLICT or device.conflicts:
        return ConfigurationResolution(ResolutionStatus.UNUSABLE, reason="hardware identity is contradictory")
    known = {
        ConnectionProfile.WAVESHARE_UART: (HardwareClass.QINHENG_USB_UART, DEFAULT_MAC3_USB_UART),
        ConnectionProfile.USB_SERIAL_JTAG: (HardwareClass.ESPRESSIF_USB_SERIAL_JTAG, DEFAULT_MAC3_USB_NATIVE),
    }
    if device.hardware in (HardwareClass.UNKNOWN, HardwareClass.UNAVAILABLE):
        if manual_config is None:
            return ConfigurationResolution(ResolutionStatus.MANUAL_REQUIRED, profile, reason="unknown hardware requires explicit configuration")
        return ConfigurationResolution(ResolutionStatus.VALID, profile, manual_config, "manual configuration")
    if profile is None:
        return ConfigurationResolution(ResolutionStatus.MANUAL_REQUIRED, reason="known hardware requires an explicit connection profile")
    if profile not in known:
        return ConfigurationResolution(ResolutionStatus.INCOMPATIBLE, profile, reason="profile is incompatible with hardware")
    hw, config = known[profile]
    if hw is not device.hardware:
        return ConfigurationResolution(ResolutionStatus.INCOMPATIBLE, profile, reason="profile is incompatible with hardware")
    return ConfigurationResolution(ResolutionStatus.VALID, profile, config)
