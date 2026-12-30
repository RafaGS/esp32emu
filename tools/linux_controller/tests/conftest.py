import gc

import pytest


@pytest.fixture(autouse=True)
def isolated_config(monkeypatch, tmp_path, request):
    """También la prueba Tk heredada debe ignorar el perfil real del usuario."""
    monkeypatch.setenv("XDG_CONFIG_HOME", str(tmp_path))
    yield
    # Finalize Tcl-backed objects on the test thread, before later serial workers.
    if request.node.name == "test_demo_tk" or request.module.__name__.endswith(
        "test_desktop_ui"
    ):
        gc.collect()
