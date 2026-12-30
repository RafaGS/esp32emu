from types import SimpleNamespace
from threading import Event, get_ident
from unittest.mock import patch
import pytest
from mac3_controller.connection import ConnectionManager
from mac3_controller.transports.discovery import discover_serial_devices
from mac3_controller.transports.configuration import ConnectionProfile as P
from mac3_controller.core.models import TransportState

class Port:
    def __init__(self,**kw): self.__dict__.update(kw); self.events=[]; self.is_open=False
    def open(self): self.events.append(('open',get_ident())); self.is_open=True
    def read(self,n): self.events.append(('read',n)); return b''
    def poll(self): return b''
    def close(self): self.events.append(('close',)); self.is_open=False
    def write(self,b): self.events.append(('write',b)); return len(b)

def found(route='/dev/fake', canonical='/canonical', vid=0x1a86,pid=0x55d3):
    x=SimpleNamespace(device=route,vid=vid,pid=pid,serial_number='S',manufacturer='M',product='P',description='d',interface='i',location='l',hwid='h')
    return discover_serial_devices(lambda:[x],lambda _:canonical,lambda:(),lambda:())[0]

def setup_manager():
    m=ConnectionManager(); m.discover_devices=lambda:(found(),); return m

def test_connect_device_success_revalidates_in_worker():
    m = setup_manager()
    box = {}
    timeline = []
    polled = Event()
    caller_id = get_ident()

    def discover():
        timeline.append(("discover", get_ident()))
        return (found(),)

    m.discover_devices = discover

    def factory(**kw):
        port = Port(**kw)
        original_open = port.open

        def open_port():
            timeline.append(("open", get_ident()))
            original_open()

        port.open = open_port
        box["port"] = port
        return port

    def fake_select(readers, writers, errors, timeout):
        assert readers == [box["port"]]
        timeline.append(("poll", get_ident()))
        polled.set()
        return [], [], []

    with patch(
        "mac3_controller.transports.serial.serial.Serial",
        factory,
    ), patch("select.select", fake_select):
        m.connect_device(
            found(),
            P.WAVESHARE_UART,
            lambda event: None,
            selected_route="/dev/fake",
        )

        client = m.client

        try:
            assert client.ready.wait(2)
            assert polled.wait(2)
            assert client.state is TransportState.CONNECTED
            assert client.error is None
            assert not client.closed.is_set()
            assert box["port"].is_open

            worker_id = client.thread.ident
            assert worker_id != caller_id

            assert timeline[:3] == [
                ("discover", worker_id),
                ("open", worker_id),
                ("poll", worker_id),
            ]

            assert box["port"].baudrate == 921600
            assert box["port"].dtr is False
            assert box["port"].rts is False

        finally:
            client.stop()
            assert client.closed.wait(2)

        assert client.state is TransportState.DISCONNECTED
        assert client.error is None
        assert not box["port"].is_open

    assert box["port"].events[-1] == ("close",)
    assert m.generation == 1


def test_initial_rejection_does_not_create_session():
    m=setup_manager()
    with pytest.raises(ValueError): m.connect_device(found(),P.USB_SERIAL_JTAG,lambda e:None,selected_route='/dev/fake')
    assert m.client is None and m.generation==0

def test_preflight_failure_never_opens_and_worker_closes():
    m=setup_manager(); m.discover_devices=lambda:()
    box={}
    def factory(**kw): box['port']=Port(**kw); return box['port']
    with patch('mac3_controller.transports.serial.serial.Serial',factory):
        m.connect_device(found(),P.WAVESHARE_UART,lambda e:None,selected_route='/dev/fake')
        assert m.client.closed.wait(2)
    assert m.client.state is TransportState.ERROR
    assert ('open',get_ident()) not in box['port'].events
    assert box['port'].events==[('close',)]
