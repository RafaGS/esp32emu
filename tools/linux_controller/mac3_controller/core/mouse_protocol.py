"""EMUMOUSE/1 wire codec adapted from the qualified reference; no transport."""
from dataclasses import dataclass
from enum import Enum
import re
from .hid_protocol import HIDToken, MAX_LINE

MAX_SEQ=(1<<64)-1
MASK=0x07
DELTA=127

class ProtocolError(ValueError): pass
class Capability(Enum):
    ABSENT="ABSENT"
    OFF="OFF"
    AVAILABLE="AVAILABLE"
class Result(Enum):
    LOGICAL_ONLY="LOGICAL_ONLY"
    CALLBACK_RETURNED_UNCONFIRMED="CALLBACK_RETURNED_UNCONFIRMED"

def _line(wire):
    if type(wire) is not bytes or not wire.endswith(b"\n") or len(wire)>MAX_LINE+2:
        raise ProtocolError("invalid line framing")
    line=wire[:-1].removesuffix(b"\r")
    if not 1<=len(line)<=MAX_LINE or any(not 32<=v<=126 for v in line):
        raise ProtocolError("invalid line bytes")
    return line.decode("ascii")

def _token(text):
    if not re.fullmatch(r"[0-9A-F]{32}",text):
        raise ProtocolError("noncanonical token")
    try: return HIDToken.parse(text)
    except ValueError as exc: raise ProtocolError("invalid token") from exc

def _seq(text):
    if not re.fullmatch(r"[0-9A-F]{16}",text) or int(text,16)==0:
        raise ProtocolError("invalid sequence")
    return int(text,16)

def _delta(text):
    if not re.fullmatch(r"(?:0|-?[1-9][0-9]{0,2})",text):
        raise ProtocolError("noncanonical delta")
    v=int(text)
    if not -DELTA<=v<=DELTA: raise ProtocolError("delta out of range")
    return v

def _mask(text):
    if not re.fullmatch(r"0[0-7]",text):
        raise ProtocolError("invalid mask")
    return int(text,16)

def _check_token(token):
    if type(token) is not HIDToken: raise ProtocolError("token required")

def _check_report(seq,dx,dy,mask):
    if type(seq) is not int or not 1<=seq<=MAX_SEQ: raise ProtocolError("sequence out of range")
    if any(type(n) is not int or not -DELTA<=n<=DELTA for n in (dx,dy)):
        raise ProtocolError("delta out of range")
    if type(mask) is not int or not 0<=mask<=MASK: raise ProtocolError("mask out of range")

@dataclass(frozen=True)
class Report:
    token: HIDToken
    seq: int
    dx: int
    dy: int
    mask: int

@dataclass(frozen=True)
class Ack:
    token: HIDToken
    seq: int
    mask: int
    result: Result

def probe(): return b"H X\n"

def parse_probe(wire):
    line=_line(wire)
    if line=="EMUHID ERROR INVALID": return Capability.ABSENT
    if line=="EMUMOUSE VERSION 1 OFF": return Capability.OFF
    if line=="EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED": return Capability.AVAILABLE
    raise ProtocolError("unrecognized extension capability")

def activate(token):
    _check_token(token)
    return f"H A {token.wire}\n".encode()

def parse_activate(wire, expected):
    _check_token(expected)
    fields=_line(wire).split(" ")
    if len(fields)!=3 or fields[:2]!=["EMUMOUSE","ACTIVE"] or _token(fields[2])!=expected:
        raise ProtocolError("activation response mismatch")
    return expected

def encode_report(token,seq,dx,dy,mask):
    _check_token(token);_check_report(seq,dx,dy,mask)
    return f"H M {token.wire} {seq:016X} {dx} {dy} {mask:02X}\n".encode()

def parse_report(wire):
    fields=_line(wire).split(" ")
    if len(fields)!=7 or fields[:2]!=["H","M"]: raise ProtocolError("invalid report")
    return Report(_token(fields[2]),_seq(fields[3]),_delta(fields[4]),_delta(fields[5]),_mask(fields[6]))

def encode_ack(report,result):
    if type(report) is not Report or type(result) is not Result:
        raise ProtocolError("invalid ack")
    _check_token(report.token);_check_report(report.seq,report.dx,report.dy,report.mask)
    return f"EMUMOUSE OK {report.token.wire} {report.seq:016X} {report.mask:02X} {result.value}\n".encode()

def parse_ack(wire,expected):
    if type(expected) is not Report: raise ProtocolError("outstanding report needed")
    fields=_line(wire).split(" ")
    if len(fields)!=6 or fields[:2]!=["EMUMOUSE","OK"]: raise ProtocolError("unexpected reply")
    try: result=Result(fields[5])
    except ValueError as exc: raise ProtocolError("invalid effect classification") from exc
    ack=Ack(_token(fields[2]),_seq(fields[3]),_mask(fields[4]),result)
    if (ack.token,ack.seq,ack.mask)!=(expected.token,expected.seq,expected.mask):
        raise ProtocolError("response correlation mismatch")
    return ack
