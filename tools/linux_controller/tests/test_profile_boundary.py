import ast
from pathlib import Path
import mac3_controller.profile as legacy
import mac3_controller.mac3_profile as mac
import mac3_controller.connection as connection
from mac3_controller.profile_registry import DEFAULT_REGISTRY

def test_legacy_class_and_codes_are_exact_reexports():
    assert legacy.Mac3Profile is mac.Mac3Profile
    assert legacy.CODES is mac.CODES
    assert legacy.MachineProfile.__module__ == "mac3_controller.profile"

def test_protocol_does_not_define_mac3_codec():
    tree=ast.parse(Path(legacy.__file__).read_text())
    assert not any(isinstance(n,ast.ClassDef) and n.name=="Mac3Profile" for n in tree.body)
    assert not any(isinstance(n,ast.Assign) and any(isinstance(t,ast.Name) and t.id=="CODES" for t in n.targets) for n in tree.body)

def test_mac3_legacy_methods_unchanged_in_examples():
    p=legacy.Mac3Profile()
    assert p.key("A",True)==b"K 00 1"
    assert p.key("RShift",False)==b"K 38 0"
    assert p.text("ABC")==b"T ABC"
    assert p.mouse(3,-2,True)==b"m 3 -2 1"
    command, receiver=p.capture()
    assert command==b"s" and receiver.machine_id=="mac3"

def test_connection_uses_registry_explicit_default(monkeypatch):
    made=[]
    real=DEFAULT_REGISTRY.create("mac3")
    class Spy:
        def create(self,machine_id):
            made.append(machine_id)
            return real
    monkeypatch.setattr(connection,"DEFAULT_REGISTRY",Spy())
    c=connection.ConnectionManager()
    assert made==["mac3"] and c.profile is real
    assert c.generation==0 and c.client is None and c.inputs is None

def test_two_managers_have_independent_profiles_and_no_session():
    a=connection.ConnectionManager()
    b=connection.ConnectionManager()
    assert type(a.profile) is mac.Mac3Profile
    assert a.profile is not b.profile
    assert a.client is None and b.client is None
