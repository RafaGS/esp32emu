from types import SimpleNamespace
from unittest.mock import Mock, patch
from mac3_controller.connection import ConnectionManager
from mac3_controller.transports.discovery import HardwareClass, discover_serial_devices
from mac3_controller.transports.configuration import ConnectionProfile as P, ResolutionStatus as S

def make_device(vid=0x1a86,pid=0x55d3):
    raw=SimpleNamespace(device="/dev/fake",vid=vid,pid=pid,serial_number="S",manufacturer="Q",product="bridge",description="d",interface="i",location="l",hwid="h")
    return discover_serial_devices(lambda:[raw],lambda _:"/canonical",lambda:(),lambda:())[0]

def test_manager_discovery_delegates_and_preserves_metadata():
    manager=ConnectionManager(); expected=(make_device(),)
    with patch("mac3_controller.connection.discover_serial_devices", return_value=expected) as discover:
        assert manager.discover_devices() is expected
        discover.assert_called_once_with()
    d=manager.discover_devices if False else expected[0]
    assert d.metadata.serial_number=="S" and d.metadata.vid==0x1a86

def test_manager_resolves_explicit_and_incompatible_profiles_without_side_effects():
    manager=ConnectionManager(); d=make_device()
    ok=manager.resolve_device_config(d,P.WAVESHARE_UART)
    bad=manager.resolve_device_config(d,P.USB_SERIAL_JTAG)
    assert ok.status is S.VALID and bad.status is S.INCOMPATIBLE
    assert manager.client is None and manager.generation==0

def test_manager_propagates_conflict_without_opening():
    manager=ConnectionManager(); d=make_device()
    conflict=type(d)(d.metadata,d.observations,d.routes,d.canonical_path,d.route_state,HardwareClass.CONFLICT,("test conflict",),d.identity_key)
    result=manager.resolve_device_config(conflict,P.WAVESHARE_UART)
    assert result.status is S.UNUSABLE and manager.client is None
