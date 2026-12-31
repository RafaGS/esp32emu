"""Opt-in combined USB bench window for the qualified controller and firmware."""
import sys,traceback,tkinter as tk
from . import ui
from .managed_usb_keyboard import ManagedOnlyManager,Panel,USAGES,require,ticket,qualified_positions,require_qualification_serial
from .profile_registry import DEFAULT_REGISTRY
from .profile_admission import ProfileAdmission, ResolvedProfile
from .session_profile_view import SessionProfileView
from .core.firmware_identity import require_project,require_boot
from .core.hid_keyboard import LOGICAL_USAGES
from .managed_mouse_input import MouseProducer,CombinedTrace,CaptureRetired
from .core.client import SerialClient
from .core.models import TransportConfig,TransportState,DeviceState,OperationState
from .core.hid_protocol import HIDOperation,HIDMode
from .inputs import InputEngine
from .pointer import RelativePointer
from .transports.usb_configuration import LibUSBConfig
from .transports.usb_discovery import discover_usb,select_usb
from .transports.usb_session import USBSession
from .transports.usb_transport import LibUSBTransport

def log_wire(line):
    print(line,flush=True)

class CombinedManager(ManagedOnlyManager):
    qualification_serial=None
    require_firmware_identity=False
    automatic_profile=False
    _published_profile_view=None

    @property
    def active_profile_view(self):
        # A placeholder or the last profile is not evidence of an active
        # automatic session. Retire a stale publication permanently.
        view=self._published_profile_view
        if view is not None and not view.current(self):
            self._published_profile_view=None
            return None
        return view

    def connect_usb_device(self,device,observer,*,usb_config=None):
        self._require_connection_slot()
        selected_profile=self.profile
        # Called only after the connection-slot check. Do not revoke a live
        # session merely because a redundant connect was rejected.
        self._published_profile_view=None
        expected=None
        admission=None
        usages=USAGES
        generation=self.generation+1
        if self.automatic_profile:
            require(self.require_firmware_identity,'La selección automática requiere identidad')
            # No guest input policy is selected from the current UI placeholder.
            # The worker resolves once from the parsed firmware identity.
            admission=ProfileAdmission(DEFAULT_REGISTRY,
                lambda profile:frozenset(LOGICAL_USAGES[k] for k in qualified_positions(profile)))
            usages=()
        elif self.require_firmware_identity:
            expected=DEFAULT_REGISTRY.expected_firmware_project(selected_profile)
            require(selected_profile.capabilities.mouse_relative,'Perfil sin ratón relativo')
            usages={LOGICAL_USAGES[k] for k in qualified_positions(selected_profile)}
            require(bool(usages),'Perfil sin posiciones de teclado cualificadas')
        cfg=LibUSBConfig(read_timeout_s=.02)
        identity=device.instance.identity
        qualification_serial=self.qualification_serial
        require(device.compatible and device.available and identity.vid==12346
                and identity.pid==4097 and isinstance(identity.serial,str)
                and bool(identity.serial.strip())
                and (qualification_serial is None
                     or identity.serial==qualification_serial),
                'Dispositivo USB incorrecto o no disponible')
        require(select_usb(discover_usb(cfg),identity)==device,'Instancia USB cambió')
        if admission is None:
            require(self.profile.capabilities.mouse_relative,'Perfil sin ratón relativo')
        def rediscover(config,**kwargs):
            now=discover_usb(config,**kwargs)
            require(select_usb(now,identity)==device,'Instancia USB cambió')
            return now
        session=USBSession(identity,cfg,discover=rediscover)
        # The same immutable local mapping configures both layers.
        identity_options={} if expected is None else dict(expected_firmware_project=expected)
        trace_options=dict(identity_options)
        client_options=dict(identity_options)
        if admission is not None:
            trace_options=dict(automatic_generation=generation)
            client_options=dict(profile_admission=admission)
        c=SerialClient(CombinedTrace(LibUSBTransport(session),usages,log_wire,allow_capture=True,
                                     **trace_options),
            TransportConfig(baudrate=921600,dtr=False,rts=False,read_timeout_s=.02,inter_command_delay_s=.075),
            generation,managed_hid=True,stream_boundary_confirmed=True,
            ordered_hid=True,managed_mouse=True,combined_capture=True,**client_options)
        c.bus.subscribe(observer)
        self.generation+=1;self.client=c;self.inputs=None;self._native_usb_session=session
        self.device=DeviceState.UNKNOWN
        c.start()
        try:
            require(c.ready.wait(8.0) and c.state is TransportState.CONNECTED,'Worker no conectado')
            identified=None
            binding=None
            if expected is None and admission is None:
                r=ticket(c,HIDOperation.CAPABILITIES)
            else:
                cap=c.submit_hid(HIDOperation.CAPABILITIES)
                if not cap.done.wait(8.0):
                    cap.cancel()
                    raise RuntimeError('Tiempo agotado verificando identidad del firmware')
                require(cap.result.state is OperationState.ACKNOWLEDGED,
                        'Identidad del firmware no confirmada: '+str(cap.result.detail))
                r=cap.hid_response
                identified=cap.firmware_identity
                if admission is not None:
                    binding=cap.profile_binding
                    require(type(binding) is ResolvedProfile
                            and binding.generation==generation
                            and binding.identity==identified
                            and binding.entry is admission.registry.entry(binding.entry.machine_id)
                            and binding.profile.machine_id==binding.entry.machine_id,
                            'Vinculación de perfil no confirmada')
                    expected=binding.entry.firmware_project
                require_project(identified,expected)
                require(self.profile is selected_profile,'Perfil seleccionado cambió')
                print(f'FIRMWARE_IDENTITY_VERIFIED project={identified.project} boot={identified.boot_id:016X}',flush=True)
            require(r is not None and r.mode is HIDMode.MANAGED and r.version==1,'No gestionado v1')
            r=ticket(c,HIDOperation.BEGIN);require(r.token is not None,'Sin token')
            if expected is not None:
                require_boot(identified,r.token)
                require(self.profile is selected_profile,'Perfil seleccionado cambió')
                print(f'FIRMWARE_BOOT_BOUND project={identified.project} boot={identified.boot_id:016X}',flush=True)
            require(c.mouse_snapshot()[:4]==(True,0,0,False),'Activación de ratón no confirmada')
            active_profile=selected_profile if binding is None else binding.profile
            engine=InputEngine(c,active_profile,self.warnings,ordered_keyboard=True,managed_capture=True)
            if binding is not None:
                # The UI manager publishes the pinned worker profile only
                # after BEGIN, matched boot, mouse activation and engine creation.
                require(self.profile is selected_profile and self.client is c
                        and self.generation==generation,'Sesión o perfil cambió')
                self._profile=active_profile
                print(f'AUTOMATIC_PROFILE_BOUND generation={generation} profile={binding.entry.machine_id}',flush=True)
            self.inputs=engine
            if binding is not None:
                self._published_profile_view=SessionProfileView(binding,c,engine)
            self.opened+=1
            print('FULL_GUI_MANAGED_SESSION_OPENED generation='+str(self.generation),flush=True)
            print('COMBINED_MOUSE_ACTIVATED generation='+str(self.generation),flush=True)
        except Exception:
            self._published_profile_view=None
            self.failed=True;c.stop();c.thread.join(8)
            raise

