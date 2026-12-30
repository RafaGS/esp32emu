from dataclasses import replace
import shutil

import pytest

from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
)

from mac3_controller.transports.usb_discovery import (
    discover_usb,
)

from mac3_controller.transports.usb_revalidation import (
    USBDescriptorChanged,
    USBDriverState,
    USBDriverStateChanged,
    USBIdentityAmbiguous,
    USBInstanceChanged,
    USBInstanceMissing,
    USBRevalidationError,
    driver_signature,
    expected_drivers,
    revalidate_usb,
    validate_snapshot,
)

from test_usb_discovery import make_device


CONFIG = LibUSBConfig()


@pytest.fixture
def selected(tmp_path):
    path = make_device(tmp_path)

    original, = discover_usb(
        CONFIG,
        sysfs_root=tmp_path,
    )

    assert original.available

    return tmp_path, path, original


def check(selected, state):
    root, _, original = selected

    return revalidate_usb(
        original,
        CONFIG,
        state,
        sysfs_root=root,
    )


def set_driver(root, path, number, name):
    link = (
        path
        / f"{path.name}:1.{number}"
        / "driver"
    )

    if link.is_symlink():
        link.unlink()

    if name is not None:
        driver = root / "_drivers" / name
        driver.mkdir(parents=True, exist_ok=True)
        link.symlink_to(driver)


def detach(selected):
    root, path, _ = selected

    set_driver(root, path, 0, None)
    set_driver(root, path, 1, None)


def claim(selected):
    detach(selected)

    root, path, _ = selected

    set_driver(root, path, 1, "usbfs")


def restore(selected):
    root, path, _ = selected

    set_driver(root, path, 0, "cdc_acm")
    set_driver(root, path, 1, "cdc_acm")


def test_initial(selected):
    current = check(
        selected,
        USBDriverState.INITIAL,
    )

    assert current == selected[2]


def test_detached(selected):
    detach(selected)

    current = check(
        selected,
        USBDriverState.DETACHED,
    )

    assert not current.available

    assert driver_signature(current) == (
        (0, None),
        (1, None),
        (2, None),
    )


def test_claimed(selected):
    claim(selected)

    current = check(
        selected,
        USBDriverState.CLAIMED,
    )

    assert driver_signature(current) == (
        (0, None),
        (1, "usbfs"),
        (2, None),
    )


def test_restored(selected):
    claim(selected)
    detach(selected)
    restore(selected)

    current = check(
        selected,
        USBDriverState.RESTORED,
    )

    assert current == selected[2]


def test_complete_lifecycle(selected):
    check(selected, USBDriverState.INITIAL)

    detach(selected)
    check(selected, USBDriverState.DETACHED)

    claim(selected)
    check(selected, USBDriverState.CLAIMED)

    detach(selected)
    check(selected, USBDriverState.DETACHED)

    restore(selected)
    check(selected, USBDriverState.RESTORED)


@pytest.mark.parametrize(
    "state",
    [
        USBDriverState.DETACHED,
        USBDriverState.CLAIMED,
    ],
)
def test_initial_driver_mismatch(selected, state):
    with pytest.raises(USBDriverStateChanged):
        check(selected, state)


def test_claim_not_confirmed(selected):
    detach(selected)

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.CLAIMED)


def test_release_not_confirmed(selected):
    claim(selected)

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.DETACHED)


def test_restore_not_confirmed(selected):
    detach(selected)

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.RESTORED)


def test_partial_detach(selected):
    root, path, _ = selected

    set_driver(root, path, 0, None)

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.DETACHED)


def test_partial_restore(selected):
    detach(selected)

    root, path, _ = selected

    set_driver(root, path, 0, "cdc_acm")

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.RESTORED)


def test_jtag_driver_changed(selected):
    root, path, _ = selected

    set_driver(root, path, 2, "usbfs")

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.INITIAL)


