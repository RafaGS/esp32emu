from types import SimpleNamespace
from mac3_controller.controls import select_device
from mac3_controller.transports.discovery import discover_serial_devices
from mac3_controller.transports.configuration import ConnectionProfile as P


def dev(route, canonical=None, vid=0x1A86, pid=0x55D3):
    raw=SimpleNamespace(device=route,vid=vid,pid=pid,serial_number='s',manufacturer='m',product='p',description='d',interface='i',location='l',hwid='h')
    return discover_serial_devices(lambda:[raw],lambda _:canonical or route,lambda:(),lambda:())[0]

def test_single_compatible_preselected_and_acm_rotation_agnostic():
    d=dev('/dev/ttyACM0'); assert select_device([d],P.WAVESHARE_UART)==(d,'/dev/ttyACM0')
    d2=dev('/dev/ttyACM1'); assert select_device([d2],P.WAVESHARE_UART)==(d2,'/dev/ttyACM1')

def test_previous_coherent_selection_preserved():
    old=dev('/alias','/node');now=dev('/alias','/node')
    assert select_device([now],P.WAVESHARE_UART,old,'/alias')==(now,'/alias')

def test_previous_disappeared_or_identity_changed_is_not_replaced():
    old=dev('/old');other=dev('/other')
    assert select_device([other],P.WAVESHARE_UART,old,'/old')==(None,None)
    changed=dev('/old',vid=0x303A,pid=0x1001)
    assert select_device([changed,other],P.WAVESHARE_UART,old,'/old')==(None,None)

def test_multiple_compatible_candidates_are_ambiguous():
    a=dev('/a');b=dev('/b')
    assert select_device([a,b],P.WAVESHARE_UART)==(None,None)

def test_unknown_conflict_and_unusable_not_preselected():
    unknown=dev('/u',vid=0x1234,pid=0x5678)
    conflict=dev('/c'); conflict=type(conflict)(conflict.metadata,conflict.observations,conflict.routes,conflict.canonical_path,conflict.route_state,conflict.hardware,('x',),conflict.identity_key)
    broken=dev('/b'); broken=type(broken)(broken.metadata,broken.observations,broken.routes,None,type(broken.route_state).DISAPPEARED,broken.hardware,(),broken.identity_key)
    assert select_device([unknown,conflict,broken],P.WAVESHARE_UART)==(None,None)