class QualifiedCombinedManager(CombinedManager):
    # The physical qualification scripts remain bound to the verified board.
    @property
    def qualification_serial(self):
        return require_qualification_serial()

class IdentityCombinedManager(CombinedManager):
    """Explicit versioned identity mode; no legacy fallback."""
    require_firmware_identity=True

class AutomaticIdentityCombinedManager(IdentityCombinedManager):
    """Opt-in candidate manager; not wired into the installed GUI yet."""
    automatic_profile=True

class QualifiedAutomaticIdentityCombinedManager(AutomaticIdentityCombinedManager):
    # The physical candidate qualification uses the previously verified board.
    qualification_serial=QualifiedCombinedManager.qualification_serial

class QualifiedIdentityCombinedManager(QualifiedCombinedManager):
    """Same identity mode with the existing physical board restriction."""
    require_firmware_identity=True

class CapturedPointer:
    def __init__(self,app,engine):
        self.app=app;self.engine=engine
        self.producer=MouseProducer(engine,lambda:app.manager.inputs is engine)
        self.native=RelativePointer()
    def drain(self,engine):
        if engine is not self.engine or not self.producer.enabled:
            raise CaptureRetired("Captura de ratón de una generación retirada")
        self.producer.pump()
        self.native.drain(self.producer)
        self.producer.pump()
    def close(self):
        try:
            self.native.close()
        finally:
            resume=False
            try:
                self.app.keyboard.cancel_gestures()
                resume=self.app.root.focus_displayof() is not None and self.app.closing is None
            finally:
                self.producer.retire(resume=resume)
                print('MANAGED_MOUSE_CAPTURE_RELEASED clipped='+str(self.producer.clipped),flush=True)