def test_foreign_data_driver(selected):
    detach(selected)

    root, path, _ = selected

    set_driver(root, path, 1, "other")

    with pytest.raises(USBDriverStateChanged):
        check(selected, USBDriverState.CLAIMED)


@pytest.mark.parametrize(
    "attribute,value",
    [
        ("devnum", "31"),
        ("busnum", "2"),
        ("authorized", "0"),
        ("bConfigurationValue", "2"),
    ],
)
def test_instance_attribute_changed(
    selected,
    attribute,
    value,
):
    _, path, _ = selected

    (path / attribute).write_text(value + "\n")

    with pytest.raises(USBInstanceChanged):
        check(selected, USBDriverState.INITIAL)


def test_device_removed(selected):
    _, path, _ = selected

    shutil.rmtree(path)

    with pytest.raises(USBInstanceMissing):
        check(selected, USBDriverState.INITIAL)


def test_serial_changed(selected):
    _, path, _ = selected

    (path / "serial").write_text("OTHER\n")

    with pytest.raises(USBInstanceMissing):
        check(selected, USBDriverState.INITIAL)


def test_duplicate_identity(selected):
    root, _, _ = selected

    make_device(
        root,
        topology="1-2.4",
        address=31,
    )

    with pytest.raises(USBIdentityAmbiguous):
        check(selected, USBDriverState.INITIAL)


def test_replacement_at_same_topology(selected):
    root, path, _ = selected

    # Preserve the old directory so its inode cannot be
    # immediately reused by the simulated replacement.
    path.rename(root / "_removed_device")

    make_device(root)

    with pytest.raises(USBInstanceChanged):
        check(selected, USBDriverState.INITIAL)


def test_interface_descriptor_changed(selected):
    _, path, _ = selected

    attribute = (
        path
        / f"{path.name}:1.1"
        / "bInterfaceProtocol"
    )

    attribute.write_text("01\n")

    with pytest.raises(USBDescriptorChanged):
        check(selected, USBDriverState.INITIAL)


def test_endpoint_descriptor_changed(selected):
    _, path, _ = selected

    attribute = (
        path
        / f"{path.name}:1.1"
        / "ep_81"
        / "wMaxPacketSize"
    )

    attribute.write_text("0020\n")

    with pytest.raises(USBDescriptorChanged):
        check(selected, USBDriverState.INITIAL)


def test_missing_endpoint(selected):
    _, path, _ = selected

    shutil.rmtree(
        path
        / f"{path.name}:1.1"
        / "ep_81"
    )

    with pytest.raises(USBDescriptorChanged):
        check(selected, USBDriverState.INITIAL)


def test_malformed_snapshot(selected):
    _, path, _ = selected

    (path / "devnum").write_text("invalid\n")

    with pytest.raises(USBRevalidationError):
        check(selected, USBDriverState.INITIAL)


def test_unavailable_original(selected):
    original = replace(
        selected[2],
        available=False,
    )

    with pytest.raises(USBRevalidationError):
        validate_snapshot(
            original,
            selected[2],
            CONFIG,
            USBDriverState.INITIAL,
        )


def test_config_identity_mismatch(selected):
    original = selected[2]

    with pytest.raises(USBRevalidationError):
        validate_snapshot(
            original,
            original,
            replace(CONFIG, vid=0x1234),
            USBDriverState.INITIAL,
        )


def test_invalid_driver_state(selected):
    with pytest.raises(ValueError):
        expected_drivers(
            selected[2],
            CONFIG,
            "CLAIMED",
        )


def test_observation_does_not_prove_ownership(selected):
    claim(selected)

    current = check(
        selected,
        USBDriverState.CLAIMED,
    )

    # Revalidation reports a physical snapshot only.
    # No handle or ownership token is created.
    assert not hasattr(current, "handle")
    assert not hasattr(current, "owner")
    assert not hasattr(current, "data_claimed")
