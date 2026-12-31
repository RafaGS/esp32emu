from types import MappingProxyType
import pytest
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY
from mac3_controller.core.firmware_identity import FirmwareIdentity, require_project, require_boot, IdentityProtocolError
from mac3_controller.core.models import MachineCapabilities
from mac3_controller.core.hid_protocol import HIDToken

class SyntheticKeyboardOnly:
    # Deliberately independent of Mac3. Registry probes only, never registered
    # globally, never given a transport, and not an emulator implementation.
    machine_id = "lc8_test_only"
    name = "Synthetic keyboard only"
    version = "0"
    capabilities = MachineCapabilities(keyboard=True)
    layout = (("A",),)
    keys = MappingProxyType({"A": 1})
    modifiers = MappingProxyType({})
    locks = frozenset()

@pytest.fixture
def local_registry():
    return ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
        ProfileEntry("lc8_test_only", "Mac", SyntheticKeyboardOnly, "lc8_test_only")))

def test_fixture_not_shipped(local_registry):
    assert tuple(DEFAULT_REGISTRY.entries) == ("mac3",)
    with pytest.raises(ValueError):
        DEFAULT_REGISTRY.create("lc8_test_only")
    p = local_registry.create("lc8_test_only")
    assert type(p) is SyntheticKeyboardOnly
    assert local_registry.expected_firmware_project(p) == "lc8_test_only"
    assert p.capabilities.keyboard and not p.capabilities.mouse_relative

def test_firmware_mapping_disjoint(local_registry):
    synthetic = local_registry.create("lc8_test_only")
    mac = local_registry.create("mac3")
    for p in (synthetic, mac):
        project = local_registry.expected_firmware_project(p)
        other = mac if p is synthetic else synthetic
        verified = FirmwareIdentity(1, 7, project)
        require_project(verified, project)
        require_boot(verified, HIDToken(7, 1))
        with pytest.raises(IdentityProtocolError):
            require_project(verified, local_registry.expected_firmware_project(other))
        with pytest.raises(IdentityProtocolError):
            require_boot(verified, HIDToken(8, 1))

@pytest.mark.parametrize("project", ["esp32ami", "esp32pcw", "unregistered"])
def test_unknown_does_not_match_known_profile(project):
    identity = FirmwareIdentity(1, 7, project)
    with pytest.raises(IdentityProtocolError):
        require_project(identity, DEFAULT_REGISTRY.expected_firmware_project(DEFAULT_REGISTRY.create("mac3")))

def test_duplicate_project_rejected():
    with pytest.raises(ValueError):
        ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
            ProfileEntry("lc8_test_only", "Mac", SyntheticKeyboardOnly, "esp32mac3")))
