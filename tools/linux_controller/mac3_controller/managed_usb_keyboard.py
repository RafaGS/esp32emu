"""Full linux_controller MainWindow, isolated native managed keyboard activation."""
import os,sys,time,traceback,tkinter as tk
from tkinter import ttk
from types import SimpleNamespace
from mac3_controller.core.client import SerialClient
from mac3_controller.core.models import TransportConfig,TransportState,OperationState
from mac3_controller.core.hid_protocol import HIDOperation,HIDMode,HIDToken
from mac3_controller.core.hid_keyboard import LOGICAL_USAGES
from mac3_controller.inputs import InputEngine,OrderedCloseState
from mac3_controller.profile import Mac3Profile
from mac3_controller.keyboard import KeyboardPanel
from mac3_controller.transports.usb_configuration import LibUSBConfig
from mac3_controller.transports.usb_discovery import discover_usb,select_usb
from mac3_controller.transports.usb_session import USBSession
from mac3_controller.transports.usb_transport import LibUSBTransport

# Validate an explicit profile-owned qualification policy. The legacy Mac3
# bench constants below remain unchanged for the original qualification mode.
def qualified_positions(profile):
    policy=getattr(profile,"managed_positions",None)
    if not callable(policy):
        raise ValueError("Perfil sin posiciones HID cualificadas")
    names=policy()
    if type(names) is not frozenset or any(
        type(name) is not str or name not in LOGICAL_USAGES
        or profile.modifiers.get(name,name) not in profile.keys for name in names
    ):
        raise ValueError("Posiciones HID no válidas para el perfil")
    return names

ALLOWED=qualified_positions(Mac3Profile())
USAGES={LOGICAL_USAGES[k] for k in ALLOWED}
def require(cond,reason):
    if not cond: raise RuntimeError(reason)

class Trace:
    def __init__(self,transport): self.transport=transport;self.token=None;self.stage=0
    def open(self): self.transport.open()
    def close(self): self.transport.close()
    def read(self,n):
        data=self.transport.read(n)
        if data: print('RX',repr(data),flush=True)
        return data
    def write(self,data):
        require(type(data) is bytes and data.endswith(b'\n') and data.count(b'\n')==1,'Non-atomic GUI wire command')
        fields=data.decode('ascii').strip().split()
        require(len(fields)>=2 and fields[0]=='H','Non-HID write blocked')
        op=fields[1]
        if self.stage<2:
            require(fields==['H',('?' if self.stage==0 else 'B')],'Unexpected negotiation')
        else:
            require(op in ('D','U','P','R','E'),'Unexpected HID operation')
            require(len(fields)==(4 if op in ('D','U') else 3),'Unexpected HID arguments')
            token=HIDToken.parse(fields[2])
            if self.token is None:self.token=token
            require(self.token==token,'Unexpected session rotation')
            if op in ('D','U'):require(int(fields[3],16) in USAGES,'Usage not in keyboard-only test allowlist')
        print('TX_TIME',time.monotonic_ns(),flush=True)
        print('TX',data.decode('ascii').strip(),flush=True)
        n=self.transport.write(data)
        require(type(n) is int and n==len(data),'Partial write: no retry')
        self.stage+=1
        return n

