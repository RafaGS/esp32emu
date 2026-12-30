from contextlib import ExitStack
from collections import deque
from threading import Event,get_ident
from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import Mock, patch
from mac3_controller import managed_usb_combined as combined
from mac3_controller.profile_registry import ProfileEntry, ProfileRegistry, DEFAULT_REGISTRY
from mac3_controller.profile import Mac3Profile
from mac3_controller.core.firmware_identity import FirmwareIdentity,query
from mac3_controller.core.hid_protocol import HIDOperation as H, HIDToken
from mac3_controller.core.models import OperationState as S
from mac3_controller.core import mouse_protocol as mp

BOARD='02:00:00:00:00:01'
TOKEN=HIDToken(0x1234,1)

class OtherProfile(Mac3Profile):
    machine_id='other'

def device(serial=BOARD):
    return SimpleNamespace(instance=SimpleNamespace(identity=SimpleNamespace(
        vid=12346,pid=4097,serial=serial)),compatible=True,available=True)

class TestRegistryIdentity(TestCase):
    def test_only_mac3_mapped(self):
        self.assertEqual(tuple(DEFAULT_REGISTRY.entries),('mac3',))
        self.assertEqual(DEFAULT_REGISTRY.expected_firmware_project(Mac3Profile()),'esp32mac3')
    def test_unknown_profile(self):
        with self.assertRaises(ValueError):DEFAULT_REGISTRY.expected_firmware_project(OtherProfile())
    def test_impostor_type(self):
        with self.assertRaises(ValueError):
            DEFAULT_REGISTRY.expected_firmware_project(SimpleNamespace(machine_id='mac3'))
    def test_unqualified_registered_profile(self):
        r=ProfileRegistry((ProfileEntry('other','Other',OtherProfile),))
        with self.assertRaises(ValueError):r.expected_firmware_project(OtherProfile())
    def test_additional_mapping(self):
        r=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
                          ProfileEntry('other','Other',OtherProfile,'test_other')))
        self.assertEqual(r.expected_firmware_project(OtherProfile()),'test_other')
    def test_duplicate_mapping(self):
        with self.assertRaises(ValueError):
            ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),
                             ProfileEntry('other','Other',OtherProfile,'esp32mac3')))
    def test_bad_mapping(self):
        for value in ('Mac','',True,b'esp32mac3','a'*32):
            with self.subTest(value=value),self.assertRaises(ValueError):
                ProfileEntry('other','Other',OtherProfile,value)

