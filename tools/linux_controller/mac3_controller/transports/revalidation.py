"""Compare a selected discovery snapshot with a later observation."""
from dataclasses import dataclass
from enum import Enum
from typing import Iterable

from .discovery import HardwareClass, PhysicalSerialDevice, RouteState


class RevalidationStatus(Enum):
    COHERENT = "coherent"
    REJECTED = "rejected"


@dataclass(frozen=True, slots=True)
class RevalidationResult:
    status: RevalidationStatus
    current_device: PhysicalSerialDevice | None = None
    reason: str = ""

    @property
    def coherent(self) -> bool:
        return self.status is RevalidationStatus.COHERENT


def _known_identity(device: PhysicalSerialDevice) -> dict[str, set[object]]:
    fields = ("vid", "pid", "serial_number", "manufacturer", "product", "interface", "location")
    values: dict[str, set[object]] = {name: set() for name in fields}
    for observation in device.observations or ((device.metadata,) if device.metadata else ()):
        for name in fields:
            value = getattr(observation, name)
            if value is not None:
                values[name].add(value)
    return values


def revalidate_device(
    selected_device: PhysicalSerialDevice,
    selected_route: str,
    current_devices: Iterable[PhysicalSerialDevice],
) -> RevalidationResult:
    """Validate observable identity against a supplied fresh snapshot.

    This is a snapshot comparison only. Matching observable attributes do not
    establish permanent physical identity or eliminate open-time race windows.
    """
    candidates = [d for d in current_devices if selected_route in d.routes]
    if not candidates:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="selected route disappeared")
    if len(candidates) != 1:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="selected route is ambiguous")
    current = candidates[0]
    if current.route_state is not RouteState.RESOLVED or not current.canonical_path:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="selected route is unavailable")
    if current.conflicts or current.hardware is HardwareClass.CONFLICT:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="current identity has a conflict")
    if current.canonical_path != selected_device.canonical_path:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="canonical route changed")
    if current.hardware is not selected_device.hardware:
        return RevalidationResult(RevalidationStatus.REJECTED, reason="hardware classification changed")
    old = _known_identity(selected_device)
    new = _known_identity(current)
    for field, values in old.items():
        if len(values) > 1:
            return RevalidationResult(RevalidationStatus.REJECTED, reason=f"selected identity already conflicts for {field}")
        if values:
            if len(new[field]) != 1 or new[field] != values:
                return RevalidationResult(RevalidationStatus.REJECTED, reason=f"known {field} changed or disappeared")
    return RevalidationResult(RevalidationStatus.COHERENT, current_device=current)