class Panel(KeyboardPanel):
    # This opt-in panel uses real down/up for ordinary keys. The existing
    # ordered ownership engine remains the sole owner of wire state.
    def allowed(self,name):
        return name in qualified_positions(self.profile) and super().allowed(name)

    _ONE_SHOT_MODIFIER_NAMES=Mac3Profile.managed_one_shot_modifiers  # compatibility alias only

    def _sticky_modifier_snapshot(self,producer,name):
        if name in self.profile.modifiers or name in self.profile.locks:
            return ()
        leases=producer.leases
        if producer.canonical(name) in leases:
            return ()  # No new logical key-down if another owner already holds it.
        versions=getattr(self,'_modifier_versions',{})
        return tuple((shift,versions.get(shift,0)) for shift in self.profile.managed_one_shot_modifiers
                     if shift in self.profile.modifiers and (shift,'sticky') in leases.get(producer.canonical(shift),()))

    def _consume_sticky_modifiers(self,producer,snapshot):
        engine=self.app.manager.inputs
        if not engine or producer is not engine.keyboard:
            return
        versions=getattr(self,'_modifier_versions',{})
        for shift,version in snapshot:
            if versions.get(shift,0)!=version:
                continue  # An explicit off/on action armed a newer one-shot.
            if (shift,'sticky') not in producer.leases.get(producer.canonical(shift),()):
                continue
            self.app.call(producer.release,shift,'sticky')
            if (shift,'sticky') not in producer.leases.get(producer.canonical(shift),()):
                print('PANEL_MODIFIER_ONESHOT_UP',shift,flush=True)
            self.paint(shift)

    def cancel_gestures(self):
        # MainWindow retires the producer on focus loss/disconnect.
        self._left_lease=None
        self._left_modifier_once=()
        self._right_modifier_once=()
        self._modifier_versions={}
        super().cancel_gestures()

    def press(self,event):
        if getattr(self,'_left_lease',None) is not None:
            return
        super().press(event)
        name=self.pressed
        if not name or name in self.profile.modifiers or name in self.profile.locks:
            return
        producer=self._pressed_keyboard
        snapshot=self._sticky_modifier_snapshot(producer,name)
        self.app.call(producer.hold,name,'panel-left')
        if (name,'panel-left') in producer.leases.get(producer.canonical(name),()):
            self._left_lease=(producer,name)
            self._left_modifier_once=snapshot
            print('PANEL_LEFT_DOWN',name,flush=True)
        else:
            self.pressed=self._pressed_keyboard=None

    def click(self,event):
        held=getattr(self,'_left_lease',None)
        if held is not None:
            self._left_lease=None
            snapshot=getattr(self,'_left_modifier_once',())
            self._left_modifier_once=()
            self.pressed=self._pressed_keyboard=None
            producer,name=held
            engine=self.app.manager.inputs
            # Release even if the pointer left the key. Never release a
            # lease through a newer focus/session producer.
            if engine and producer is engine.keyboard:
                had_owner=(name,'panel-left') in producer.leases.get(producer.canonical(name),())
                self.app.call(producer.release,name,'panel-left')
                print('PANEL_LEFT_UP',name,flush=True)
                if had_owner and (name,'panel-left') not in producer.leases.get(producer.canonical(name),()):
                    # Queue the ordinary UP before removing only sticky modifier owners.
                    self._consume_sticky_modifiers(producer,snapshot)
            self.paint(name)
            return
        # A physical latch is an explicit profile decision, not a generic
        # reinterpretation of HID Caps Lock.
        if self.pressed in self.profile.managed_latched_locks:
            name,self.pressed=self.pressed,None
            producer,self._pressed_keyboard=self._pressed_keyboard,None
            engine=self.app.manager.inputs
            if engine and producer is engine.keyboard and name==self.hit(event):
                self.app.call(producer.toggle,name)
                if self.profile.machine_id=='mac3' and name=='Caps':
                    print('PANEL_MAC3_CAPS_TOGGLE',flush=True)
                else:
                    print('PANEL_PROFILE_LOCK_TOGGLE',name,flush=True)
            self.paint(name)
            return
        # Only clicks on virtual one-shot modifiers change their versions.
        name=self.pressed
        producer=self._pressed_keyboard
        engine=self.app.manager.inputs
        valid=(name in self.profile.managed_one_shot_modifiers and engine and
               producer is engine.keyboard and name==self.hit(event))
        old=bool(valid and (name,'sticky') in producer.leases.get(producer.canonical(name),()))
        super().click(event)
        if valid:
            new=(name,'sticky') in producer.leases.get(producer.canonical(name),())
            if old!=new:
                versions=getattr(self,'_modifier_versions',{}).copy()
                versions[name]=versions.get(name,0)+1
                self._modifier_versions=versions

    def hold(self,event):
        # A right-button gesture is a real hold, not a sticky modifier.
        if self.held:
            return
        name=self.hit(event)
        engine=self.app.manager.inputs
        producer=engine.keyboard if engine and name else None
        snapshot=self._sticky_modifier_snapshot(producer,name) if producer else ()
        super().hold(event)
        if name and self.held==name and self._held_keyboard is producer:
            self._right_modifier_once=snapshot

    def release(self,event):
        name=self.held
        producer=self._held_keyboard
        snapshot=getattr(self,'_right_modifier_once',())
        self._right_modifier_once=()
        engine=self.app.manager.inputs
        valid=bool(name and engine and producer is engine.keyboard and
                   (name,'pad') in producer.leases.get(producer.canonical(name),()))
        super().release(event)
        if valid and (name,'pad') not in producer.leases.get(producer.canonical(name),()):
            self._consume_sticky_modifiers(producer,snapshot)

def ticket(c,op):
    t=c.submit_hid(op)
    require(t.done.wait(3.0) and t.result.state is OperationState.ACKNOWLEDGED,'HID operation failed: '+str(op))
    return t.hid_response

from mac3_controller import ui
from mac3_controller.connection import ConnectionManager
from mac3_controller.core.models import DeviceState

def require_qualification_serial():
    """Explicit local board restriction for physical qualification only."""
    serial = os.environ.get("LINUX_CONTROLLER_QUALIFICATION_SERIAL", "")
    if not serial or serial != serial.strip() or any(ord(ch) < 33 or ord(ch) > 126 for ch in serial):
        raise RuntimeError("Set LINUX_CONTROLLER_QUALIFICATION_SERIAL to the exact USB serial before qualification")
    return serial