class CombinedPad(ui.MousePad):
    def enter(self,event):
        e=self.app.manager.inputs
        if (self.app.enabled and e and not self.pointer and self.inside()
                and getattr(e.client,'managed_mouse_enabled',False) is True):
            self.focus_set()
            try:
                self.pointer=CapturedPointer(self.app,e)
            except Exception as exc:
                self.app.log("No se pudo capturar el ratón X11: "+str(exc))
                return
            self.config(text="Puntero capturado\nBotón izquierdo · clic / arrastre\nEsc para salir",
                        highlightbackground=self.app.palette.accent)
            print('MANAGED_MOUSE_CAPTURE_ACQUIRED',flush=True)
    def leave(self,event=None):
        if self.pointer:
            pointer,self.pointer=self.pointer,None
            self.app.call(pointer.close)
        super().leave(event)

class CombinedWindow(ui.MainWindow):
    @property
    def legacy_controls_enabled(self):return False
    def __init__(self,root,*,qualification=False,identity=False):
        if identity:
            manager_factory=QualifiedIdentityCombinedManager if qualification else IdentityCombinedManager
        else:
            manager_factory=QualifiedCombinedManager if qualification else CombinedManager
        super().__init__(root,demo=False,manager_factory=manager_factory,
                         keyboard_factory=Panel,mousepad_factory=CombinedPad)
        self.profiles.configure(values=(ui.NATIVE_USB,))
        self.profiles.set(ui.NATIVE_USB)
        self.refresh()
        original_show=self.viewer.show
        def show_verified(frame):
            original_show(frame)
            print(f"CAPTURE_FRAME_RENDERED width={frame.width} height={frame.height} machine={frame.machine_id}",flush=True)
        self.viewer.show=show_verified
        root.title('linux_controller · USB gestionado · teclado, ratón y capturas')
        self.log('Clic en MousePad para capturar; mueve y usa botón izquierdo. Esc libera entradas. Capturas manuales con sesión suspendida.')
    def capture(self,*,lcd=False):
        if self.pad.pointer:
            self.pad.leave()
            self.log("Ratón liberado; espera a que se reanuden las entradas y solicita la captura")
            return
        return super().capture(lcd=lcd)
    def log(self,line):
        print('GUI_LOG',str(line),flush=True)
        super().log(line)

def _run(*,require_session,identity=False,automatic=False):
    if automatic and not identity:
        raise ValueError("La identificación automática requiere identidad de firmware")
    root=tk.Tk()
    if automatic:
        # Lazy import: legacy entrypoints do not import the candidate window.
        from .automatic_window import AutomaticCombinedWindow
        factory=QualifiedAutomaticIdentityCombinedManager if require_session else AutomaticIdentityCombinedManager
        app=AutomaticCombinedWindow(root,manager_factory=factory)
    elif identity:
        app=CombinedWindow(root,qualification=require_session,identity=True)
    else:
        app=CombinedWindow(root,qualification=require_session)
    def callback_exception(typ,value,tb):
        traceback.print_exception(typ,value,tb)
        app.manager.failed=True
        app.pad.leave()
        app.manager.disconnect(closing=True)
    root.report_callback_exception=callback_exception
    print('COMBINED_GUI_OPENED',flush=True)
    try:root.mainloop()
    finally:
        m=app.manager
        if app.pad.pointer:
            pointer,app.pad.pointer=app.pad.pointer,None
            try:pointer.native.close()
            finally:m.failed=True
        if m.client and not m.worker_finished:
            m.client.stop();m.client.thread.join(8)
        m.poll()
    # No ownership was acquired when the user simply opens and closes
    # the application. This is valid for normal use, not qualification.
    if m.opened == 0:
        require(not require_session,'No se probó ninguna sesión combinada')
        require(m.generation == 0 and m.client is None and m.inputs is None
                and not m.completed,'Cierre sin sesión no demostrado')
    require(not m.failed and m.worker_finished and not m.usb_cleanup_pending
            and len(m.completed)==m.opened,'Cierre combinado incompleto')
    print('COMBINED_GUI_CLOSED_CLEANLY',flush=True)

def run():
    # Installed application entry point. The module invocation below retains
    # the strict bench contract used by the physical qualification scripts.
    return _run(require_session=False)

def run_identity():
    """Explicit candidate entry point; never falls back to the RC2 mode."""
    return _run(require_session=False,identity=True)

def run_identity_qualification():
    """Strict physical qualification entry point, not yet installed."""
    return _run(require_session=True,identity=True)

def run_automatic():
    """Explicit experimental entry point, not the installed launcher."""
    return _run(require_session=False,identity=True,automatic=True)

def run_automatic_qualification():
    """Require a successful session on the previously qualified board."""
    return _run(require_session=True,identity=True,automatic=True)

if __name__=='__main__':
    try:_run(require_session=True)
    except Exception as exc:
        print('COMBINED_GUI_FAILED='+repr(exc),file=sys.stderr)
        sys.exit(1)
