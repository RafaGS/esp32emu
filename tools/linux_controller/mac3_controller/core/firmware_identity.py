"""Proposed read-only firmware identity v1 codec; not connected to any I/O.

H I <fresh-nonce> -> EMUID 1 <echoed-nonce> <boot-id> <project-name>
Both numeric fields are canonical uppercase hexadecimal, nonzero uint64.
The caller owns unique per-connection nonce generation, strict stream framing,
deadlines, device revalidation, and the admission gate. Identity is not
cryptographic attestation: a device can lie about any returned field.
"""
from dataclasses import dataclass
import re
from .hid_protocol import HIDToken

MAX_UINT64=(1<<64)-1
PROJECT=re.compile(r"[a-z][a-z0-9_-]{0,30}",re.ASCII)
REPLY=re.compile(rb"EMUID 1 ([0-9A-F]{16}) ([0-9A-F]{16}) ([a-z][a-z0-9_-]{0,30})\n")
MAX_REPLY=74  # 6+1+1+16+1+16+1+31+1

class IdentityProtocolError(ValueError):
    pass

def _uint64(value):
    if type(value) is not int or not 1<=value<=MAX_UINT64:
        raise IdentityProtocolError("Nonzero uint64 required")
    return value

def _project(value):
    if type(value) is not str or PROJECT.fullmatch(value) is None:
        raise IdentityProtocolError("Invalid project identifier")
    return value

@dataclass(frozen=True,slots=True)
class FirmwareIdentity:
    nonce:int
    boot_id:int
    project:str

    def __post_init__(self):
        _uint64(self.nonce)
        _uint64(self.boot_id)
        _project(self.project)

def query(nonce:int)->bytes:
    return f"H I {_uint64(nonce):016X}\n".encode("ascii")

def parse_reply(wire:bytes,expected_nonce:int)->FirmwareIdentity:
    """Parse exactly one complete canonical LF-framed line; no log skipping."""
    _uint64(expected_nonce)
    if type(wire) is not bytes or len(wire)>MAX_REPLY:
        raise IdentityProtocolError("Invalid identity frame")
    match=REPLY.fullmatch(wire)
    if match is None:
        raise IdentityProtocolError("Invalid or unsupported identity reply")
    nonce,boot,project=match.groups()
    parsed=FirmwareIdentity(int(nonce,16),int(boot,16),project.decode("ascii"))
    if parsed.nonce!=expected_nonce:
        raise IdentityProtocolError("Identity nonce mismatch")
    return parsed

def require_project(identity:FirmwareIdentity,expected_project:str)->None:
    """Explicit registry/project comparison, not a proof of device authenticity."""
    if type(identity) is not FirmwareIdentity:
        raise IdentityProtocolError("Parsed identity required")
    if identity.project!=_project(expected_project):
        raise IdentityProtocolError("Firmware project mismatch")

def require_boot(identity:FirmwareIdentity,token:HIDToken)->None:
    """Call after BEGIN acknowledgement and before mouse activation/input."""
    if type(identity) is not FirmwareIdentity or type(token) is not HIDToken:
        raise IdentityProtocolError("Identity and HID token required")
    if identity.boot_id!=token.boot_id:
        raise IdentityProtocolError("Firmware boot changed")
