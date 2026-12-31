from unittest.mock import Mock
import pytest
from mac3_controller import managed_usb_combined as combined
from mac3_controller import automatic_window
from mac3_controller.inputs import InputEngine, OrderedCloseState
from test_lc8c3_manager import prepare

@pytest.mark.parametrize("name,required",[("run_automatic",False),("run_automatic_qualification",True)])
def test_explicit_automatic_entry(monkeypatch,name,required):
    runner=Mock(return_value="result")
    monkeypatch.setattr(combined,"_run",runner)
    assert getattr(combined,name)()=="result"
    runner.assert_called_once_with(require_session=required,identity=True,automatic=True)

def test_automatic_requires_identity_before_tk(monkeypatch):
    root=Mock()
    monkeypatch.setattr(combined.tk,"Tk",root)
    with pytest.raises(ValueError,match="identidad"):
        combined._run(require_session=False,identity=False,automatic=True)
    root.assert_not_called()

def test_qualification_board_restriction(prepare,monkeypatch):
    m,w,d,engine,session=prepare(manager_type=combined.QualifiedAutomaticIdentityCombinedManager,
                                 serial="NOT-THE-QUALIFIED-BOARD")
    assert m.require_firmware_identity and m.automatic_profile
    monkeypatch.delenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL",raising=False)
    with pytest.raises(RuntimeError,match="Set LINUX_CONTROLLER_QUALIFICATION_SERIAL"):
        m.connect_usb_device(d,Mock())
    assert m.client is None and not w.writes
    monkeypatch.setenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL","QUALIFIED-BOARD")
    assert m.qualification_serial=="QUALIFIED-BOARD"
    with pytest.raises(RuntimeError,match="Dispositivo USB incorrecto"):
        m.connect_usb_device(d,Mock())
    assert m.client is None and not w.writes
    session.assert_not_called()

@pytest.mark.parametrize("required",[False,True])
def test_real_idle_mainloop(monkeypatch,required,capsys):
    real=automatic_window.AutomaticCombinedWindow
    observed=[]
    expected=combined.QualifiedAutomaticIdentityCombinedManager if required else combined.AutomaticIdentityCombinedManager
    monkeypatch.setattr(combined.AutomaticIdentityCombinedManager,"discover_usb_devices",lambda self,config=None:())
    def make(root,*,manager_factory):
        assert manager_factory is expected
        app=real(root,manager_factory=manager_factory)
        observed.append(app.manager)
        root.after(0,app.close)
        return app
    monkeypatch.setattr(automatic_window,"AutomaticCombinedWindow",make)
    if required:
        with pytest.raises(RuntimeError,match="No se probó ninguna sesión"):
            combined.run_automatic_qualification()
    else:
        combined.run_automatic()
        assert "COMBINED_GUI_CLOSED_CLEANLY" in capsys.readouterr().out
    m=observed[0]
    assert m.generation==0 and m.client is None and m.inputs is None

def test_full_mainloop_simulated_session(prepare,monkeypatch,capsys):
    m,w,d,engine,_=prepare(manager_type=combined.QualifiedAutomaticIdentityCombinedManager)
    monkeypatch.setenv("LINUX_CONTROLLER_QUALIFICATION_SERIAL",d.instance.identity.serial)
    assert m.qualification_serial==d.instance.identity.serial
    engine.side_effect=InputEngine
    m.discover_usb_devices=lambda config=None:()
    real=automatic_window.AutomaticCombinedWindow
    def make(root,*,manager_factory):
        assert manager_factory is combined.QualifiedAutomaticIdentityCombinedManager
        app=real(root,manager_factory=lambda:m)
        app.selected_device=d
        app.port_options={"fixture":(d,None)}
        app.port.set("fixture")
        def connect_then_close():
            try:
                app.connect()
                assert app.session_view is not None
            finally:
                root.after(50,app.close)
        root.after(0,connect_then_close)
        original_destroy=root.destroy
        watchdog=root.after(15000,original_destroy)  # fail, rather than hang, if close is incomplete
        def destroy():
            root.after_cancel(watchdog)
            original_destroy()
        root.destroy=destroy
        return app
    monkeypatch.setattr(automatic_window,"AutomaticCombinedWindow",make)
    combined.run_automatic_qualification()
    output=capsys.readouterr().out
    assert "AUTOMATIC_GUI_PROFILE_BOUND generation=1 profile=mac3" in output
    assert "AUTOMATIC_GUI_PROFILE_RETIRED generation=1" in output
    assert "FULL_GUI_SESSION_CLOSED_CLEANLY=True generation=1" in output
    assert "COMBINED_GUI_CLOSED_CLEANLY" in output
    assert m.generation==1 and m.opened==1 and m.completed=={1}
    assert m.inputs.ordered_close_state is OrderedCloseState.END_ACKNOWLEDGED
    assert m.client.ordered_end_acknowledged and w.closed==1
    assert sum(x.startswith(b"H E ") for x in w.writes)==1
