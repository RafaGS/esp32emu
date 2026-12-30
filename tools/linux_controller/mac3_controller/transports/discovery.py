"""Read-only snapshot of serial routes and observed USB hardware."""
from __future__ import annotations

import os
import stat
from dataclasses import dataclass
from enum import Enum
from typing import Callable, Iterable

from serial.tools import list_ports


class HardwareClass(Enum):
    QINHENG_USB_UART = "qinheng-usb-uart"
    ESPRESSIF_USB_SERIAL_JTAG = "espressif-usb-serial-jtag"
    UNKNOWN = "unknown"
    UNAVAILABLE = "unavailable"
    CONFLICT = "conflict"


class RouteState(Enum):
    RESOLVED = "resolved"
    UNRESOLVED = "unresolved"
    DISAPPEARED = "disappeared"


@dataclass(frozen=True, slots=True)
class SerialPortMetadata:
    device: str
    vid: int | None = None
    pid: int | None = None
    serial_number: str | None = None
    manufacturer: str | None = None
    product: str | None = None
    description: str | None = None
    interface: str | None = None
    location: str | None = None
    hwid: str | None = None


@dataclass(frozen=True, slots=True)
class PhysicalSerialDevice:
    metadata: SerialPortMetadata | None
    observations: tuple[SerialPortMetadata, ...]
    routes: tuple[str, ...]
    canonical_path: str | None
    route_state: RouteState
    hardware: HardwareClass
    conflicts: tuple[str, ...]
    identity_key: tuple[str, ...]


PortProvider = Callable[[], Iterable[object]]
PathResolver = Callable[[str], str]
AliasProvider = Callable[[], Iterable[str]]


def _resolve(path: str) -> str:
    resolved = os.path.realpath(path)
    try:
        mode = os.stat(resolved).st_mode
    except FileNotFoundError:
        return ""
    return resolved if stat.S_ISCHR(mode) else ""


def _metadata(port: object) -> SerialPortMetadata:
    return SerialPortMetadata(**{
        field: getattr(port, field, None) for field in (
            "device", "vid", "pid", "serial_number", "manufacturer",
            "product", "description", "interface", "location", "hwid",
        )
    })


def classify_hardware(metadata: SerialPortMetadata | None) -> HardwareClass:
    if metadata is None or metadata.vid is None or metadata.pid is None:
        return HardwareClass.UNAVAILABLE
    pair = (metadata.vid, metadata.pid)
    if pair == (0x1A86, 0x55D3):
        return HardwareClass.QINHENG_USB_UART
    if pair == (0x303A, 0x1001):
        return HardwareClass.ESPRESSIF_USB_SERIAL_JTAG
    return HardwareClass.UNKNOWN


def _aliases(directory: str) -> tuple[str, ...]:
    try:
        return tuple(sorted(os.path.join(directory, name) for name in os.listdir(directory)))
    except OSError:
        return ()


def discover_serial_devices(
    port_provider: PortProvider | None = None,
    path_resolver: PathResolver = _resolve,
    by_id_provider: AliasProvider | None = None,
    by_path_provider: AliasProvider | None = None,
) -> tuple[PhysicalSerialDevice, ...]:
    """Return a deterministic discovery snapshot; no route is opened.

    Metadata is observation-time evidence. Callers must re-enumerate and
    compare route, canonical path and available USB IDs immediately before
    opening. A canonical path alone is not a permanent physical identity.
    """
    provider = port_provider if port_provider is not None else list_ports.comports
    records: list[tuple[str, SerialPortMetadata, str | None, RouteState]] = []
    for raw in provider():
        meta = _metadata(raw)
        route = meta.device or ""
        canonical = None
        state = RouteState.UNRESOLVED
        if route:
            try:
                result = path_resolver(route)
                if result:
                    canonical, state = result, RouteState.RESOLVED
                else:
                    state = RouteState.DISAPPEARED
            except (OSError, RuntimeError, ValueError):
                state = RouteState.DISAPPEARED
        records.append((route, meta, canonical, state))

    providers = (
        by_id_provider if by_id_provider is not None else lambda: _aliases("/dev/serial/by-id"),
        by_path_provider if by_path_provider is not None else lambda: _aliases("/dev/serial/by-path"),
    )
    known = {canonical for _, _, canonical, _ in records if canonical}
    aliases: dict[str, list[str]] = {}
    for alias_provider in providers:
        try:
            candidates = alias_provider()
        except OSError:
            continue
        for alias in candidates:
            try:
                target = path_resolver(alias)
            except (OSError, RuntimeError, ValueError):
                continue
            if target in known:
                aliases.setdefault(target, []).append(alias)

    groups: dict[str, list[tuple[str, SerialPortMetadata, str | None, RouteState]]] = {}
    unresolved = []
    for rec in records:
        route, _, canonical, _ = rec
        (groups.setdefault(canonical, []).append(rec) if canonical else unresolved.append(rec))

    devices: list[PhysicalSerialDevice] = []
    for canonical, group in groups.items():
        observations = tuple(sorted({r[1] for r in group}, key=repr))
        routes = tuple(sorted({r[0] for r in group} | set(aliases.get(canonical, ()))))
        pairs = {(m.vid, m.pid) for m in observations if m.vid is not None and m.pid is not None}
        conflicts = []
        vids = {m.vid for m in observations if m.vid is not None}
        pids = {m.pid for m in observations if m.pid is not None}
        if len(vids) > 1:
            conflicts.append("contradictory VID values: " + ", ".join(f"{v:04X}" for v in sorted(vids)))
        if len(pids) > 1:
            conflicts.append("contradictory PID values: " + ", ".join(f"{v:04X}" for v in sorted(pids)))
        for field in ("serial_number", "manufacturer", "product", "interface", "location"):
            values = {getattr(m, field) for m in observations if getattr(m, field) is not None}
            if len(values) > 1:
                conflicts.append(f"contradictory {field}: " + ", ".join(sorted(values)))
        complete_classes = {classify_hardware(m) for m in observations if m.vid is not None and m.pid is not None}
        hardware = HardwareClass.CONFLICT if conflicts else (next(iter(complete_classes)) if len(complete_classes) == 1 else HardwareClass.UNAVAILABLE if not complete_classes else HardwareClass.CONFLICT)
        chosen = None if conflicts else next(
            (m for m in observations if m.vid is not None and m.pid is not None),
            observations[0] if observations else None,
        )
        devices.append(PhysicalSerialDevice(chosen, observations, routes, canonical, RouteState.RESOLVED, hardware, tuple(conflicts), ("path", canonical)))
    for i, (route, meta, _, state) in enumerate(sorted(unresolved, key=lambda x: (x[0], repr(x[1]), x[3].value))):
        devices.append(PhysicalSerialDevice(meta, (meta,), (route,) if route else (), None, state, classify_hardware(meta), (), ("unresolved", route, repr(meta), str(i))))
    return tuple(sorted(devices, key=lambda d: (d.canonical_path or "~", d.routes, d.identity_key)))
