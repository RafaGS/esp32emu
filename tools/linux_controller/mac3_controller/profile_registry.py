"""Local profile registry. A display-name hint never authorizes guest input.

No I/O, session ownership, or implicit fallback. The versioned identity mode uses explicit project mappings.
Only Mac3 is registered; test profiles are not shipped.
"""
from dataclasses import dataclass
from enum import Enum, auto
import re
from types import MappingProxyType
from typing import Callable
from .profile import MachineProfile
from .mac3_profile import Mac3Profile
from .core.managed_console_receiver import InfoReply
from .core.firmware_identity import PROJECT, FirmwareIdentity

_ID = re.compile(r"[a-z][a-z0-9_-]{0,31}", re.ASCII)
_TOKEN = re.compile(r"[!-~]{1,64}", re.ASCII)

@dataclass(frozen=True, slots=True)
class ProfileEntry:
    machine_id: str
    info_token: str
    factory: Callable[[], MachineProfile]
    firmware_project: str | None = None

    def __post_init__(self):
        if type(self.machine_id) is not str or not _ID.fullmatch(self.machine_id):
            raise ValueError("Invalid canonical profile ID")
        if type(self.info_token) is not str or not _TOKEN.fullmatch(self.info_token):
            raise ValueError("Invalid display token")
        if not callable(self.factory):
            raise TypeError("Profile factory required")
        if self.firmware_project is not None and (
                type(self.firmware_project) is not str
                or PROJECT.fullmatch(self.firmware_project) is None):
            raise ValueError("Invalid firmware project mapping")

class DisplayHint(Enum):
    MATCH = auto()
    UNKNOWN = auto()
    MISMATCH = auto()
    AMBIGUOUS = auto()

class ProfileRegistry:
    def __init__(self, entries):
        by_id = {}
        projects = set()
        for entry in entries:
            if type(entry) is not ProfileEntry:
                raise TypeError("ProfileEntry required")
            if entry.machine_id in by_id:
                raise ValueError("Duplicate profile ID")
            if entry.firmware_project is not None:
                if entry.firmware_project in projects:
                    raise ValueError("Duplicate firmware project mapping")
                projects.add(entry.firmware_project)
            by_id[entry.machine_id] = entry
        self._entries = MappingProxyType(by_id)

    @property
    def entries(self):
        return self._entries

    def entry(self, machine_id):
        if type(machine_id) is not str or machine_id not in self._entries:
            raise ValueError("Unknown explicit profile")
        return self._entries[machine_id]

    def create(self, machine_id):
        entry = self.entry(machine_id)
        profile = entry.factory()
        if profile.machine_id != entry.machine_id:
            raise ValueError("Factory returned a different profile")
        return profile

    def expected_firmware_project(self, selected_profile):
        """Qualified, explicit profile-to-project mapping; no display hint."""
        entry = self.entry(getattr(selected_profile, "machine_id", None))
        if entry.firmware_project is None:
            raise ValueError("Profile has no qualified firmware project")
        if type(selected_profile) is not type(self.create(entry.machine_id)):
            raise ValueError("Selected profile is not the registered implementation")
        return entry.firmware_project

    def resolve_firmware_identity(self, identity: FirmwareIdentity, *,
                                  selected_id: str | None = None) -> ProfileEntry:
        """Resolve a validated identity to one registered entry, without I/O.

        None denotes automatic selection; an explicit ID must match exactly.
        No factories run here. The caller must enforce fresh nonce, device,
        boot, capability and session admission checks on the owning worker.
        This result alone never authorizes guest input.
        """
        if type(identity) is not FirmwareIdentity:
            raise TypeError("Parsed FirmwareIdentity required")
        selected = None if selected_id is None else self.entry(selected_id)
        found = tuple(e for e in self._entries.values()
                      if e.firmware_project is not None
                      and e.firmware_project == identity.project)
        if len(found) != 1:
            raise ValueError("Unknown or ambiguous firmware project")
        entry = found[0]
        if selected is not None and entry is not selected:
            raise ValueError("Explicit profile does not match firmware project")
        return entry

    def display_hint(self, selected_id, info):
        """Compare a parsed EMUINFO token. Not unique machine/boot proof."""
        selected = self.entry(selected_id)
        if type(info) is not InfoReply or type(info.machine) is not str:
            raise TypeError("Parsed InfoReply required")
        found = tuple(e for e in self._entries.values() if e.info_token == info.machine)
        if not found:
            return DisplayHint.UNKNOWN
        if len(found) != 1:
            return DisplayHint.AMBIGUOUS
        return DisplayHint.MATCH if found[0] == selected else DisplayHint.MISMATCH

DEFAULT_REGISTRY = ProfileRegistry((ProfileEntry("mac3", "Mac", Mac3Profile, firmware_project="esp32mac3"),))
