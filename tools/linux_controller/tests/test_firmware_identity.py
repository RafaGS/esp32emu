import pytest
from mac3_controller.core.firmware_identity import (
    FirmwareIdentity,IdentityProtocolError,query,parse_reply,require_project,
    require_boot,MAX_UINT64,MAX_REPLY,
)
from mac3_controller.core.hid_protocol import HIDToken

NONCE=0xABC123
BOOT=0xFED456
PROJECT='esp32mac3'
def reply(nonce=NONCE,boot=BOOT,project=PROJECT):
    return f"EMUID 1 {nonce:016X} {boot:016X} {project}\n".encode()

@pytest.mark.parametrize('nonce',[1,NONCE,MAX_UINT64])
def test_query_canonical(nonce):
    assert query(nonce)==f"H I {nonce:016X}\n".encode()

@pytest.mark.parametrize('nonce',[0,-1,MAX_UINT64+1,True,None,'1',1.0])
def test_invalid_nonce(nonce):
    with pytest.raises(IdentityProtocolError):query(nonce)
    with pytest.raises(IdentityProtocolError):parse_reply(reply(),nonce)

def test_exact_reply_and_boot():
    ident=parse_reply(reply(),NONCE)
    assert ident==FirmwareIdentity(NONCE,BOOT,PROJECT)
    require_project(ident,PROJECT)
    require_boot(ident,HIDToken(BOOT,1))

@pytest.mark.parametrize('wire',[
    b'',reply()[:-1],reply()+reply(),b'log\n'+reply(),
    reply().replace(b'EMUID 1',b'EMUID 2'),reply().replace(b'EMUID',b'EMUINFO'),
    reply().replace(b'ABC',b'abc'),reply().replace(b'FED',b'fed'),
    reply(0),reply(boot=0),reply(project='Mac'),reply(project='esp32 mac3'),
    reply(project='esp32mac3.'),reply(project='x'*32),
    reply().replace(b' 000',b'  000',1),reply().replace(b'\n',b'\r\n'),
    reply().replace(b'\n',b' \n'),reply().replace(b'\n',b'\x00\n'),
    bytearray(reply()),reply().decode(),
])
def test_reject_invalid_wire(wire):
    with pytest.raises(IdentityProtocolError):parse_reply(wire,NONCE)

@pytest.mark.parametrize('nonce',[NONCE+1,1,MAX_UINT64])
def test_reject_stale_nonce(nonce):
    with pytest.raises(IdentityProtocolError):parse_reply(reply(nonce),NONCE)

@pytest.mark.parametrize('project',['esp32ami','esp32pcw','esp32mac3_test'])
def test_project_mismatch(project):
    ident=parse_reply(reply(project=project),NONCE)
    with pytest.raises(IdentityProtocolError):require_project(ident,PROJECT)

def test_boot_mismatch_even_same_project():
    ident=parse_reply(reply(),NONCE)
    with pytest.raises(IdentityProtocolError):require_boot(ident,HIDToken(BOOT+1,1))

def test_maximum_frame_size():
    wire=reply(nonce=MAX_UINT64,boot=MAX_UINT64,project='x'*31)
    assert len(wire)==MAX_REPLY
    assert parse_reply(wire,MAX_UINT64).boot_id==MAX_UINT64

@pytest.mark.parametrize('project',['','Mac','x'*32,None,True])
def test_bad_expected_project(project):
    ident=parse_reply(reply(),NONCE)
    with pytest.raises(IdentityProtocolError):require_project(ident,project)

def test_strict_argument_types():
    ident=parse_reply(reply(),NONCE)
    with pytest.raises(IdentityProtocolError):require_project(None,PROJECT)
    with pytest.raises(IdentityProtocolError):require_boot(ident,'token')
    with pytest.raises(IdentityProtocolError):require_boot(None,HIDToken(BOOT,1))

@pytest.mark.parametrize('args',[(0,BOOT,PROJECT),(NONCE,0,PROJECT),(NONCE,BOOT,'Mac')])
def test_direct_construction_validated(args):
    with pytest.raises(IdentityProtocolError):FirmwareIdentity(*args)
