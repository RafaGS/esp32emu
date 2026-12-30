"""Read-only revalidation of a selected USB instance.

Observed driver state does not establish session ownership.
This module never acquires, releases or opens USB resources.
"""

from enum import Enum, auto

from .usb_configuration import LibUSBConfig

from .usb_discovery import (
    DEFAULT_SYSFS,
    USBDevice,
    USBDiscoveryError,
    discover_usb,
)


class USBRevalidationError(RuntimeError):
    """The selected USB instance cannot be safely revalidated."""


class USBInstanceMissing(USBRevalidationError):
    """The selected persistent identity is not present."""


class USBIdentityAmbiguous(USBRevalidationError):
    """More than one device has the selected persistent identity."""


class USBInstanceChanged(USBRevalidationError):
    """The persistent identity now refers to a different instance."""


class USBDescriptorChanged(USBRevalidationError):
    """USB interface or endpoint descriptors changed."""


class USBDriverStateChanged(USBRevalidationError):
    """Observed driver state differs from the expected state."""


class USBDriverState(Enum):
    INITIAL = auto()
    DETACHED = auto()
    CLAIMED = auto()
    RESTORED = auto()


def interface_signature(device: USBDevice):
    """Return interface descriptors without driver ownership."""

    return tuple(
        sorted(
            (
                item.number,
                item.interface_class,
                item.subclass,
                item.protocol,
                item.alternate_setting,
            )
            for item in device.interfaces
        )
    )


def endpoint_signature(device: USBDevice):
    """Return the selected data interface endpoint descriptors."""

    return tuple(
        sorted(
            (
                item.address,
                item.attributes,
                item.max_packet_size,
            )
            for item in device.endpoints
        )
    )


def driver_signature(device: USBDevice):
    """Return observed drivers, not ownership."""

    return tuple(
        sorted(
            (item.number, item.driver)
            for item in device.interfaces
        )
    )


def expected_drivers(
    original: USBDevice,
    config: LibUSBConfig,
    state: USBDriverState,
):
    """Derive the expected driver map for a lifecycle stage."""

    if not isinstance(state, USBDriverState):
        raise ValueError(f"Invalid USB driver state: {state!r}")

    result = dict(driver_signature(original))

    control = config.control_interface
    data = config.data_interface

    if control not in result or data not in result:
        raise USBDescriptorChanged(
            "Required CDC interfaces are missing"
        )

    if (
        result[control] != "cdc_acm"
        or result[data] != "cdc_acm"
    ):
        raise USBDriverStateChanged(
            "Original CDC driver state is unsupported"
        )

    if any(
        driver is not None
        for number, driver in result.items()
        if number not in (control, data)
    ):
        raise USBDriverStateChanged(
            "Unexpected original non-CDC driver"
        )

    if state is USBDriverState.DETACHED:
        result[control] = None
        result[data] = None

    elif state is USBDriverState.CLAIMED:
        result[control] = None
        result[data] = "usbfs"

    return tuple(sorted(result.items()))


def validate_snapshot(
    original: USBDevice,
    current: USBDevice,
    config: LibUSBConfig,
    state: USBDriverState,
):
    """Validate a snapshot without acquiring any resource."""

    if not original.compatible or not original.available:
        raise USBRevalidationError(
            "Original snapshot was not available"
        )

    if (
        original.instance.identity.vid,
        original.instance.identity.pid,
    ) != (config.vid, config.pid):
        raise USBRevalidationError(
            "Configuration does not match original identity"
        )

    if original.instance != current.instance:
        raise USBInstanceChanged(
            "USB instance differs from original snapshot"
        )

    if not current.instance.authorized:
        raise USBInstanceChanged(
            "USB instance is not authorized"
        )

    if not current.compatible:
        raise USBDescriptorChanged(
            f"Incompatible USB descriptors: {current.reasons}"
        )

    if (
        interface_signature(original)
        != interface_signature(current)
    ):
        raise USBDescriptorChanged(
            "USB interface descriptors changed"
        )

    if (
        endpoint_signature(original)
        != endpoint_signature(current)
    ):
        raise USBDescriptorChanged(
            "USB endpoint descriptors changed"
        )

    expected = expected_drivers(
        original,
        config,
        state,
    )

    actual = driver_signature(current)

    if actual != expected:
        raise USBDriverStateChanged(
            f"Expected drivers {expected!r}; "
            f"observed {actual!r}"
        )

    return current


def revalidate_usb(
    original: USBDevice,
    config: LibUSBConfig,
    state: USBDriverState,
    *,
    sysfs_root=DEFAULT_SYSFS,
):
    """Rediscover and validate exactly the original USB instance.

    A successful result is only an observational snapshot.
    It does not guarantee atomicity or exclusive ownership.
    """

    try:
        devices = discover_usb(
            config,
            sysfs_root=sysfs_root,
        )
    except USBDiscoveryError as exc:
        raise USBRevalidationError(
            f"USB rediscovery failed: {exc}"
        ) from exc

    matches = [
        item for item in devices
        if (
            item.instance.identity
            == original.instance.identity
        )
    ]

    if not matches:
        raise USBInstanceMissing(
            "Selected USB identity is no longer present"
        )

    if len(matches) != 1:
        raise USBIdentityAmbiguous(
            f"Found {len(matches)} matching USB identities"
        )

    return validate_snapshot(
        original,
        matches[0],
        config,
        state,
    )
