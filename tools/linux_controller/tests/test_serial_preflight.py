from threading import get_ident
from unittest.mock import Mock, patch, call
import pytest
from mac3_controller.transports.serial import PySerialTransport
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import DEFAULT_MAC3_USB_UART, TransportState

class FakePort:
    def __init__(self, **kw):
        self.events=[]; self.is_open=False
        for k,v in kw.items(): setattr(self,k,v)
    def open(self): self.events.append(('open',get_ident())); self.is_open=True
    def read(self,n): self.events.append(('read',n)); return b''
    def write(self,b): self.events.append(('write',b)); return len(b)
    def poll(self): return b''
    def close(self): self.events.append(('close',)); self.is_open=False

def make_transport(preflight=None):
    box={}
    def factory(**kw): box['port']=FakePort(**kw); return box['port']
    with patch('mac3_controller.transports.serial.serial.Serial',factory):
        t=PySerialTransport('/dev/fake',DEFAULT_MAC3_USB_UART,preflight=preflight)
    return t,box['port']

def test_legacy_open_without_preflight():
    t,p=make_transport(); t.open()
    assert p.is_open and p.events[0][0]=='open' and len([e for e in p.events if e[0]=='read'])==1

def test_preflight_once_before_open_and_parameters_preconfigured():
    def check():
        assert not p.is_open
        assert p.events == []

        assert (
            p.baudrate,
            p.dtr,
            p.rts,
            p.exclusive,
            p.timeout,
            p.write_timeout,
        ) == (
            921600, False, False, True, 0.2, 2.0
        )

        p.events.append(("preflight", get_ident()))

    t, p = make_transport(check)
    t.open()

    assert p.events == [
        ("preflight", get_ident()),
        ("open", get_ident()),
        ("read", 65536),
    ]

    assert p.is_open
    t.close()
    assert not p.is_open


def test_preflight_failure_never_opens_reads_or_writes():
    def reject(): raise RuntimeError('identity changed')
    t,p=make_transport(reject)
    with pytest.raises(RuntimeError,match='identity changed'): t.open()
    assert p.events==[]
    t.close(); assert p.events==[('close',)]

def test_preflight_runs_once_per_open_attempt():
    cb=Mock();t,p=make_transport(cb);t.open();assert cb.call_count==1

def test_worker_runs_preflight_and_fault_closes_client():
    worker_ids=[]
    def check(): worker_ids.append(get_ident()); raise RuntimeError('reject')
    t,p=make_transport(check)
    client=SerialClient(t,DEFAULT_MAC3_USB_UART); client.start(); assert client.closed.wait(2)
    assert worker_ids and worker_ids[0]==client.thread.ident
    assert client.state is TransportState.ERROR
    assert not p.is_open and not any(e[0] in ('open','read','write') for e in p.events)
    assert p.events[-1]==('close',)
