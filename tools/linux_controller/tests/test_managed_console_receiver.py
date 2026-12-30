import base64
import pytest

from mac3_controller.core.hid_receiver import HIDReceiveError
from mac3_controller.core.managed_console_receiver import (
    CommonQuery as Q, ManagedConsoleFramer as F, InfoReply,
    ScreenReply, RemoteCaptureError,
)

INFO = b"EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 100\n"
LOG = b"I (100) emu: running\n"

def capture(w, h, repeat=1):
    raw = bytes(i % 256 for i in range(w*h*2))
    chunks = []
    stride = w*2*12
    for start in range(0,len(raw),stride):
        group = raw[start:start+stride]
        chunks.extend(base64.b64encode(group[i:i+96])+b"\n"
                      for i in range(0,len(group),96))
    wire = f"\nEMUSCREEN {w} {h} {repeat}\n".encode()+b"".join(chunks)+b"EMUSCREEN END\n"
    return wire, raw

def receive(query, wire, size=4096):
    f = F(query)
    for i in range(0,len(wire),size):
        f.feed(wire[i:i+size])
    assert f.ready
    return f.finish()

@pytest.mark.parametrize("size",[1,2,7,128,4096])
def test_info_fragmentation(size):
    assert receive(Q.INFO, LOG+INFO+LOG,size) == InfoReply("Mac","running",640,480,60,139,"frames 100")

def test_info_setup():
    assert receive(Q.INFO,b"EMUINFO Other setup mode 0x0 0 Hz signature 00000000 \r\n").state=="setup"

@pytest.mark.parametrize("w,h,repeat,size",[
    (1,1,1,1),(3,13,1,7),(5,25,2,128),(640,480,1,4096),(800,1280,1,4096),
])
def test_capture_firmware_chunk_boundaries(w,h,repeat,size):
    wire,raw=capture(w,h,repeat)
    assert receive(Q.MACHINE_SCREEN,LOG+wire+LOG,size)==ScreenReply(w,h,repeat,raw)

@pytest.mark.parametrize("line",[
    b"EMUSCREEN ERROR",b"EMUSCREEN ERROR no LCD",
    b"EMUSCREEN ERROR invalid geometry",b"EMUSCREEN ERROR presenter busy",
    b"EMUERROR machine not running",
])
def test_remote_error(line):
    assert receive(Q.MACHINE_SCREEN,line+b"\n")==RemoteCaptureError(line.decode())

@pytest.mark.parametrize("query,wire",[
    (Q.INFO,b"EMUHID OK\n"),(Q.INFO,INFO+INFO),
    (Q.INFO,INFO+b"EMUSCREEN END\n"),(Q.INFO,INFO+b"x"),
    (Q.INFO,b"EMUERROR command blocked\n"),(Q.INFO,b"EMUINFO Mac bogus mode 1x1 1 Hz signature 00000000 \n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 0 1 1\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 2049 1 1\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1025 2\n"),
    (Q.LCD_SCREEN,b"EMUSCREEN 1 1 2\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nEMUSCREEN END\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nAAA!\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nAAB=\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nAAAA\n"),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\n"+LOG),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nAAE=\nAAE=\n"),
    (Q.MACHINE_SCREEN,capture(1,1)[0]+b"EMUHID OK\n"),
    (Q.MACHINE_SCREEN,capture(1,1)[0]+capture(1,1)[0]),
    (Q.MACHINE_SCREEN,capture(1,1)[0][:-1]),
    (Q.MACHINE_SCREEN,b"EMUSCREEN 1 1 1\nEMUSCREEN ERROR\n"),
])
def test_stream_faults(query,wire):
    f=F(query)
    with pytest.raises(HIDReceiveError):
        f.feed(wire)
        f.finish()
    assert not f.ready
    with pytest.raises(HIDReceiveError):
        f.feed(b"")

def test_partial_trailing_log_completed():
    f=F(Q.INFO)
    f.feed(INFO+LOG[:-1])
    assert not f.ready
    f.feed(b"\n")
    assert f.finish().machine=="Mac"

def test_lcd_success():
    wire,raw=capture(2,3)
    assert receive(Q.LCD_SCREEN,wire)==ScreenReply(2,3,1,raw)

def test_reject_raw_command():
    with pytest.raises(ValueError):
        F(b"r")

def test_diagnostic_budget():
    f=F(Q.INFO)
    with pytest.raises(HIDReceiveError):
        for _ in range(4000):
            f.feed(LOG)

def test_line_bound():
    f=F(Q.INFO)
    with pytest.raises(HIDReceiveError):
        f.feed(b"x"*4096)

def test_invalid_read():
    f=F(Q.INFO)
    with pytest.raises(HIDReceiveError):
        f.feed(bytearray(INFO))

def test_finish_once():
    f=F(Q.INFO)
    f.feed(INFO)
    assert f.finish().machine=="Mac"
    with pytest.raises(HIDReceiveError):
        f.finish()
