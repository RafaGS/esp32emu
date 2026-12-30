import pytest
from dataclasses import replace
from mac3_controller.profile import Mac3Profile
from mac3_controller.profile_registry import (
    DEFAULT_REGISTRY, ProfileEntry, ProfileRegistry, DisplayHint,
)
from mac3_controller.core.managed_console_receiver import (
    CommonQuery, ManagedConsoleFramer, InfoReply,
)

def info(token="Mac", state="running"):
    f=ManagedConsoleFramer(CommonQuery.INFO)
    f.feed(f"EMUINFO {token} {state} mode 640x480 60 Hz signature 00000000 test\n".encode())
    return f.finish()

class SyntheticProfile(Mac3Profile):
    machine_id="test_only"

def synthetic(token="Synthetic"):
    return ProfileEntry("test_only",token,SyntheticProfile)

def test_default_only_mac3():
    assert tuple(DEFAULT_REGISTRY.entries)==("mac3",)
    assert type(DEFAULT_REGISTRY.create("mac3")) is Mac3Profile

@pytest.mark.parametrize("value",["Mac","esp32ami","esp32pcw","",None,True,[], " mac3"])
def test_no_fallback(value):
    with pytest.raises(ValueError): DEFAULT_REGISTRY.create(value)

@pytest.mark.parametrize("token",["mac","MAC","Mac3","MacExtra","Amiga","PCW"])
def test_exact_token_no_heuristics(token):
    assert DEFAULT_REGISTRY.display_hint("mac3",info(token)) is DisplayHint.UNKNOWN

@pytest.mark.parametrize("state",["setup","running","paused","halted","stopped","failed"])
def test_hint_not_readiness(state):
    assert DEFAULT_REGISTRY.display_hint("mac3",info(state=state)) is DisplayHint.MATCH

def test_other_display_token_is_mismatch():
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),synthetic()))
    assert reg.display_hint("mac3",info("Synthetic")) is DisplayHint.MISMATCH
    assert reg.display_hint("test_only",info("Synthetic")) is DisplayHint.MATCH
    assert reg.create("test_only").machine_id=="test_only"

def test_shared_display_token_is_ambiguous():
    reg=ProfileRegistry((*DEFAULT_REGISTRY.entries.values(),synthetic("Mac")))
    assert reg.display_hint("mac3",info()) is DisplayHint.AMBIGUOUS
    assert reg.display_hint("test_only",info()) is DisplayHint.AMBIGUOUS

def test_registry_read_only():
    with pytest.raises(TypeError): DEFAULT_REGISTRY.entries["other"]=synthetic()

def test_duplicate_ids_rejected():
    with pytest.raises(ValueError):
        ProfileRegistry((synthetic(),synthetic("Other")))

@pytest.mark.parametrize("value",["", "Mac", "a b", "a/../b", "ñ", "a"*33, None, False])
def test_bad_ids(value):
    with pytest.raises(ValueError): ProfileEntry(value,"Mac",Mac3Profile)

@pytest.mark.parametrize("value",["", "Mac 3", "Mac\n", "á", "x"*65, None, False])
def test_bad_tokens(value):
    with pytest.raises(ValueError): ProfileEntry("mac3",value,Mac3Profile)

def test_bad_factory():
    with pytest.raises(TypeError): ProfileEntry("mac3","Mac",None)
    reg=ProfileRegistry((ProfileEntry("test_only","Synthetic",Mac3Profile),))
    with pytest.raises(ValueError): reg.create("test_only")

def test_bad_entry():
    with pytest.raises(TypeError): ProfileRegistry(("mac3",))

@pytest.mark.parametrize("value",[None,"Mac",{"machine":"Mac"}])
def test_requires_parsed_reply(value):
    with pytest.raises(TypeError): DEFAULT_REGISTRY.display_hint("mac3",value)

def test_forged_wrong_type_field():
    with pytest.raises(TypeError):
        DEFAULT_REGISTRY.display_hint("mac3",replace(info(),machine=123))
