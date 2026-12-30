"""Configuration identity and reservation coherence.

All USB dependencies are simulated.
No real USB enumeration or serial access is performed.
"""

from concurrent.futures import ThreadPoolExecutor
from dataclasses import FrozenInstanceError, fields, replace
from threading import Barrier
from unittest.mock import Mock

import pytest

from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionGate,
)

from mac3_controller.transports.usb_backend import (
    BackendState,
    PyUSBBackend,
    USBBackendError,
)

from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
)

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSession,
)

from test_usb_backend import rig


MISMATCH = "Backend configuration identity mismatch"

UNAVAILABLE = "Backend unavailable for reservation"


FIELD_VARIANTS = (
    ("vid", 0x303B),
    ("pid", 0x1002),
    ("control_interface", 3),
    ("data_interface", 4),
    ("endpoint_out", 0x03),
    ("endpoint_in", 0x83),
    ("read_timeout_s", 0.3),
    ("write_timeout_s", 3.0),
    ("poll_timeout_s", 0.01),
    ("read_chunk_size", 8192),
    ("quiet_period_s", 0.8),
    ("drain_timeout_s", 6.0),
    ("drain_max_bytes", 8388608),
)


class DerivedConfig(LibUSBConfig):
    pass


INVALID_CONFIGS = (
    pytest.param(False, id="false"),
    pytest.param(True, id="true"),
    pytest.param(0, id="zero"),
    pytest.param(1, id="integer"),
    pytest.param("", id="empty-string"),
    pytest.param("config", id="string"),
    pytest.param([], id="empty-list"),
    pytest.param({}, id="empty-dict"),
    pytest.param(object(), id="object"),
    pytest.param(Mock(), id="mock"),
    pytest.param(
        DerivedConfig(),
        id="subclass",
    ),
)


def fresh(rig, config=None):
    return PyUSBBackend(
        config=config,
        core=rig.core,
        util=rig.util,
        libusb1=rig.libusb1,
    )


def no_usb(rig):
    assert not rig.core.mock_calls
    assert not rig.util.mock_calls
    assert not rig.libusb1.mock_calls
    assert not rig.device.mock_calls


def forbidden_observer():
    return Mock(
        side_effect=AssertionError(
            "Unexpected physical observation"
        )
    )


def make_session(rig, adapter, config):
    return USBSession(
        rig.instance.identity,
        config=config,
        backend_factory=lambda effective: adapter,
        discover=forbidden_observer(),
        revalidate=forbidden_observer(),
    )


def test_field_matrix_covers_complete_configuration():
    expected = {
        field.name
        for field in fields(LibUSBConfig)
    }

    actual = {
        name for name, value in FIELD_VARIANTS
    }

    assert len(FIELD_VARIANTS) == 13
    assert len(actual) == 13
    assert actual == expected


# CFG01, CFG02, CFG03:
# Session establishes the effective configuration.


@pytest.mark.parametrize(
    "custom",
    [False, True],
    ids=["default", "custom"],
)
def test_session_and_backend_share_identity(
    rig, custom
):
    provided = (
        LibUSBConfig(read_timeout_s=0.4)
        if custom
        else None
    )

    created = []

    def factory(effective):
        adapter = fresh(rig, effective)
        created.append((effective, adapter))
        return adapter

    session = USBSession(
        rig.instance.identity,
        config=provided,
        backend_factory=factory,
        discover=forbidden_observer(),
        revalidate=forbidden_observer(),
    )

    assert len(created) == 1

    effective, adapter = created[0]

    assert type(effective) is LibUSBConfig
    assert session.config is effective
    assert adapter.config is effective

    if custom:
        assert effective is provided
    else:
        assert effective == LibUSBConfig()

    assert session.state is SessionState.NEW
    assert adapter.state is BackendState.NEW

    no_usb(rig)

    session.close()

    assert session.cleanup_complete
    assert session.state is SessionState.CLOSED
    assert adapter.state is BackendState.DISPOSED

    no_usb(rig)


def test_backend_default_configuration(rig):
    adapter = fresh(rig)

    assert type(adapter.config) is LibUSBConfig
    assert adapter.config == LibUSBConfig()

    no_usb(rig)


def test_backend_preserves_provided_identity(rig):
    config = LibUSBConfig()

    adapter = fresh(rig, config)

    assert adapter.config is config

    no_usb(rig)


# Strict constructor validation.


@pytest.mark.parametrize("invalid", INVALID_CONFIGS)
def test_backend_rejects_invalid_configuration(
    rig, invalid
):
    with pytest.raises(
        TypeError,
        match="Expected LibUSBConfig",
    ):
        fresh(rig, invalid)

    no_usb(rig)


