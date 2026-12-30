from types import SimpleNamespace
from unittest.mock import Mock
import pytest
from mac3_controller import managed_usb_combined as combined

def fake_app(monkeypatch, *, connected=False):
    root=Mock()
    m=combined.CombinedManager()
    if connected:
        m.generation=1
        m.client=Mock()
        m.client.closed.is_set.return_value=True
        m.client.thread.is_alive.return_value=False
        m.inputs=Mock()
        m.opened=1
        m.completed={1}
    m.poll=Mock()
    m.disconnect=Mock()
    app=SimpleNamespace(manager=m,pad=SimpleNamespace(pointer=None,leave=Mock()))
    monkeypatch.setattr(combined.tk,'Tk',lambda:root)
    monkeypatch.setattr(combined,'CombinedWindow',lambda supplied_root,*,qualification:app)
    return root,m,app

def test_application_accepts_idle_exit(monkeypatch,capsys):
    root,m,app=fake_app(monkeypatch)
    assert combined.run() is None
    root.mainloop.assert_called_once_with()
    m.poll.assert_called_once_with()
    assert 'COMBINED_GUI_CLOSED_CLEANLY' in capsys.readouterr().out

def test_qualification_rejects_idle_exit(monkeypatch,capsys):
    fake_app(monkeypatch)
    with pytest.raises(RuntimeError,match='No se probó'):
        combined._run(require_session=True)
    assert 'COMBINED_GUI_CLOSED_CLEANLY' not in capsys.readouterr().out

@pytest.mark.parametrize('strict',[False,True])
def test_completed_session_still_accepted(monkeypatch,strict,capsys):
    root,m,app=fake_app(monkeypatch,connected=True)
    assert combined._run(require_session=strict) is None
    m.client.stop.assert_not_called()
    assert 'COMBINED_GUI_CLOSED_CLEANLY' in capsys.readouterr().out

@pytest.mark.parametrize('issue',['generation','client','inputs','completed','failed','usb'])
def test_unproven_idle_exit_is_rejected(monkeypatch,issue,capsys):
    root,m,app=fake_app(monkeypatch)
    if issue=='generation':m.generation=1
    elif issue=='client':m.client=Mock()
    elif issue=='inputs':m.inputs=Mock()
    elif issue=='completed':m.completed={1}
    elif issue=='failed':m.failed=True
    elif issue=='usb':m._native_usb_session=SimpleNamespace(cleanup_complete=False)
    with pytest.raises(RuntimeError,match='Cierre'):
        combined.run()
    assert 'COMBINED_GUI_CLOSED_CLEANLY' not in capsys.readouterr().out

@pytest.mark.parametrize('issue',['missing_completion','failed','usb','worker','pointer'])
def test_incomplete_connected_exit_still_rejected(monkeypatch,issue,capsys):
    root,m,app=fake_app(monkeypatch,connected=True)
    if issue=='missing_completion':m.completed.clear()
    elif issue=='failed':m.failed=True
    elif issue=='usb':m._native_usb_session=SimpleNamespace(cleanup_complete=False)
    elif issue=='worker':m.client.thread.is_alive.return_value=True
    elif issue=='pointer':app.pad.pointer=SimpleNamespace(native=Mock())
    with pytest.raises(RuntimeError,match='Cierre combinado incompleto'):
        combined.run()
    if issue=='worker':
        m.client.stop.assert_called_once_with()
        m.client.thread.join.assert_called_once_with(8)
    assert 'COMBINED_GUI_CLOSED_CLEANLY' not in capsys.readouterr().out

def test_callback_failure_remains_fatal(monkeypatch,capsys):
    root,m,app=fake_app(monkeypatch)
    def mainloop():
        exc=RuntimeError('test callback failure')
        root.report_callback_exception(type(exc),exc,None)
    root.mainloop.side_effect=mainloop
    with pytest.raises(RuntimeError,match='Cierre combinado incompleto'):
        combined.run()
    app.pad.leave.assert_called_once_with()
    m.disconnect.assert_called_once_with(closing=True)
    assert 'COMBINED_GUI_CLOSED_CLEANLY' not in capsys.readouterr().out
