import pytest

from mac3_controller.transports.usb_discovery import (
    USBDiscoveryError,
    USBIdentity,
    USBSelectionError,
    discover_usb,
    select_usb,
)


SERIAL = "TEST-DEVICE-001"

IDENTITY = USBIdentity(
    0x303A,
    0x1001,
    SERIAL,
)


def put(path, **values):
    path.mkdir(parents=True, exist_ok=True)

    for name, value in values.items():
        (path / name).write_text(
            str(value) + "\n",
            encoding="utf-8",
        )


def make_device(
    root,
    topology="1-2.3",
    serial=SERIAL,
    address=30,
    vid="303a",
    pid="1001",
):
    path = root / topology

    put(
        path,
        idVendor=vid,
        idProduct=pid,
        serial=serial,
        busnum=1,
        devnum=address,
        bConfigurationValue=1,
        authorized=1,
    )

    driver = root / "_drivers" / "cdc_acm"
    driver.mkdir(parents=True, exist_ok=True)

    for number, cls, subclass in (
        (0, "02", "02"),
        (1, "0a", "02"),
        (2, "ff", "ff"),
    ):
        interface = path / f"{topology}:1.{number}"

        put(
            interface,
            bInterfaceNumber=f"{number:02x}",
            bInterfaceClass=cls,
            bInterfaceSubClass=subclass,
            bInterfaceProtocol="00",
            bAlternateSetting=0,
        )

        if number in (0, 1):
            (interface / "driver").symlink_to(driver)

    data = path / f"{topology}:1.1"

    for endpoint in ("01", "81"):
        put(
            data / f"ep_{endpoint}",
            bEndpointAddress=endpoint,
            bmAttributes="02",
            wMaxPacketSize="0040",
        )

    return path


def test_discovery_without_tty(tmp_path):
    make_device(tmp_path)

    devices = discover_usb(sysfs_root=tmp_path)

    assert len(devices) == 1

    device = devices[0]

    assert device.compatible
    assert device.available
    assert device.instance.identity == IDENTITY
    assert device.instance.address == 30
    assert device.instance.topology == "1-2.3"
    assert device.reasons == ()

    assert select_usb(devices, IDENTITY) == device


def test_empty_root(tmp_path):
    assert discover_usb(sysfs_root=tmp_path) == ()


def test_unrelated_device(tmp_path):
    make_device(
        tmp_path,
        vid="1234",
        pid="5678",
    )

    assert discover_usb(sysfs_root=tmp_path) == ()


def test_duplicate_identity_rejected(tmp_path):
    make_device(tmp_path)

    make_device(
        tmp_path,
        topology="1-2.4",
        address=31,
    )

    devices = discover_usb(sysfs_root=tmp_path)

    assert len(devices) == 2

    with pytest.raises(USBSelectionError):
        select_usb(devices, IDENTITY)


def test_duplicate_unavailable_still_ambiguous(tmp_path):
    make_device(tmp_path)

    second = make_device(
        tmp_path,
        topology="1-2.4",
        address=31,
    )

    (second / "authorized").write_text("0\n")

    devices = discover_usb(sysfs_root=tmp_path)

    with pytest.raises(USBSelectionError):
        select_usb(devices, IDENTITY)


def test_missing_identity(tmp_path):
    make_device(tmp_path)

    devices = discover_usb(sysfs_root=tmp_path)

    with pytest.raises(USBSelectionError):
        select_usb(
            devices,
            USBIdentity(0x303A, 0x1001, "OTHER"),
        )


def test_empty_serial(tmp_path):
    make_device(tmp_path, serial="")

    device, = discover_usb(sysfs_root=tmp_path)

    assert not device.compatible
    assert not device.available
    assert "MISSING_SERIAL" in device.reasons


def test_unauthorized(tmp_path):
    path = make_device(tmp_path)

    (path / "authorized").write_text("0\n")

    device, = discover_usb(sysfs_root=tmp_path)

    assert device.compatible
    assert not device.available
    assert "DEVICE_NOT_AUTHORIZED" in device.reasons


def test_detached_cdc_remains_discoverable(tmp_path):
    path = make_device(tmp_path)

    for number in (0, 1):
        (
            path / f"1-2.3:1.{number}" / "driver"
        ).unlink()

    device, = discover_usb(sysfs_root=tmp_path)

    assert device.compatible
    assert not device.available


def test_usbfs_owned_data(tmp_path):
    path = make_device(tmp_path)

    control = path / "1-2.3:1.0" / "driver"
    data = path / "1-2.3:1.1" / "driver"

    control.unlink()
    data.unlink()

    driver = tmp_path / "_drivers" / "usbfs"
    driver.mkdir()

    data.symlink_to(driver)

    device, = discover_usb(sysfs_root=tmp_path)

    assert device.compatible
    assert not device.available


def test_other_interface_bound(tmp_path):
    path = make_device(tmp_path)

    driver = tmp_path / "_drivers" / "other"
    driver.mkdir()

    (
        path / "1-2.3:1.2" / "driver"
    ).symlink_to(driver)

    device, = discover_usb(sysfs_root=tmp_path)

    assert device.compatible
    assert not device.available
    assert "OTHER_INTERFACE_BOUND" in device.reasons


@pytest.mark.parametrize(
    "filename,value",
    [
        ("bmAttributes", "03"),
        ("wMaxPacketSize", "0020"),
        ("bEndpointAddress", "82"),
    ],
)
def test_invalid_endpoint(tmp_path, filename, value):
    path = make_device(tmp_path)

    endpoint = path / "1-2.3:1.1" / "ep_81"

    (endpoint / filename).write_text(value + "\n")

    device, = discover_usb(sysfs_root=tmp_path)

    assert not device.compatible
    assert not device.available


def test_invalid_interface_class(tmp_path):
    path = make_device(tmp_path)

    (
        path / "1-2.3:1.1" / "bInterfaceClass"
    ).write_text("ff\n")

    device, = discover_usb(sysfs_root=tmp_path)

    assert not device.compatible


def test_changed_usb_address(tmp_path):
    path = make_device(tmp_path)

    first, = discover_usb(sysfs_root=tmp_path)

    (path / "devnum").write_text("31\n")

    second, = discover_usb(sysfs_root=tmp_path)

    assert first.instance.identity == second.instance.identity
    assert first.instance != second.instance


def test_malformed_instance_fails_closed(tmp_path):
    path = make_device(tmp_path)

    (path / "devnum").write_text("invalid\n")

    with pytest.raises(USBDiscoveryError):
        discover_usb(sysfs_root=tmp_path)


def test_missing_instance_attribute(tmp_path):
    path = make_device(tmp_path)

    (path / "serial").unlink()

    with pytest.raises(USBDiscoveryError):
        discover_usb(sysfs_root=tmp_path)


def test_missing_sysfs_root(tmp_path):
    with pytest.raises(USBDiscoveryError):
        discover_usb(
            sysfs_root=tmp_path / "nonexistent"
        )
