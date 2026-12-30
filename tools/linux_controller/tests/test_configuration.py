from dataclasses import replace
from types import SimpleNamespace
import pytest
from mac3_controller.transports.discovery import discover_serial_devices, HardwareClass, RouteState
from mac3_controller.transports.configuration import ConnectionProfile as P, ResolutionStatus as S, resolve_transport_configuration
from mac3_controller.core.models import DEFAULT_MAC3_USB_NATIVE, DEFAULT_MAC3_USB_UART, TransportConfig


def device(vid, pid):
    raw=SimpleNamespace(device='/dev/fake',vid=vid,pid=pid,serial_number=None,manufacturer=None,product=None,description=None,interface=None,location=None,hwid=None)
    return discover_serial_devices(lambda:[raw],lambda p:'/fake/canonical',lambda:(),lambda:())[0]

@pytest.mark.parametrize('hw,profile,expected,config',[(device(0x1a86,0x55d3),P.WAVESHARE_UART,S.VALID,DEFAULT_MAC3_USB_UART),(device(0x303a,0x1001),P.USB_SERIAL_JTAG,S.VALID,DEFAULT_MAC3_USB_NATIVE)])
def test_known_profiles(hw,profile,expected,config):
    result=resolve_transport_configuration(hw,profile)
    assert result.status is expected and result.config is config
    assert (config.baudrate,config.dtr,config.rts,config.read_timeout_s,config.write_timeout_s,config.command_separator,config.inter_command_delay_s)==((921600,False,False,.2,2.0,b'\n',.1) if profile is P.WAVESHARE_UART else (115200,True,False,.2,2.0,b'\n',.1))

@pytest.mark.parametrize('d', [device(0x1a86,0x55d3), device(0x303a,0x1001)])
def test_known_hardware_without_profile_requires_manual(d):
    result=resolve_transport_configuration(d)
    assert result.status is S.MANUAL_REQUIRED and result.config is None

def test_incompatible_profile():
    assert resolve_transport_configuration(device(0x1a86,0x55d3),P.USB_SERIAL_JTAG).status is S.INCOMPATIBLE

def test_unknown_requires_manual_and_accepts_explicit_config():
    d=device(0x1234,0x5678); cfg=TransportConfig(9600,False,False)
    assert resolve_transport_configuration(d).status is S.MANUAL_REQUIRED
    r=resolve_transport_configuration(d,manual_config=cfg)
    assert r.status is S.VALID and r.config is cfg

def test_missing_metadata_requires_manual():
    d=device(None,None)
    assert d.hardware is HardwareClass.UNAVAILABLE
    assert resolve_transport_configuration(d).status is S.MANUAL_REQUIRED

def test_conflict_and_unresolved_routes_are_unusable():
    d = device(0x1A86, 0x55D3)

    conflict = replace(
        d,
        hardware=HardwareClass.CONFLICT,
        metadata=None,
        conflicts=("contradictory VID values",),
    )

    for profile in (None, P.WAVESHARE_UART, P.USB_SERIAL_JTAG):
        result = resolve_transport_configuration(
            conflict, profile
        )
        assert result.status is S.UNUSABLE
        assert result.config is None

    broken = replace(
        d,
        canonical_path=None,
        route_state=RouteState.DISAPPEARED,
    )

    result = resolve_transport_configuration(
        broken, P.WAVESHARE_UART
    )
    assert result.status is S.UNUSABLE
    assert result.config is None


def test_aliases_do_not_change_hardware_resolution():
    d=device(0x1a86,0x55d3)
    assert resolve_transport_configuration(d,P.WAVESHARE_UART).config is DEFAULT_MAC3_USB_UART
