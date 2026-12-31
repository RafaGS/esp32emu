"""Single GUI capture producer for the opt-in combined worker.
No transport access, threads, guest-specific key mapping or X11 dependency.
"""
from collections import deque
from .core.models import OperationState as S
from .core import mouse_protocol as mp
from .core.hid_protocol import HIDToken
from .core.firmware_identity import PROJECT, query as identity_query, require_project
from .core.identity_receiver import IdentityResponseFramer

MOTION_LIMIT=508
LOCAL_SEGMENTS=16
IN_FLIGHT=2

class CaptureRetired(RuntimeError):
    pass

class MouseProducer:
    def __init__(self,engine,is_current):
        self.engine=engine
        self.client=engine.client
        self.is_current=is_current
        self.epoch=engine.keyboard.epoch
        self.mask=0
        self.segments=deque()
        self.pending=deque()
        self.retired=False
        self.clipped=0
        if not self.enabled:raise CaptureRetired("Ratón HID no disponible")

    @property
    def mouse(self):
        # RelativePointer consumes the small engine/mouse interface.
        return self

    @property
    def enabled(self):
        if (self.retired or not self.is_current() or not self.engine.enabled
                or getattr(self.client,'managed_mouse_enabled',False) is not True):
            return False
        accepting,_,_,_,epoch=self.client.mouse_snapshot()
        return accepting and epoch==self.epoch and self.engine.keyboard.epoch==self.epoch

    def _check(self):
        if not self.enabled:raise CaptureRetired("Captura HID retirada")

    def move(self,dx,dy):
        self._check()
        if type(dx) is not int or type(dy) is not int:raise ValueError("Delta no entero")
        if not (dx or dy):return
        if self.segments and not self.segments[-1][3]:
            x,y,mask,_=self.segments.pop()
            assert mask==self.mask
            dx+=x;dy+=y
        elif len(self.segments)>=LOCAL_SEGMENTS:
            raise CaptureRetired("Cola local de ratón saturada")
        x=max(-MOTION_LIMIT,min(MOTION_LIMIT,dx))
        y=max(-MOTION_LIMIT,min(MOTION_LIMIT,dy))
        self.clipped+=abs(x-dx)+abs(y-dy)
        if x or y:self.segments.append((x,y,self.mask,False))

    def button(self,pressed):
        self._check()
        if type(pressed) is not bool:raise ValueError("Botón inválido")
        mask=int(pressed)
        if mask==self.mask:return
        if len(self.segments)>=LOCAL_SEGMENTS:
            raise CaptureRetired("Cola local de botones saturada")
        self.segments.append((0,0,mask,True))
        self.mask=mask

    def pump(self):
        self._check()
        while self.pending and self.pending[0].done.is_set():
            t=self.pending.popleft()
            if t.result.state is not S.ACKNOWLEDGED:
                raise CaptureRetired("Informe USB no confirmado: "+str(t.result.detail))
        while self.segments and len(self.pending)<IN_FLIGHT:
            x,y,mask,edge=self.segments[0]
            dx=max(-mp.DELTA,min(mp.DELTA,x))
            dy=max(-mp.DELTA,min(mp.DELTA,y))
            t=self.client.submit_mouse(dx,dy,mask,epoch=self.epoch)
            if t.result.state is S.REJECTED:
                raise CaptureRetired("Admisión USB rechazada: "+str(t.result.detail))
            self.pending.append(t)
            self.segments.popleft()
            if x!=dx or y!=dy:self.segments.appendleft((x-dx,y-dy,mask,edge))

    def retire(self,*,resume):
        if self.retired:return
        # The existing barrier revokes unsent worker reports, waits for the
        # admitted report and drains projected remote mouse and keyboard state.
        current=self.enabled
        self.retired=True
        self.segments.clear()
        self.pending.clear()
        self.mask=0
        if current:
            self.engine.focus(False)
            if resume:self.engine.focus(True)

