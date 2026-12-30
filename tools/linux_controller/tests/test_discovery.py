from types import SimpleNamespace

import pytest

from mac3_controller.transports.discovery import (
    HardwareClass,
    SerialPortMetadata,
    classify_hardware,
    discover_serial_devices,
)


def port(device, vid=None, pid=None, serial_number=None, **extra):
    return SimpleNamespace(
        device=device,
        vid=vid,
        pid=pid,
        serial_number=serial_number,
        manufacturer=extra.get("manufacturer"),
        product=extra.get("product"),
        description=extra.get("description"),
        interface=extra.get("interface"),
        location=extra.get("location"),
        hwid=extra.get("hwid"),
    )


def discover(ports, resolved=None):
    resolved = resolved or {p.device: p.device for p in ports}
    return discover_serial_devices(lambda: ports, lambda path: resolved[path], lambda: (), lambda: ())


@pytest.mark.parametrize("route", ["/dev/ttyACM0", "/dev/ttyACM1", "/dev/ttyUSB0"])
def test_qinheng_route_names_do_not_change_classification(route):
    [device] = discover([port(route, 0x1A86, 0x55D3)])
    assert device.hardware is HardwareClass.QINHENG_USB_UART
    assert device.routes == (route,)


@pytest.mark.parametrize("route", ["/dev/ttyACM0", "/dev/ttyACM1"])
def test_espressif_route_names_do_not_change_classification(route):
    [device] = discover([port(route, 0x303A, 0x1001)])
    assert device.hardware is HardwareClass.ESPRESSIF_USB_SERIAL_JTAG


def test_swapped_numbering_keeps_physical_classification():
    devices = discover([
        port("/dev/ttyACM0", 0x303A, 0x1001),
        port("/dev/ttyACM1", 0x1A86, 0x55D3),
    ])
    by_route = {d.routes[0]: d.hardware for d in devices}
    assert by_route["/dev/ttyACM0"] is HardwareClass.ESPRESSIF_USB_SERIAL_JTAG
    assert by_route["/dev/ttyACM1"] is HardwareClass.QINHENG_USB_UART


def test_unknown_and_missing_metadata_are_distinct():
    [unknown] = discover([port("/dev/ttyUSB9", 0x1234, 0x5678)])
    assert unknown.hardware is HardwareClass.UNKNOWN
    no_ids = SerialPortMetadata(device="/dev/ttyACM2")
    assert classify_hardware(no_ids) is HardwareClass.UNAVAILABLE
    [missing] = discover([SimpleNamespace(device="/dev/ttyACM2")])
    assert missing.hardware is HardwareClass.UNAVAILABLE
    assert missing.metadata.vid is None and missing.metadata.pid is None


def test_by_id_and_arbitrary_aliases_group_by_resolved_path():
    ps = [port("/dev/ttyACM0", 0x1A86, 0x55D3), port("/dev/serial/by-id/adapter")]
    [device] = discover(ps, {ps[0].device: "/dev/ttyACM0", ps[1].device: "/dev/ttyACM0"})
    assert device.routes == ("/dev/serial/by-id/adapter", "/dev/ttyACM0")
    assert device.hardware is HardwareClass.QINHENG_USB_UART


def test_distinct_physical_devices_with_same_vid_pid_are_not_merged():
    ps = [port("/dev/ttyACM0", 0x1A86, 0x55D3), port("/dev/ttyACM1", 0x1A86, 0x55D3)]
    devices = discover(ps)
    assert len(devices) == 2
    assert all(d.hardware is HardwareClass.QINHENG_USB_UART for d in devices)


@pytest.mark.parametrize("serials", [(None, None), ("same", "same")])
def test_serial_numbers_do_not_merge_devices(serials):
    ps = [port("/dev/ttyUSB0", 0x1A86, 0x55D3, serials[0]), port("/dev/ttyUSB1", 0x1A86, 0x55D3, serials[1])]
    assert len(discover(ps)) == 2


def test_broken_alias_and_disappearing_device_are_retained_without_canonical_path():
    ps = [port("/dev/serial/by-id/gone", 0x1A86, 0x55D3)]
    devices = discover(ps, {ps[0].device: ""})
    assert len(devices) == 1
    assert devices[0].routes == (ps[0].device,)
    assert devices[0].canonical_path is None
    assert devices[0].hardware is HardwareClass.QINHENG_USB_UART


def test_empty_enumeration():
    assert discover_serial_devices(lambda: [], lambda p: p) == ()


def test_resolver_error_preserves_observation():
    device, = discover_serial_devices(lambda: [port("/dev/ttyUSB2")], lambda _: (_ for _ in ()).throw(OSError("gone")))
    assert device.routes == ("/dev/ttyUSB2",)
    assert device.canonical_path is None


def test_conflicting_vid_pid_alias_observations_are_explicit_and_order_independent():
    a = port("/route/a", 0x1A86, 0x55D3, manufacturer="QinHeng")
    b = port("/route/b", 0x303A, 0x1001, manufacturer="Espressif")
    resolver = lambda _: "/physical/node"
    first = discover_serial_devices(lambda: [a, b], resolver, lambda: (), lambda: ())
    second = discover_serial_devices(lambda: [b, a], resolver, lambda: (), lambda: ())
    assert first == second
    [device] = first
    assert device.hardware is HardwareClass.CONFLICT
    assert len(device.observations) == 2
    assert device.metadata is None
    assert any("VID" in reason for reason in device.conflicts)
    assert any("PID" in reason for reason in device.conflicts)
    assert device.routes == ("/route/a", "/route/b")