class TestManagerIdentity(TestCase):
    def setUp(self):
        self.stack=ExitStack();self.addCleanup(self.stack.close)
        self.stack.enter_context(patch.dict("os.environ", {"LINUX_CONTROLLER_QUALIFICATION_SERIAL": BOARD}))
        self.d=device();self.session=Mock()
        self.c=Mock();self.c.ready.wait.return_value=True
        self.c.state=combined.TransportState.CONNECTED
        self.c.mouse_snapshot.return_value=(True,0,0,False)
        self.cap=Mock();self.cap.done.wait.return_value=True
        self.cap.result.state=S.ACKNOWLEDGED
        self.cap.hid_response=SimpleNamespace(mode=combined.HIDMode.MANAGED,version=1)
        self.cap.firmware_identity=FirmwareIdentity(1,TOKEN.boot_id,'esp32mac3')
        self.c.submit_hid.return_value=self.cap
        self.trace=Mock();self.inputs=Mock();self.ticket=Mock(return_value=SimpleNamespace(token=TOKEN))
        self.discover=Mock(return_value=(self.d,));self.select=Mock(return_value=self.d)
        self.session_factory=Mock(return_value=self.session);self.client_factory=Mock(return_value=self.c)
        self.transport=Mock()
        for name,value in dict(discover_usb=self.discover,select_usb=self.select,
                      USBSession=self.session_factory,SerialClient=self.client_factory,
                      LibUSBTransport=self.transport,CombinedTrace=self.trace,
                      InputEngine=self.inputs,ticket=self.ticket).items():
            self.stack.enter_context(patch.object(combined,name,value))
    def connect(self,m=None):
        m=combined.IdentityCombinedManager() if m is None else m
        m.connect_usb_device(self.d,Mock())
        return m
    def failed(self,m,exception=ValueError,begin=False):
        with self.assertRaises(exception):self.connect(m)
        self.inputs.assert_not_called()
        if not begin:self.ticket.assert_not_called()
        self.assertEqual(m.opened,0)
    def test_correct_mapping_both_layers(self):
        m=self.connect()
        self.assertEqual(self.trace.call_args.kwargs['expected_firmware_project'],'esp32mac3')
        self.assertEqual(self.client_factory.call_args.kwargs['expected_firmware_project'],'esp32mac3')
        self.c.submit_hid.assert_called_once_with(H.CAPABILITIES)
        self.ticket.assert_called_once_with(self.c,H.BEGIN)
        self.assertIs(self.inputs.call_args.args[1],m.profile)
        self.assertEqual(m.opened,1)
    def test_default_no_identity(self):
        self.ticket.side_effect=[self.cap.hid_response,SimpleNamespace(token=TOKEN)]
        self.connect(combined.CombinedManager())
        self.assertNotIn('expected_firmware_project',self.trace.call_args.kwargs)
        self.assertNotIn('expected_firmware_project',self.client_factory.call_args.kwargs)
        self.c.submit_hid.assert_not_called()
    def test_reject_unknown_before_usb(self):
        m=combined.IdentityCombinedManager();m.select(OtherProfile())
        self.failed(m);self.discover.assert_not_called();self.session_factory.assert_not_called()
    def test_wrong_project_no_begin(self):
        m=combined.IdentityCombinedManager()
        self.cap.firmware_identity=FirmwareIdentity(1,TOKEN.boot_id,'esp32ami')
        self.failed(m)
        self.c.stop.assert_called_once_with();self.assertTrue(m.failed)
    def test_missing_identity_no_begin(self):
        m=combined.IdentityCombinedManager();self.cap.firmware_identity=None
        self.failed(m);self.c.stop.assert_called_once_with()
    def test_failed_capability_no_begin(self):
        m=combined.IdentityCombinedManager();self.cap.result.state=S.FAILED
        self.failed(m,RuntimeError);self.c.stop.assert_called_once_with()
    def test_timeout_cancels(self):
        m=combined.IdentityCombinedManager();self.cap.done.wait.return_value=False
        self.failed(m,RuntimeError);self.cap.cancel.assert_called_once_with()
        self.c.stop.assert_called_once_with()
    def test_wrong_boot_no_engine(self):
        m=combined.IdentityCombinedManager()
        self.ticket.return_value=SimpleNamespace(token=HIDToken(0x9999,1))
        self.failed(m,begin=True);self.c.stop.assert_called_once_with()
    def test_profile_changed_no_begin(self):
        m=combined.IdentityCombinedManager()
        def changed(op):
            m._profile=Mac3Profile()
            return self.cap
        self.c.submit_hid.side_effect=changed
        self.failed(m,RuntimeError);self.c.stop.assert_called_once_with()
    def test_qualified_serial(self):
        m=combined.QualifiedIdentityCombinedManager();self.d=device('OTHER')
        self.failed(m,RuntimeError);self.session_factory.assert_not_called()
    def test_qualified_board_same_mode(self):
        m=self.connect(combined.QualifiedIdentityCombinedManager())
        self.assertEqual(m.opened,1)
        self.assertEqual(self.trace.call_args.kwargs['expected_firmware_project'],'esp32mac3')

class TestIdentityEntry(TestCase):
    def test_explicit_run_modes(self):
        with patch.object(combined,'_run') as r:
            combined.run_identity()
            r.assert_called_once_with(require_session=False,identity=True)
            r.reset_mock()
            combined.run_identity_qualification()
            r.assert_called_once_with(require_session=True,identity=True)
            r.reset_mock()
            combined.run()
            r.assert_called_once_with(require_session=False)
    def test_window_selects_identity_manager(self):
        for qualification,expected in ((False,combined.IdentityCombinedManager),(True,combined.QualifiedIdentityCombinedManager)):
            seen={}
            def fake_super(self,root,**kw):
                seen.update(kw);self.profiles=Mock();self.viewer=Mock()
            with patch.object(combined.ui.MainWindow,'__init__',fake_super), \
                 patch.object(combined.CombinedWindow,'refresh',lambda self:None), \
                 patch.object(combined.CombinedWindow,'log',lambda self,line:None):
                combined.CombinedWindow(Mock(),qualification=qualification,identity=True)
            self.assertIs(seen['manager_factory'],expected)