class ManagedOnlyManager(ConnectionManager):
    def __init__(self):
        super().__init__();self.failed=False;self.completed=set();self.opened=0
    @property
    def connection_block_reason(self):
        return 'Prueba detenida: recuperación requerida' if self.failed else super().connection_block_reason
    def connect_device(self,*args,**kwargs):raise RuntimeError('Serial legacy disabled in this test')
    def connect(self,*args,**kwargs):raise RuntimeError('Legacy connection disabled in this test')
    def connect_usb_device(self,device,observer,*,usb_config=None):
        self._require_connection_slot()
        cfg=LibUSBConfig(read_timeout_s=.02)
        identity=device.instance.identity
        require(device.compatible and device.available and identity.vid==12346 and identity.pid==4097 and identity.serial==require_qualification_serial(),'Wrong or unavailable USB identity')
        require(select_usb(discover_usb(cfg),identity)==device,'Selected USB instance changed')
        def rediscover(config,**kwargs):
            now=discover_usb(config,**kwargs)
            require(select_usb(now,identity)==device,'USB instance changed')
            return now
        session=USBSession(identity,cfg,discover=rediscover)
        c=SerialClient(Trace(LibUSBTransport(session)),TransportConfig(baudrate=921600,dtr=False,rts=False,read_timeout_s=.02,inter_command_delay_s=.075),
                       self.generation+1,managed_hid=True,stream_boundary_confirmed=True,ordered_hid=True)
        c.bus.subscribe(observer)
        self.generation+=1;self.client=c;self.inputs=None;self._native_usb_session=session
        self.device=DeviceState.UNKNOWN
        c.start()
        try:
            require(c.ready.wait(8.0) and c.state is TransportState.CONNECTED,'Worker not connected')
            r=ticket(c,HIDOperation.CAPABILITIES);require(r.mode is HIDMode.MANAGED and r.version==1,'Not managed v1')
            r=ticket(c,HIDOperation.BEGIN);require(r.token is not None,'No token')
            self.inputs=InputEngine(c,self.profile,self.warnings,ordered_keyboard=True,managed_capture=False)
            self.opened+=1
            print('FULL_GUI_MANAGED_SESSION_OPENED generation='+str(self.generation),flush=True)
        except Exception:
            self.failed=True;c.stop();c.thread.join(8)
            raise
    def poll(self):
        super().poll()
        c=self.client
        if c and self.worker_finished and self.generation not in self.completed:
            clean=(self.inputs is not None and
                   self.inputs.ordered_close_state is OrderedCloseState.END_ACKNOWLEDGED
                   and c.ordered_end_acknowledged and c.transport_close_succeeded is True
                   and not c.error and not self.usb_cleanup_pending)
            self.completed.add(self.generation)
            self.failed |= not clean
            print('FULL_GUI_SESSION_CLOSED_CLEANLY='+str(clean)+' generation='+str(self.generation),flush=True)

class TestWindow(ui.MainWindow):
    @property
    def legacy_controls_enabled(self):return False
    @property
    def managed_capture_mode(self):return False
    @property
    def capture_controls_enabled(self):return False
    def __init__(self,root):
        super().__init__(root,demo=False,manager_factory=ManagedOnlyManager,keyboard_factory=Panel)
        self.profiles.configure(values=(ui.NATIVE_USB,))
        self.profiles.set(ui.NATIVE_USB)
        self.pad.unbind('<ButtonRelease-1>')
        self.refresh()
        root.title('linux_controller · USB gestionado · prueba completa de teclado')
        self.log('Prueba Caps enclavado Mac3 y tecla mantenida con botón IZQUIERDO. Help, F13-F15, ratón y captura pendientes.')
    def log(self,line):
        print('GUI_LOG',str(line),flush=True)
        super().log(line)

def run_full():
    # Keep production source unchanged: substitute only the injected connection
    # manager and panel class in this one Python process.
    root=tk.Tk()
    app=TestWindow(root)
    def callback_exception(typ,value,tb):
        traceback.print_exception(typ,value,tb)
        app.manager.failed=True
        app.manager.disconnect(closing=True)
    root.report_callback_exception=callback_exception
    print('FULL_CONTROLLER_GUI_OPENED',flush=True)
    try:root.mainloop()
    finally:
        m=app.manager
        if m.client and not m.worker_finished:
            m.client.stop();m.client.thread.join(8)
        m.poll()
    require(m.opened>=1,'No managed keyboard session tested')
    require(not m.failed and m.worker_finished and not m.usb_cleanup_pending and len(m.completed)==m.opened,'Full GUI closure incomplete')
    print('FULL_CONTROLLER_GUI_CLOSED_CLEANLY',flush=True)
if __name__=='__main__':
    try:run_full()
    except Exception as exc:
        print('FULL_GUI_TEST_FAILED='+repr(exc),file=sys.stderr)
        sys.exit(1)
