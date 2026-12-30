import pytest

from mac3_controller.core.models import (
    ImageFrame,
    Operation,
    OperationKind,
    OperationResult,
    OperationState,
    TransportConfig,
)


def test_operation_requires_bytes():
    with pytest.raises(TypeError):
        Operation(kind=OperationKind.RAW, payload=b"s".decode())  # type: ignore[arg-type]


def test_result_terminal_states():
    assert OperationResult("x", OperationState.UNCONFIRMED).terminal
    assert not OperationResult("x", OperationState.TRANSMITTED).terminal


def test_image_frame_checks_rgb888_length():
    assert ImageFrame(1, 1, b"\x00\x00\x00").width == 1
    with pytest.raises(ValueError):
        ImageFrame(1, 1, b"\x00")


def test_transport_config_validation():
    with pytest.raises(ValueError):
        TransportConfig(0, False, False)