@pytest.mark.parametrize("invalid", INVALID_CONFIGS)
def test_session_rejects_invalid_before_factory(
    rig, invalid
):
    factory = Mock()

    discover = forbidden_observer()
    revalidate = forbidden_observer()

    with pytest.raises(
        TypeError,
        match="Expected LibUSBConfig",
    ):
        USBSession(
            rig.instance.identity,
            config=invalid,
            backend_factory=factory,
            discover=discover,
            revalidate=revalidate,
        )

    factory.assert_not_called()
    discover.assert_not_called()
    revalidate.assert_not_called()

    no_usb(rig)


# CFG04: every configuration field is frozen.


@pytest.mark.parametrize(
    "field,value",
    FIELD_VARIANTS,
    ids=[name for name, _ in FIELD_VARIANTS],
)
def test_configuration_fields_are_immutable(
    field, value
):
    config = LibUSBConfig()

    before = getattr(config, field)

    with pytest.raises(FrozenInstanceError):
        setattr(config, field, value)

    assert getattr(config, field) == before


# CFG05: equal values do not imply identity.


def test_equal_independent_configuration_rejected(rig):
    config = LibUSBConfig()
    independent = LibUSBConfig()
    assert independent == config
    assert independent is not config
    adapter = fresh(rig, config)
    gate = USBExecutionGate()
    with pytest.raises(USBBackendError, match=MISMATCH):
        adapter.reserve(object(), config=independent, execution_gate=gate)
    assert adapter.state is BackendState.NEW
    assert not adapter.has_local_reference
    assert adapter.config is config
    no_usb(rig)
    owner = object()
    adapter.reserve(owner, config=config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.dispose(owner=owner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        no_usb(rig)


@pytest.mark.parametrize('field,value', FIELD_VARIANTS, ids=[name for name, _ in FIELD_VARIANTS])
def test_every_configuration_divergence_rejected(rig, field, value):
    config = LibUSBConfig()
    divergent = replace(config, **{field: value})
    differences = {item.name for item in fields(LibUSBConfig) if getattr(config, item.name) != getattr(divergent, item.name)}
    assert differences == {field}
    adapter = fresh(rig, config)
    gate = USBExecutionGate()
    rejected_owner = object()
    with pytest.raises(USBBackendError, match=MISMATCH):
        adapter.reserve(rejected_owner, config=divergent, execution_gate=gate)
    assert adapter.state is BackendState.NEW
    assert not adapter.has_local_reference
    assert adapter.config is config
    no_usb(rig)
    accepted_owner = object()
    adapter.reserve(accepted_owner, config=config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        with pytest.raises(USBBackendError):
            adapter.dispose(owner=rejected_owner, permit=permit)
        assert adapter.state is BackendState.NEW
        adapter.dispose(owner=accepted_owner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        no_usb(rig)


@pytest.mark.parametrize('invalid', (None,) + INVALID_CONFIGS)
def test_reservation_rejects_invalid_configuration(rig, invalid):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    with pytest.raises(USBBackendError, match=MISMATCH):
        adapter.reserve(object(), config=invalid, execution_gate=gate)
    assert adapter.state is BackendState.NEW
    owner = object()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.dispose(owner=owner, permit=permit)
        no_usb(rig)


def test_reservation_configuration_is_mandatory(rig):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    with pytest.raises(TypeError):
        adapter.reserve(object(), execution_gate=gate)
    assert adapter.state is BackendState.NEW
    owner = object()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.dispose(owner=owner, permit=permit)
        no_usb(rig)


# CFG06 and CFG07:
# Rejected sessions cannot dispose another backend.


@pytest.mark.parametrize(
    "different_values",
    [False, True],
    ids=["equal-independent", "different-values"],
)
def test_session_rejects_incompatible_factory(
    rig, different_values
):
    config = LibUSBConfig()

    incompatible = (
        LibUSBConfig(read_timeout_s=0.4)
        if different_values
        else LibUSBConfig()
    )

    adapter = fresh(rig, incompatible)

    factory = Mock(return_value=adapter)

    discover = forbidden_observer()
    revalidate = forbidden_observer()

    with pytest.raises(
        USBBackendError,
        match=MISMATCH,
    ):
        USBSession(
            rig.instance.identity,
            config=config,
            backend_factory=factory,
            discover=discover,
            revalidate=revalidate,
        )

    factory.assert_called_once()

    assert factory.call_args.args[0] is config

    discover.assert_not_called()
    revalidate.assert_not_called()

    assert adapter.state is BackendState.NEW
    assert not adapter.has_local_reference
    assert adapter.config is incompatible

    no_usb(rig)

    # Rejection must not consume the reservation.

    valid = make_session(
        rig,
        adapter,
        incompatible,
    )

    valid.close()

    assert valid.cleanup_complete

    no_usb(rig)


@pytest.mark.parametrize(
    "same_config",
    [False, True],
    ids=["divergent-config", "shared-config"],
)
def test_existing_reservation_remains_protected(
    rig, same_config
):
    config = LibUSBConfig()

    adapter = fresh(rig, config)

    first = make_session(
        rig,
        adapter,
        config,
    )

    other_config = (
        config
        if same_config
        else LibUSBConfig()
    )

    with pytest.raises(
        USBBackendError,
        match=UNAVAILABLE,
    ):
        make_session(
            rig,
            adapter,
            other_config,
        )

    assert first.state is SessionState.NEW
    assert adapter.state is BackendState.NEW

    no_usb(rig)

    first.close()

    assert first.cleanup_complete
    assert adapter.state is BackendState.DISPOSED

    no_usb(rig)


@pytest.mark.parametrize('same_config', [False, True], ids=['divergent-config', 'shared-config'])
def test_active_backend_not_disposed_by_rejection(rig, same_config):
    config = LibUSBConfig()
    adapter = fresh(rig, config)
    gate = USBExecutionGate()
    owner = object()
    adapter.reserve(owner, config=config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.select(rig.instance, owner=owner, permit=permit)
        assert adapter.open_handle(owner=owner, permit=permit)
        adapter.verify_descriptors(owner=owner, permit=permit)
        adapter.detach_cdc(owner=owner, permit=permit)
        adapter.claim_data(owner=owner, permit=permit)
        assert adapter.state is BackendState.DATA_CLAIMED
        before = (tuple(rig.core.mock_calls), tuple(rig.util.mock_calls), tuple(rig.libusb1.mock_calls), tuple(rig.device.mock_calls))
        attempted = config if same_config else LibUSBConfig()
        with pytest.raises(USBBackendError, match=UNAVAILABLE):
            make_session(rig, adapter, attempted)
        after = (tuple(rig.core.mock_calls), tuple(rig.util.mock_calls), tuple(rig.libusb1.mock_calls), tuple(rig.device.mock_calls))
        assert after == before
        assert adapter.state is BackendState.DATA_CLAIMED
        assert adapter.has_local_reference
        assert adapter.config is config
        adapter.release_data(owner=owner, permit=permit)
        adapter.restore_cdc(owner=owner, permit=permit)
        adapter.dispose(owner=owner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        rig.util.release_interface.assert_called_once_with(rig.device, 1)
        rig.device.attach_kernel_driver.assert_called_once_with(0)
        rig.util.dispose_resources.assert_called_once_with(rig.device)


# CFG08: public configuration cannot be replaced.


def test_backend_configuration_property_read_only(rig):
    config = LibUSBConfig()
    adapter = fresh(rig, config)
    gate = USBExecutionGate()
    owner = object()
    adapter.reserve(owner, config=config, execution_gate=gate)
    with pytest.raises(AttributeError):
        adapter.config = LibUSBConfig()
    with pytest.raises(AttributeError):
        del adapter.config
    assert adapter.config is config
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.dispose(owner=owner, permit=permit)
        no_usb(rig)


def test_session_configuration_property_read_only(
    rig,
):
    config = LibUSBConfig()

    adapter = fresh(rig, config)

    session = make_session(
        rig,
        adapter,
        config,
    )

    with pytest.raises(AttributeError):
        session.config = LibUSBConfig()

    with pytest.raises(AttributeError):
        del session.config

    assert session.config is config
    assert adapter.config is config

    session.close()

    assert session.cleanup_complete

    no_usb(rig)


# Concurrent reservations with mixed configuration
# identities. Exactly one compatible owner may win.


@pytest.mark.parametrize('round_number', range(10))
def test_concurrent_mixed_configuration_reservations(rig, round_number):
    config = LibUSBConfig()
    adapter = fresh(rig, config)
    gate = USBExecutionGate()
    tokens = [object() for _ in range(8)]
    configurations = [config, LibUSBConfig(), config, LibUSBConfig(read_timeout_s=0.4), config, LibUSBConfig(), config, LibUSBConfig(read_timeout_s=0.5)]
    barrier = Barrier(len(tokens))

    def attempt(index):
        barrier.wait(timeout=10)
        try:
            adapter.reserve(tokens[index], config=configurations[index], execution_gate=gate)
        except USBBackendError:
            return (index, False)
        return (index, True)
    with ThreadPoolExecutor(max_workers=len(tokens)) as executor:
        results = list(executor.map(attempt, range(len(tokens))))
    winners = [index for index, success in results if success]
    assert len(winners) == 1
    winner = winners[0]
    assert configurations[winner] is config
    assert adapter.config is config
    assert adapter.state is BackendState.NEW
    no_usb(rig)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        for index, token in enumerate(tokens):
            if index == winner:
                continue
            with pytest.raises(USBBackendError):
                adapter.dispose(owner=token, permit=permit)
        assert adapter.state is BackendState.NEW
        adapter.dispose(owner=tokens[winner], permit=permit)
        assert adapter.state is BackendState.DISPOSED
        no_usb(rig)
