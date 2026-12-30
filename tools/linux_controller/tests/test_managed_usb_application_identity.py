from types import SimpleNamespace
from unittest.mock import Mock
import pytest
from mac3_controller import managed_usb_combined as combined

BOARD='02:00:00:00:00:01'
OTHER='12:34:56:78:9A:BC'

@pytest.fixture(autouse=True)
def synthetic_qualification_serial(monkeypatch):
    monkeypatch.setenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL", BOARD)

def device(serial=OTHER,*,vid=12346,pid=4097,compatible=True,available=True,topology='1-2'):
    identity=SimpleNamespace(vid=vid,pid=pid,serial=serial)
    return SimpleNamespace(instance=SimpleNamespace(identity=identity,topology=topology),
                           compatible=compatible,available=available)

def setup(monkeypatch,selected,manager_type=combined.CombinedManager):
    m=manager_type()
    discovery=Mock(return_value=(selected,))
    # Test the manager boundary; selection/ambiguity implementation is
    # covered by the inherited discovery and revalidation suite.
    selector=Mock(return_value=selected)
    session=Mock()
    session_factory=Mock(return_value=session)
    client=Mock()
    client.ready.wait.return_value=True
    client.state=combined.TransportState.CONNECTED
    client.mouse_snapshot.return_value=(True,0,0,False)
    client_factory=Mock(return_value=client)
    transport=Mock()
    trace=Mock()
    input_factory=Mock()
    ticket=Mock(side_effect=[SimpleNamespace(mode=combined.HIDMode.MANAGED,version=1),
                             SimpleNamespace(token=object())])
    for key,value in dict(discover_usb=discovery,select_usb=selector,USBSession=session_factory,
                          SerialClient=client_factory,LibUSBTransport=transport,
                          CombinedTrace=trace,InputEngine=input_factory,ticket=ticket).items():
        monkeypatch.setattr(combined,key,value)
    return SimpleNamespace(m=m,discover=discovery,select=selector,session=session_factory,
                           client=client,transport=transport,trace=trace,ticket=ticket)

@pytest.mark.parametrize('manager_type,serial',[
    (combined.CombinedManager,BOARD),
    (combined.CombinedManager,OTHER),
    (combined.QualifiedCombinedManager,BOARD),
])
def test_selected_serial_admitted(monkeypatch,manager_type,serial):
    d=device(serial);s=setup(monkeypatch,d,manager_type)
    s.m.connect_usb_device(d,Mock())
    s.select.assert_called_once_with((d,),d.instance.identity)
    args,kwargs=s.session.call_args
    assert args[0]==d.instance.identity
    assert kwargs['discover'](args[1])==(d,)
    assert s.select.call_count==2
    s.client.start.assert_called_once_with()
    assert s.m.opened==1 and s.m.generation==1

@pytest.mark.parametrize('manager_type,kwargs',[
    (combined.CombinedManager,dict(serial='')),
    (combined.CombinedManager,dict(serial=None)),
    (combined.CombinedManager,dict(serial='   ')),
    (combined.CombinedManager,dict(vid=1)),
    (combined.CombinedManager,dict(pid=1)),
    (combined.CombinedManager,dict(compatible=False)),
    (combined.CombinedManager,dict(available=False)),
    (combined.QualifiedCombinedManager,dict(serial=OTHER)),
])
def test_incompatible_or_unauthorized_identity_never_acquired(monkeypatch,manager_type,kwargs):
    d=device(**kwargs);s=setup(monkeypatch,d,manager_type)
    with pytest.raises(RuntimeError,match='Dispositivo USB incorrecto'):
        s.m.connect_usb_device(d,Mock())
    s.discover.assert_not_called()
    s.session.assert_not_called()
    s.client.start.assert_not_called()
    assert s.m.generation==0 and s.m.opened==0

@pytest.mark.parametrize('problem',['different_instance','ambiguous'])
def test_first_revalidation_fails_before_acquisition(monkeypatch,problem):
    d=device();s=setup(monkeypatch,d)
    if problem=='different_instance':s.select.return_value=device(topology='1-3')
    else:s.select.side_effect=ValueError('Ambiguous identity')
    with pytest.raises((RuntimeError,ValueError)):
        s.m.connect_usb_device(d,Mock())
    s.session.assert_not_called()
    assert s.m.generation==0

@pytest.mark.parametrize('problem',['different_instance','ambiguous'])
def test_worker_revalidation_fails_closed(monkeypatch,problem):
    d=device();s=setup(monkeypatch,d)
    if problem=='different_instance':
        s.select.side_effect=[d,device(topology='1-3')]
    else:s.select.side_effect=[d,ValueError('Ambiguous identity')]
    # Simulate the worker's pre-acquisition callback in the session factory,
    # before any handle or transport is constructed.
    def make_session(identity,cfg,*,discover):
        discover(cfg)
        raise AssertionError('Changed selection was not rejected')
    s.session.side_effect=make_session
    with pytest.raises((RuntimeError,ValueError)):
        s.m.connect_usb_device(d,Mock())
    s.transport.assert_not_called()
    s.client.start.assert_not_called()
    assert s.m.generation==0

@pytest.mark.parametrize('qualification,expected',[
    (False,combined.CombinedManager),
    (True,combined.QualifiedCombinedManager),
])
def test_window_passes_correct_manager_factory(monkeypatch,qualification,expected):
    seen={}
    def fake_super(self,root,**kwargs):
        seen.update(kwargs)
        self.profiles=Mock();self.viewer=Mock()
    monkeypatch.setattr(combined.ui.MainWindow,'__init__',fake_super)
    monkeypatch.setattr(combined.CombinedWindow,'refresh',lambda self:None)
    monkeypatch.setattr(combined.CombinedWindow,'log',lambda self,line:None)
    combined.CombinedWindow(Mock(),qualification=qualification)
    assert seen['manager_factory'] is expected


@pytest.mark.parametrize("value", [None, "", "   ", " leading"])
def test_qualification_requires_explicit_serial_before_discovery(monkeypatch, value):
    if value is None:
        monkeypatch.delenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL", raising=False)
    else:
        monkeypatch.setenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL", value)
    d = device(BOARD)
    s = setup(monkeypatch, d, combined.QualifiedCombinedManager)
    with pytest.raises(RuntimeError, match="LINUX_CONTROLLER_QUALIFICATION_SERIAL"):
        s.m.connect_usb_device(d, Mock())
    s.discover.assert_not_called()
    s.session.assert_not_called()


def test_normal_mode_does_not_require_qualification_serial(monkeypatch):
    monkeypatch.delenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL", raising=False)
    d = device(OTHER)
    s = setup(monkeypatch, d, combined.CombinedManager)
    s.m.connect_usb_device(d, Mock())
    s.session.assert_called_once()