def test_incomplete_metadata_is_not_a_conflict_and_pairs_are_not_synthesized():
    a = port("/route/a", 0x1A86, None)
    b = port("/route/b", None, 0x55D3)
    [device] = discover_serial_devices(lambda: [a, b], lambda _: "/physical/node", lambda: (), lambda: ())
    assert device.hardware is HardwareClass.UNAVAILABLE
    assert not device.conflicts
    assert all(not (m.vid is not None and m.pid is not None) for m in device.observations)


def test_aliases_from_by_id_and_by_path_filesystem_directories(tmp_path):
    import os

    node = tmp_path / "ttyACM0"
    node.touch()
    by_id = tmp_path / "serial" / "by-id"
    by_path = tmp_path / "serial" / "by-path"
    by_id.mkdir(parents=True)
    by_path.mkdir(parents=True)
    id_alias = by_id / "usb-adapter"
    path_alias = by_path / "pci-route"
    id_alias.symlink_to(node)
    path_alias.symlink_to(node)
    device = port(str(node), 0x1A86, 0x55D3)
    [found] = discover_serial_devices(
        lambda: [device],
        lambda path: os.path.realpath(path) if os.path.exists(path) else "",
        lambda: [str(id_alias)],
        lambda: [str(path_alias)],
    )
    assert found.routes == tuple(sorted((str(node), str(id_alias), str(path_alias))))


def test_missing_alias_directories_are_empty_and_nonfatal():
    found = discover_serial_devices(
        lambda: [], lambda _: "", lambda: (_ for _ in ()).throw(FileNotFoundError()),
        lambda: (_ for _ in ()).throw(PermissionError()),
    )
    assert found == ()


def test_broken_alias_is_not_promoted_to_device(tmp_path):
    import os

    aliases = tmp_path / "by-id"
    aliases.mkdir()
    broken = aliases / "orphan"
    broken.symlink_to(tmp_path / "missing")
    node = tmp_path / "ttyUSB0"
    node.touch()
    found, = discover_serial_devices(
        lambda: [port(str(node), 0x1A86, 0x55D3)],
        lambda path: os.path.realpath(path) if os.path.exists(path) else "",
        lambda: [str(broken)], lambda: [],
    )
    assert found.routes == (str(node),)
    assert str(broken) not in found.routes


def test_default_resolver_rejects_regular_file_and_broken_symlink(tmp_path):
    from mac3_controller.transports.discovery import RouteState

    regular = tmp_path / "regular"
    regular.touch()
    broken = tmp_path / "broken"
    broken.symlink_to(tmp_path / "missing")
    found = discover_serial_devices(lambda: [port(str(regular)), port(str(broken))])
    assert len(found) == 2
    assert all(d.canonical_path is None for d in found)
    assert all(d.route_state is RouteState.DISAPPEARED for d in found)


def test_revalidation_snapshot_contains_route_path_and_usb_identity():
    node = "/dev/fake-route"
    [device] = discover([port(node, 0x1A86, 0x55D3, "serial-x")])
    assert device.routes == (node,)
    assert device.canonical_path == node
    assert device.metadata.vid == 0x1A86
    assert device.metadata.pid == 0x55D3
    assert device.metadata.serial_number == "serial-x"
    assert device.route_state.value == "resolved"


def test_representative_metadata_prefers_complete_pair_over_earlier_alias():
    alias = port("/alias", None, None)
    node = port("/node", 0x1A86, 0x55D3, "serial")
    [device] = discover_serial_devices(lambda: [alias, node], lambda _: "/physical", lambda: (), lambda: ())
    assert device.metadata == SerialPortMetadata("/node", 0x1A86, 0x55D3, "serial", None, None, None, None, None, None)
    assert len(device.observations) == 2


@pytest.mark.parametrize("partial,expected", [
    ((0x1A86, None), HardwareClass.QINHENG_USB_UART),
    ((0x303A, None), HardwareClass.CONFLICT),
    ((None, 0x1001), HardwareClass.CONFLICT),
])
def test_partial_vid_pid_contradictions_are_detected(partial, expected):
    complete = port("/complete", 0x1A86, 0x55D3)
    incomplete = port("/partial", *partial)
    [device] = discover_serial_devices(lambda: [incomplete, complete], lambda _: "/physical", lambda: (), lambda: ())
    assert device.hardware is expected
    assert bool(device.conflicts) is (expected is HardwareClass.CONFLICT)
    assert device == discover_serial_devices(lambda: [complete, incomplete], lambda _: "/physical", lambda: (), lambda: ())[0]


def test_partial_complementary_observations_do_not_create_pair():
    a = port("/a", 0x1A86, None)
    b = port("/b", None, 0x55D3)
    [device] = discover_serial_devices(lambda: [a, b], lambda _: "/physical", lambda: (), lambda: ())
    assert device.hardware is HardwareClass.UNAVAILABLE
    assert not device.conflicts
    if device.metadata is not None:
        assert device.metadata in device.observations
        assert not (device.metadata.vid is not None and device.metadata.pid is not None)
    reverse, = discover_serial_devices(lambda: [b, a], lambda _: "/physical", lambda: (), lambda: ())
    assert device == reverse


def test_complete_pair_and_absent_metadata_are_compatible():
    complete = port("/complete", 0x1A86, 0x55D3)
    absent = port("/alias")
    [device] = discover_serial_devices(lambda: [absent, complete], lambda _: "/physical", lambda: (), lambda: ())
    assert device.hardware is HardwareClass.QINHENG_USB_UART
    assert device.metadata.vid == 0x1A86 and device.metadata.pid == 0x55D3
