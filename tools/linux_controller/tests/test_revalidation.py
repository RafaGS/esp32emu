from types import SimpleNamespace
import pytest
from mac3_controller.transports.discovery import discover_serial_devices, HardwareClass, RouteState
from mac3_controller.transports.revalidation import revalidate_device, RevalidationStatus


def snap(route='/dev/ttyACM0', canonical='/dev/ttyACM0', vid=0x1A86, pid=0x55D3, serial='S1', conflict=False):
    raw=SimpleNamespace(device=route,vid=vid,pid=pid,serial_number=serial,manufacturer='M',product='P',description='d',interface='i',location='l',hwid='h')
    d=discover_serial_devices(lambda:[raw],lambda _:canonical,lambda:(),lambda:())[0]
    if conflict:
        raw2=SimpleNamespace(**{**raw.__dict__,'device':route+'-alias','vid':0x303A,'pid':0x1001})
        return discover_serial_devices(lambda:[raw,raw2],lambda _:canonical,lambda:(),lambda:())[0]
    return d

def check(old,new,route='/dev/ttyACM0'):
    return revalidate_device(old,route,new)

def test_coherent_observable_identity():
    old=snap();r=check(old,[snap()]);assert r.status is RevalidationStatus.COHERENT and r.current_device is not None

def test_selected_route_disappeared_even_with_other_candidate():
    assert check(snap(),[snap('/dev/ttyACM1')]).reason=='selected route disappeared'

def test_canonical_changed_or_alias_redirected():
    old=snap(route='/alias');new=snap(route='/alias',canonical='/other')
    assert check(old,[new],'/alias').reason=='canonical route changed'

def test_vid_or_pid_changed():
    old=snap();assert not check(old,[snap(vid=0x303A)]).coherent;assert not check(old,[snap(pid=0x1001)]).coherent

@pytest.mark.parametrize('serial',["S2",None])
def test_known_serial_changed_or_lost(serial):
    assert not check(snap(),[snap(serial=serial)]).coherent

def test_new_conflict_rejected():
    assert check(snap(),[snap(conflict=True)]).status is RevalidationStatus.REJECTED

def test_multiple_candidates_for_selected_route_rejected():
    a=snap();b=snap(canonical='/other')
    assert check(a,[a,b]).reason=='selected route is ambiguous'

def test_other_compatible_device_never_substituted():
    old=snap();other=snap('/dev/ttyACM1')
    result=check(old,[other])
    assert result.current_device is None and not result.coherent
