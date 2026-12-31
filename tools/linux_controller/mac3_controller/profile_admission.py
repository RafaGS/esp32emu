"""Pure local profile policy for opt-in combined managed identity admission.

This does not own I/O or authorize a session by itself. SerialClient performs
nonce, deadlines, cancellation and boot/session checks. The eventual manager
must provide the qualified usage policy and the wire trace must also enforce
the resulting binding. No production entrypoint opts in at this stage.
"""
from dataclasses import dataclass
from typing import Callable
from .profile_registry import ProfileRegistry, ProfileEntry
from .core.firmware_identity import FirmwareIdentity
from .core.hid_protocol import valid_usage
from .core.models import MachineCapabilities

@dataclass(frozen=True, slots=True)
class ResolvedProfile:
    identity: FirmwareIdentity
    generation: int
    entry: ProfileEntry
    profile: object
    usages: frozenset[int]

@dataclass(frozen=True, slots=True)
class ProfileAdmission:
    registry: ProfileRegistry
    qualified_usages: Callable
    selected_id: str | None = None

    def __post_init__(self):
        if type(self.registry) is not ProfileRegistry:
            raise TypeError("ProfileRegistry required")
        if not callable(self.qualified_usages):
            raise TypeError("Qualified usage policy required")
        if self.selected_id is not None:
            self.registry.entry(self.selected_id)

    def resolve(self, identity: FirmwareIdentity, generation: int) -> ResolvedProfile:
        if type(generation) is not int or generation < 0:
            raise ValueError("Invalid generation")
        entry = self.registry.resolve_firmware_identity(identity, selected_id=self.selected_id)
        profile = self.registry.create(entry.machine_id)
        caps = profile.capabilities
        if type(caps) is not MachineCapabilities or caps.keyboard is not True or caps.mouse_relative is not True:
            raise ValueError("Combined profile requires qualified keyboard and relative mouse")
        usages = self.qualified_usages(profile)
        if type(usages) is not frozenset or not usages or any(type(u) is not int or not valid_usage(u) for u in usages):
            raise ValueError("Invalid qualified HID usage policy")
        return ResolvedProfile(identity, generation, entry, profile, usages)