class CombinedTrace:
    """Bench wire allowlist; one transport instance and one shared token."""
    def __init__(self,transport,usages,emit=print,*,allow_capture=False,
                 allow_prebegin_info=False, expected_firmware_project=None, automatic_generation=None):
        if expected_firmware_project is not None:
            if (type(expected_firmware_project) is not str
                    or PROJECT.fullmatch(expected_firmware_project) is None):
                raise ValueError("Invalid expected firmware project")
            if allow_prebegin_info:
                raise ValueError("Identity and pre-BEGIN INFO are mutually exclusive")
        if automatic_generation is not None:
            if type(automatic_generation) is not int or automatic_generation<0:
                raise ValueError("Invalid automatic generation")
            if expected_firmware_project is not None or allow_prebegin_info or usages:
                raise ValueError("Automatic trace requires empty initial usages and exclusive identity mode")
        self._automatic_generation=automatic_generation
        self._profile_binding=None
        self._identity_required=expected_firmware_project is not None or automatic_generation is not None
        self._expected_firmware_project=expected_firmware_project
        self._identity_framer=None
        self._identity_reply=None
        self._identity_uncertain=False
        self._identity_sent=False
        self._identity_bytes=0
        if type(allow_prebegin_info) is not bool:
            raise TypeError("allow_prebegin_info must be bool")
        self.allow_prebegin_info=allow_prebegin_info
        self.prebegin_info_sent=False
        self.prebegin_info_bytes=0
        self.prebegin_info_uncertain=False
        self.transport=transport;self.usages=frozenset(usages);self.emit=emit
        self.stage=0;self.token=None;self.seq=0;self.mask=0
        self.allow_capture=allow_capture is True
        self.phase="negotiating"
        self.common_bytes=0
    def open(self):self.transport.open()
    def close(self):self.transport.close()
    @property
    def automatic_generation(self):
        return self._automatic_generation

    def bind_profile(self,binding):
        # Called by the owning worker, after both independent framers have
        # accepted the same response and cancellation has been checked.
        # No I/O, no factory, no callback. A binding is never replaced.
        from .profile_admission import ResolvedProfile
        from .core.hid_protocol import valid_usage
        if (self._automatic_generation is None or self.stage!=2
                or self._identity_uncertain or not self._identity_sent
                or self._identity_reply is None or self._profile_binding is not None
                or type(binding) is not ResolvedProfile
                or binding.generation!=self._automatic_generation
                or binding.identity!=self._identity_reply
                or binding.entry.firmware_project!=self._identity_reply.project
                or binding.profile.machine_id!=binding.entry.machine_id
                or type(binding.usages) is not frozenset or not binding.usages
                or any(type(u) is not int or not valid_usage(u) for u in binding.usages)):
            raise ValueError("Invalid automatic profile binding")
        self._profile_binding=binding
        self.usages=binding.usages

    def read(self,n):
        if self._identity_uncertain:
            raise RuntimeError("Identity stream uncertain")
        pending=(self._identity_sent and self._identity_reply is None
                 and self.stage==2)
        try:
            data=self.transport.read(n)
            if pending:
                self._identity_framer.feed(data)
                self._identity_bytes+=len(data)
                if not data and self._identity_framer.ready:
                    reply=self._identity_framer.finish()
                    if self._automatic_generation is None:
                        require_project(reply,self._expected_firmware_project)
                    self._identity_reply=reply
                    self.emit("IDENTITY_WIRE_BYTES="+str(self._identity_bytes))
        except BaseException:
            if self._identity_required:
                self._identity_uncertain=True
            raise
        if data:
            if self.allow_prebegin_info and self.stage==2 and self.prebegin_info_sent:
                self.prebegin_info_bytes+=len(data)
            elif self.allow_capture and self.phase=="query_sent":
                self.common_bytes+=len(data)
            else:
                self.emit('RX '+repr(data))
        return data
    def write(self,data):
        if type(data) is not bytes or not data.endswith(b'\n') or data.count(b'\n')!=1:
            raise RuntimeError("Informe no atómico")
        fields=data.decode('ascii').strip().split()
        transition=None
        if self._identity_uncertain:
            raise RuntimeError("Identity stream uncertain")
        if self._identity_required and self.stage==2:
            if not self._identity_sent:
                # The worker generated the nonce. Accept only the exact
                # canonical query; the trace never generates its own nonce.
                if len(fields)!=3 or fields[:2]!=['H','I']:
                    raise RuntimeError("Identity required before BEGIN")
                try:
                    nonce=int(fields[2],16)
                    canonical=identity_query(nonce)
                except ValueError as exc:
                    raise RuntimeError("Invalid identity query") from exc
                if data!=canonical:
                    raise RuntimeError("Noncanonical identity query")
                self._identity_framer=IdentityResponseFramer(nonce)
                self._identity_uncertain=True
                self.emit('TX '+data.decode('ascii').strip())
                n=self.transport.write(data)
                if type(n) is not int or n!=len(data):
                    raise RuntimeError("Partial identity write, no retry")
                self._identity_sent=True
                self._identity_uncertain=False
                return n
            if data!=b'H B\n' or self._identity_reply is None:
                raise RuntimeError("Verified identity required before BEGIN")
            if self._automatic_generation is not None and self._profile_binding is None:
                raise RuntimeError("Resolved profile binding required before BEGIN")
        if self.prebegin_info_uncertain:
            raise RuntimeError("Pre-BEGIN INFO stream uncertain")
        if self.allow_prebegin_info and self.stage==2 and self.phase=="negotiating":
            if not self.prebegin_info_sent:
                if data!=b'i\n':
                    raise RuntimeError("INFO requerido antes de BEGIN")
                # INFO is one additional order, not an advancement of the
                # existing H ? / mouse probe / BEGIN / activation state machine.
                # Mark uncertainty before I/O, so a failed write is terminal.
                self.prebegin_info_uncertain=True
                self.emit("TX i")
                n=self.transport.write(data)
                if type(n) is not int or n!=len(data):
                    raise RuntimeError("Escritura INFO parcial, sin reintento")
                self.prebegin_info_sent=True
                self.prebegin_info_uncertain=False
                return n
            if data!=b'H B\n':
                raise RuntimeError("Solo BEGIN permitido tras INFO")
            # This counter is diagnostic, not validation of the reply.
            # The SerialClient worker owns framing and any admission checks.
            self.emit("PREBEGIN_INFO_WIRE_BYTES="+str(self.prebegin_info_bytes))
        if self.allow_capture and self.phase=="ended":
            if data not in (b'i\n',b's\n',b'L\n'):
                raise RuntimeError("Solo consulta común explícita tras END")
            transition="query_sent"
            self.common_bytes=0
        elif self.allow_capture and self.phase=="query_sent":
            if data!=b'H B\n':raise RuntimeError("BEGIN requerido tras consulta")
            self.emit("COMMON_WIRE_BYTES="+str(self.common_bytes))
            transition="replacement_begin"
        elif self.allow_capture and self.phase=="replacement_begin":
            if len(fields)!=3 or fields[:2]!=['H','A']:
                raise RuntimeError("Reactivación de ratón requerida")
            token=HIDToken.parse(fields[2])
            if (data!=mp.activate(token) or token.boot_id!=self.token.boot_id
                    or token.session_id<=self.token.session_id):
                raise RuntimeError("Token de reemplazo no válido")
            if (self._identity_required
                    and (self._identity_reply is None
                         or token.boot_id!=self._identity_reply.boot_id)):
                self._identity_uncertain=True
                raise RuntimeError("Replacement boot does not match identity")
            self.token=token;self.seq=0;self.mask=0
            transition="active"
        elif self.stage<3:
            expected=[b'H ?\n',mp.probe(),b'H B\n'][self.stage]
            if data!=expected:raise RuntimeError("Negociación combinada fuera de orden")
        elif self.stage==3:
            if len(fields)!=3 or fields[:2]!=['H','A']:raise RuntimeError("Activación de ratón requerida")
            token=HIDToken.parse(fields[2])
            if data!=mp.activate(token):raise RuntimeError("Activación no canónica")
            if (self._identity_required
                    and (self._identity_reply is None
                         or token.boot_id!=self._identity_reply.boot_id)):
                self._identity_uncertain=True
                raise RuntimeError("Activation boot does not match identity")
            self.token=token
            transition="active"
        else:
            if len(fields)<3 or fields[0]!='H' or HIDToken.parse(fields[2])!=self.token:
                raise RuntimeError("Token combinado inesperado")
            op=fields[1]
            if op=='M':
                r=mp.parse_report(data)
                if r.seq!=self.seq+1 or r.mask not in (0,1):
                    raise RuntimeError("Informe fuera de la política primaria")
                self.seq=r.seq;self.mask=r.mask
            elif op in ('D','U'):
                usages=self.usages if self._automatic_generation is None else self._profile_binding.usages
                if len(fields)!=4 or int(fields[3],16) not in usages:
                    raise RuntimeError("Uso de teclado no cualificado")
            elif op in ('P','E'):
                if len(fields)!=3 or (op=='E' and self.mask):
                    raise RuntimeError("Fin de sesión con botón proyectado activo")
                if op=='E' and self.allow_capture:transition="ended"
            else:raise RuntimeError("Operación no cualificada")
        if self._identity_required:
            self._identity_uncertain=True
        self.emit('TX '+data.decode('ascii').strip())
        n=self.transport.write(data)
        if type(n) is not int or n!=len(data):
            raise RuntimeError("Escritura parcial, sin reintento")
        self._identity_uncertain=False
        self.stage+=1
        if transition is not None:self.phase=transition
        return n
