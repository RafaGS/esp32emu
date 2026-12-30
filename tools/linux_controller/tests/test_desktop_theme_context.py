import json
from mac3_controller import desktop

def reader(values):
    return lambda schema,key:values.get((schema,key),"")

def test_cinnamon_dark_gtk_precedes_gnome_light():
    c,g=desktop.CINNAMON,desktop.GNOME
    assert desktop.detect(reader({(c,"gtk-theme"):"Mint-Y-Dark-Aqua",(g,"color-scheme"):"prefer-light"}),"X-Cinnamon")=="dark"

def test_cinnamon_light_gtk_precedes_gnome_dark():
    c,g=desktop.CINNAMON,desktop.GNOME
    assert desktop.detect(reader({(c,"gtk-theme"):"Mint-Y-Light",(g,"color-scheme"):"prefer-dark"}),"Cinnamon")=="light"

def test_cinnamon_explicit_scheme_when_gtk_ambiguous():
    c=desktop.CINNAMON
    assert desktop.detect(reader({(c,"gtk-theme"):"Custom",(c,"color-scheme"):"prefer-light"}),"Cinnamon")=="light"

def test_gnome_explicit_scheme_precedes_gtk():
    g=desktop.GNOME
    assert desktop.detect(reader({(g,"gtk-theme"):"Adwaita",(g,"color-scheme"):"prefer-dark"}),"GNOME")=="dark"

def test_missing_desktop_settings_default_dark():
    assert desktop.detect(reader({}),"Other")=="dark"

def test_context_restores_only_desktop_paths():
    context=dict(HOME="/real",XDG_CONFIG_HOME=None,XDG_DATA_HOME="/real/data",XDG_CACHE_HOME=None)
    env={"HOME":"/isolated","XDG_CONFIG_HOME":"/isolated/config","DISPLAY":":0","LINUX_CONTROLLER_DESKTOP_CONTEXT":json.dumps(context)}
    read_env=desktop.desktop_read_env(env)
    assert read_env=={"HOME":"/real","XDG_DATA_HOME":"/real/data","DISPLAY":":0"}
    assert env["HOME"]=="/isolated"
    assert desktop.desktop_read_env({"HOME":"/normal"}) is None
