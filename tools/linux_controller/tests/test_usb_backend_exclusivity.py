"""Exclusive backend ownership.

Real PyUSBBackend with simulated USB dependencies.
No physical USB device is accessed.
"""

from concurrent.futures import ThreadPoolExecutor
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

from mac3_controller.transports.usb_session import (
    SessionState,
    USBSession,
)

from test_usb_backend import rig


OPERATIONS = (
    "select",
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
    "release_data",
    "restore_cdc",
    "dispose",
)


def fresh(rig):
    return PyUSBBackend(
        core=rig.core,
        util=rig.util,
        libusb1=rig.libusb1,
    )


def usb_calls(rig):
    return (
        tuple(rig.core.mock_calls),
        tuple(rig.util.mock_calls),
        tuple(rig.libusb1.mock_calls),
        tuple(rig.device.mock_calls),
    )


def no_usb(rig):
    assert usb_calls(rig) == ((), (), (), ())


def make_session(rig, adapter):
    # Discovery and revalidation are simulated.
    # Backend lifecycle operations are real.
    from mac3_controller.transports.usb_discovery import (
        discover_usb,
    )

    # Do not call discover_usb here.
    # The original device is supplied by the fixture
    # or by a synthetic sysfs inventory in the test.
    return USBSession(
        rig.instance.identity, config=adapter.config,
        backend_factory=lambda config: adapter,
    )


def invoke(rig, adapter, operation, **kwargs):
    args = (
        (rig.instance,)
        if operation == "select"
        else ()
    )

    return getattr(adapter, operation)(
        *args, **kwargs
    )


def test_reservation_has_no_usb_effect(rig):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    adapter.reserve(object(), config=adapter.config, execution_gate=gate)
    assert adapter.state is BackendState.NEW
    assert not adapter.has_local_reference
    no_usb(rig)


def test_none_owner_rejected(rig):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    with pytest.raises(USBBackendError):
        adapter.reserve(None, config=adapter.config, execution_gate=gate)
    adapter.reserve(object(), config=adapter.config, execution_gate=gate)
    no_usb(rig)


@pytest.mark.parametrize('same_owner', [True, False])
def test_second_reservation_rejected(rig, same_owner):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    owner = object()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    with pytest.raises(USBBackendError):
        adapter.reserve(owner if same_owner else object(), config=adapter.config, execution_gate=gate)
    assert adapter.state is BackendState.NEW
    no_usb(rig)


