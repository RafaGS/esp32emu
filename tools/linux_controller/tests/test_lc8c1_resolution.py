from types import SimpleNamespace
from unittest.mock import Mock
import pytest
from mac3_controller.core.firmware_identity import (
    FirmwareIdentity, parse_reply, IdentityProtocolError,
)
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY

def parsed(project, nonce=1, boot=7):
    return parse_reply(f"EMUID 1 {nonce:016X} {boot:016X} {project}\n".encode(), nonce)

@pytest.fixture
def registry():
    factory=Mock(side_effect=AssertionError("Resolver must not instantiate a profile"))
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
        ProfileEntry("synthetic", "Mac", factory, "lc8c1_synthetic"),
        ProfileEntry("unqualified", "lc8c1_unqualified", factory)))
    return reg,factory

def test_registered_mac3_auto():
    entry=DEFAULT_REGISTRY.resolve_firmware_identity(parsed("esp32mac3"))
    assert entry is DEFAULT_REGISTRY.entry("mac3")

def test_explicit_mac3_matches():
    assert DEFAULT_REGISTRY.resolve_firmware_identity(parsed("esp32mac3"),selected_id="mac3") is DEFAULT_REGISTRY.entry("mac3")

def test_synthetic_exact_project_without_factory(registry):
    reg,factory=registry
    for explicit in (None,"synthetic"):
        assert reg.resolve_firmware_identity(parsed("lc8c1_synthetic"), selected_id=explicit) is reg.entry("synthetic")
    factory.assert_not_called()

@pytest.mark.parametrize("project",["esp32ami","esp32pcw","mac3","lc8c1_unqualified","esp32mac3_extra","unknown"])
def test_unknown_no_fallback(registry,project):
    reg,factory=registry
    with pytest.raises(ValueError,match="Unknown or ambiguous"):
        reg.resolve_firmware_identity(parsed(project))
    with pytest.raises(ValueError,match="Unknown or ambiguous"):
        reg.resolve_firmware_identity(parsed(project),selected_id="mac3")
    factory.assert_not_called()

@pytest.mark.parametrize("project,selected",[
    ("esp32mac3","synthetic"),("lc8c1_synthetic","mac3"),("esp32mac3","unqualified")
])
def test_explicit_mismatch(registry,project,selected):
    reg,factory=registry
    with pytest.raises(ValueError,match="does not match"):
        reg.resolve_firmware_identity(parsed(project),selected_id=selected)
    factory.assert_not_called()

@pytest.mark.parametrize("selected",["", "Mac", "unknown", True, 1, [], " mac3"])
def test_invalid_explicit_never_becomes_auto(registry,selected):
    reg,factory=registry
    with pytest.raises(ValueError,match="Unknown explicit profile"):
        reg.resolve_firmware_identity(parsed("esp32mac3"),selected_id=selected)
    factory.assert_not_called()

@pytest.mark.parametrize("identity",[None, "esp32mac3", b"esp32mac3", {"project":"esp32mac3"}, SimpleNamespace(project="esp32mac3")])
def test_nonidentity_refused(registry,identity):
    reg,factory=registry
    with pytest.raises(TypeError,match="Parsed FirmwareIdentity"):
        reg.resolve_firmware_identity(identity)
    factory.assert_not_called()

def test_parser_rejects_bad_nonce_and_project():
    with pytest.raises(IdentityProtocolError):
        parse_reply(b"EMUID 1 0000000000000001 0000000000000007 esp32mac3\n",2)
    with pytest.raises(IdentityProtocolError):
        parsed("ESP32MAC3")

def test_no_project_mapping_cannot_match_display_token(registry):
    reg,factory=registry
    with pytest.raises(ValueError):
        reg.resolve_firmware_identity(parsed("lc8c1_unqualified"),selected_id="unqualified")
    factory.assert_not_called()

def test_duplicate_project_rejected_at_construction(registry):
    reg,factory=registry
    with pytest.raises(ValueError,match="Duplicate firmware project"):
        ProfileRegistry((*reg.entries.values(),ProfileEntry("duplicate","Different",factory,"esp32mac3")))
    factory.assert_not_called()

def test_resolution_stateless_across_boots(registry):
    reg,factory=registry
    first=reg.resolve_firmware_identity(parsed("esp32mac3",1,7))
    second=reg.resolve_firmware_identity(parsed("lc8c1_synthetic",2,8))
    assert first is reg.entry("mac3") and second is reg.entry("synthetic")
    assert tuple(DEFAULT_REGISTRY.entries)==("mac3",)
    with pytest.raises(ValueError):
        DEFAULT_REGISTRY.resolve_firmware_identity(parsed("lc8c1_synthetic"))
    factory.assert_not_called()