class WireDevice:
    def __init__(self,fault=None):
        self.fault=fault;self.writes=[];self.pending=deque();self.closed=0;self.begins=0
        self.entered=Event();self.unblock=Event();self.block=False
    def open(self): self.owner=get_ident()
    def close(self):
        assert self.owner==get_ident()
        self.closed+=1
    def read(self,n):
        assert self.owner==get_ident()
        if self.block:
            self.entered.set()
            assert self.unblock.wait(4)
            self.block=False
        return self.pending.popleft() if self.pending else b''
    def write(self,data):
        assert self.owner==get_ident()
        self.writes.append(data)
        if data==b'H ?\n': r=b'EMUHID VERSION 1 MANAGED\n'
        elif data==mp.probe(): r=b'EMUMOUSE VERSION 1 RELATIVE 07 127 UNCONFIRMED\n'
        elif data.startswith(b'H I '):
            nonce=int(data[4:-1],16)
            assert data==query(nonce)
            if self.fault=='partial-write':return len(data)-1
            if self.fault=='block':self.block=True
            if self.fault=='missing':return len(data)
            if self.fault=='remote-error':r=b'EMUID ERROR NOT_READY\n'
            else:
                r=(f'EMUID 1 {nonce if self.fault!="nonce" else nonce^1:016X} '
                   f'{0x1234:016X} {"esp32ami" if self.fault=="project" else "esp32mac3"}\n').encode()
                if self.fault=='duplicate':
                    self.pending.extend((r,r));return len(data)
                if self.fault=='partial-tail':r+=b'EM'
                if self.fault=='crlf':r=r.replace(b'\n',b'\r\n')
                if self.fault=='logs':r=b'I (12) emu: start\r\n'+r+b'W (13) emu: end\n'
        elif data==b'H B\n':
            self.begins+=1
            changed=self.fault=='boot' or (self.fault=='rotation-boot' and self.begins>1)
            token=HIDToken(0x7654 if changed else TOKEN.boot_id,self.begins)
            r=b'EMUHID SESSION '+token.wire.encode()+b'\n'
        elif data==mp.activate(HIDToken(TOKEN.boot_id,self.begins)):
            r=b'EMUMOUSE ACTIVE '+HIDToken(TOKEN.boot_id,self.begins).wire.encode()+b'\n'
        elif data.startswith(b'H E '):r=b'EMUHID OK\n'
        elif data==b'i\n':r=b'EMUINFO Mac running mode 640x480 60 Hz signature 0000008b frames 12\n'
        else:raise AssertionError(data)
        self.pending.extend((r[:5],r[5:]))
        return len(data)


class TestManagerWireIntegration(TestCase):
    def setUp(self):
        qualification = patch.dict("os.environ", {"LINUX_CONTROLLER_QUALIFICATION_SERIAL": BOARD})
        qualification.start()
        self.addCleanup(qualification.stop)
    def execute(self,fault=None):
        d=device();wire=WireDevice(fault);m=combined.QualifiedIdentityCombinedManager()
        make_inputs=Mock()
        def cleanup():
            if m.client is not None:
                m.client.stop();m.client.thread.join(6)
                self.assertFalse(m.client.thread.is_alive())
                self.assertEqual(wire.closed,1)
        self.addCleanup(cleanup)
        with ExitStack() as stack:
            for name,value in dict(discover_usb=Mock(return_value=(d,)),
                    select_usb=Mock(return_value=d),USBSession=Mock(),
                    LibUSBTransport=Mock(return_value=wire),InputEngine=make_inputs).items():
                stack.enter_context(patch.object(combined,name,value))
            if fault:
                with self.assertRaises((RuntimeError,ValueError)):
                    m.connect_usb_device(d,Mock())
                make_inputs.assert_not_called()
                self.assertEqual(m.opened,0)
                self.assertTrue(m.failed)
                self.assertEqual(wire.writes[-1][:4],b'H I ' if fault=='project' else b'H B\n')
                self.assertEqual(len(wire.writes),3 if fault=='project' else 4)
            else:
                m.connect_usb_device(d,Mock())
                self.assertEqual(m.opened,1)
                self.assertTrue(m.client.mouse_snapshot()[0])
                self.assertEqual(wire.writes[:2],[b'H ?\n',mp.probe()])
                self.assertTrue(wire.writes[2].startswith(b'H I '))
                self.assertEqual(wire.writes[3:],[b'H B\n',mp.activate(TOKEN)])
                make_inputs.assert_called_once()
    def test_manager_worker_trace_success(self):self.execute()
    def test_manager_worker_trace_wrong_project(self):self.execute('project')
    def test_manager_worker_trace_wrong_boot(self):self.execute('boot')
