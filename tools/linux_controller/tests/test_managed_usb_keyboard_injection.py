import ast
from pathlib import Path
from mac3_controller import ui
import inspect
def test_default_factories_remain_optional():
    sig=inspect.signature(ui.MainWindow.__init__)
    for name in ('manager_factory','keyboard_factory'):
        assert sig.parameters[name].default is None
        assert sig.parameters[name].kind is inspect.Parameter.KEYWORD_ONLY
def test_explicit_opt_in_does_not_mutate_shared_ui_globals():
    text=(Path(ui.__file__).parent/'managed_usb_keyboard.py').read_text()
    tree=ast.parse(text)
    for node in ast.walk(tree):
        if isinstance(node,ast.Attribute) and isinstance(node.ctx,ast.Store):
            assert not (isinstance(node.value,ast.Name) and node.value.id=='ui')
    assert 'manager_factory=ManagedOnlyManager,keyboard_factory=Panel' in text