@pytest.mark.parametrize('round_number', range(10))
def test_concurrent_reservations(rig, round_number):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    barrier = Barrier(8)
    owners = [object() for _ in range(8)]

    def reserve(owner):
        barrier.wait(timeout=10)
        try:
            adapter.reserve(owner, config=adapter.config, execution_gate=gate)
        except USBBackendError:
            return False
        return True
    with ThreadPoolExecutor(max_workers=8) as pool:
        results = list(pool.map(reserve, owners))
    assert sum(results) == 1
    winner = owners[results.index(True)]
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        for owner in owners:
            if owner is winner:
                continue
            with pytest.raises(USBBackendError):
                adapter.dispose(owner=owner, permit=permit)
        assert adapter.state is BackendState.NEW
        adapter.dispose(owner=winner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        no_usb(rig)


@pytest.mark.parametrize('operation', OPERATIONS)
@pytest.mark.parametrize('reserved', [False, True])
def test_unauthorized_operations(rig, operation, reserved):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    if reserved:
        adapter.reserve(object(), config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        with pytest.raises(USBBackendError, match='Unauthorized'):
            invoke(rig, adapter, operation, owner=object(), permit=permit)
        assert adapter.state is BackendState.NEW
        assert not adapter.has_local_reference
        no_usb(rig)


@pytest.mark.parametrize('operation', OPERATIONS)
def test_owner_argument_is_mandatory(rig, operation):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        with pytest.raises(TypeError):
            invoke(rig, adapter, operation, permit=permit)
        assert adapter.state is BackendState.NEW
        no_usb(rig)


@pytest.mark.parametrize('target', ['selected', 'active', 'disposed', 'faulted'])
def test_used_backend_cannot_be_reserved(rig, target):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    owner = object()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        if target == 'faulted':
            primary = RuntimeError('selection failed')
            rig.core.find.side_effect = primary
            with pytest.raises(RuntimeError) as caught:
                adapter.select(rig.instance, owner=owner, permit=permit)
            assert caught.value is primary
        else:
            adapter.select(rig.instance, owner=owner, permit=permit)
            if target == 'active':
                adapter.open_handle(owner=owner, permit=permit)
                adapter.verify_descriptors(owner=owner, permit=permit)
                adapter.detach_cdc(owner=owner, permit=permit)
                adapter.claim_data(owner=owner, permit=permit)
            elif target == 'disposed':
                adapter.dispose(owner=owner, permit=permit)
        state = adapter.state
        before = usb_calls(rig)
        with pytest.raises(USBBackendError):
            adapter.reserve(object(), config=adapter.config, execution_gate=gate)
        assert adapter.state is state
        assert usb_calls(rig) == before
        if target == 'active':
            adapter.release_data(owner=owner, permit=permit)
            adapter.restore_cdc(owner=owner, permit=permit)
        adapter.dispose(owner=owner, permit=permit)


@pytest.mark.parametrize('operation', OPERATIONS)
def test_foreign_operation_cannot_damage_active_owner(rig, operation):
    adapter = fresh(rig)
    gate = USBExecutionGate()
    owner = object()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        adapter.select(rig.instance, owner=owner, permit=permit)
        adapter.open_handle(owner=owner, permit=permit)
        adapter.verify_descriptors(owner=owner, permit=permit)
        adapter.detach_cdc(owner=owner, permit=permit)
        adapter.claim_data(owner=owner, permit=permit)
        before = usb_calls(rig)
        with pytest.raises(USBBackendError, match='Unauthorized'):
            invoke(rig, adapter, operation, owner=object(), permit=permit)
        assert adapter.state is BackendState.DATA_CLAIMED
        assert adapter.has_local_reference
        assert usb_calls(rig) == before
        adapter.release_data(owner=owner, permit=permit)
        adapter.restore_cdc(owner=owner, permit=permit)
        adapter.dispose(owner=owner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        rig.util.dispose_resources.assert_called_once_with(rig.device)


def test_shared_factory_rejected_before_open(rig):
    adapter = fresh(rig)
    factory = Mock(return_value=adapter)

    first = USBSession(
        rig.instance.identity,
        config=adapter.config,
        backend_factory=factory,
    )

    with pytest.raises(USBBackendError):
        USBSession(
            rig.instance.identity,
            config=adapter.config,
            backend_factory=factory,
        )

    assert adapter.state is BackendState.NEW
    no_usb(rig)

    first.close()

    assert first.cleanup_complete
    assert adapter.state is BackendState.DISPOSED

    no_usb(rig)


def test_shared_factory_rejected_while_active(
    rig, tmp_path
):
    from test_usb_discovery import make_device

    from mac3_controller.transports.usb_discovery import (
        discover_usb,
    )

    # The original backend fixture has its own
    # synthetic sysfs tree. Create a separate one
    # for the session integration test.
    root = tmp_path / "session_sysfs"
    root.mkdir()

    make_device(root)

    original, = discover_usb(sysfs_root=root)

    # Synchronize the simulated USB descriptor
    # identity with the synthetic session instance.
    instance = original.instance

    rig.device.idVendor = instance.identity.vid
    rig.device.idProduct = instance.identity.pid
    rig.device.serial_number = instance.identity.serial
    rig.device.bus = instance.bus
    rig.device.address = instance.address
    rig.device.port_numbers = tuple(
        int(part)
        for part in instance.topology.split("-", 1)[1]
        .split(".")
    )

    adapter = fresh(rig)

    revalidate = Mock(return_value=original)

    first = USBSession(
        instance.identity, config=adapter.config,
        sysfs_root=root,
        backend_factory=lambda config: adapter,
        discover=Mock(return_value=(original,)),
        revalidate=revalidate,
    )

    first.open()

    assert first.state is SessionState.ACQUIRED
    assert adapter.state is BackendState.DATA_CLAIMED

    before = usb_calls(rig)
    observations = tuple(revalidate.mock_calls)

    with pytest.raises(USBBackendError):
        USBSession(
            instance.identity, config=adapter.config,
            sysfs_root=root,
            backend_factory=lambda config: adapter,
            discover=Mock(
                side_effect=AssertionError(
                    "Foreign discovery forbidden"
                )
            ),
            revalidate=Mock(
                side_effect=AssertionError(
                    "Foreign revalidation forbidden"
                )
            ),
        )

    assert first.state is SessionState.ACQUIRED
    assert adapter.state is BackendState.DATA_CLAIMED
    assert adapter.has_local_reference
    assert usb_calls(rig) == before
    assert tuple(revalidate.mock_calls) == observations

    first.close()

    assert first.cleanup_complete
    assert first.state is SessionState.CLOSED
    assert adapter.state is BackendState.DISPOSED

    rig.util.release_interface.assert_called_once_with(
        rig.device, 1
    )

    rig.device.attach_kernel_driver.assert_called_once_with(
        0
    )

    rig.util.dispose_resources.assert_called_once_with(
        rig.device
    )


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt],
)
def test_factory_failure_preserves_exception(
    rig, exception_type
):
    primary = exception_type("factory failed")

    factory = Mock(side_effect=primary)

    with pytest.raises(exception_type) as caught:
        USBSession(
            rig.instance.identity,
            backend_factory=factory,
        )

    assert caught.value is primary

    no_usb(rig)


@pytest.mark.parametrize(
    "exception_type",
    [RuntimeError, KeyboardInterrupt],
)
def test_reservation_failure_preserves_exception(
    rig, exception_type
):
    from mac3_controller.transports.usb_configuration import LibUSBConfig

    adapter = Mock()
    adapter.config = LibUSBConfig()

    primary = exception_type("reservation failed")

    adapter.reserve.side_effect = primary

    with pytest.raises(exception_type) as caught:
        USBSession(
            rig.instance.identity, config=adapter.config,
            backend_factory=lambda config: adapter,
        )

    assert caught.value is primary

    adapter.reserve.assert_called_once()
    assert adapter.reserve.call_args.kwargs['config'] is adapter.config
    adapter.dispose.assert_not_called()
    adapter.select.assert_not_called()
    adapter.open_handle.assert_not_called()

    no_usb(rig)


def test_closed_session_cannot_transfer_backend(rig):
    adapter = fresh(rig)

    session = make_session(rig, adapter)

    session.close()
    session.close()

    with pytest.raises(USBBackendError):
        make_session(rig, adapter)

    assert adapter.state is BackendState.DISPOSED

    no_usb(rig)


def test_owner_identity_not_equality(rig):

    class EqualToken:

        def __eq__(self, other):
            return True
    adapter = fresh(rig)
    gate = USBExecutionGate()
    owner = EqualToken()
    foreign = EqualToken()
    adapter.reserve(owner, config=adapter.config, execution_gate=gate)
    assert gate.snapshot().state is ExecutionState.UNBOUND
    with gate.operation('test') as permit:
        with pytest.raises(USBBackendError):
            adapter.dispose(owner=foreign, permit=permit)
        adapter.dispose(owner=owner, permit=permit)
        assert adapter.state is BackendState.DISPOSED
        no_usb(rig)


def test_concurrent_session_construction(rig):
    adapter = fresh(rig)
    barrier = Barrier(8)

    def construct(index):
        barrier.wait(timeout=10)

        try:
            return make_session(rig, adapter)
        except USBBackendError:
            return None

    with ThreadPoolExecutor(max_workers=8) as pool:
        sessions = list(
            pool.map(construct, range(8))
        )

    accepted = [
        session
        for session in sessions
        if session is not None
    ]

    assert len(accepted) == 1

    assert adapter.state is BackendState.NEW

    no_usb(rig)

    accepted[0].close()

    assert accepted[0].cleanup_complete
    assert adapter.state is BackendState.DISPOSED

    no_usb(rig)
