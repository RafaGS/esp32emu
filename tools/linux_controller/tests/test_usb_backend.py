from dataclasses import replace
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
    PyUSBBackend,
    USBBackendError,
)

from mac3_controller.transports.usb_discovery import (
    discover_usb,
)

from mac3_controller.transports.usb_execution import (
    USBExecutionGate,
)

from test_usb_discovery import make_device


class Descriptor(SimpleNamespace):
    def __iter__(self):
        return iter(self.children)


def endpoint(address, attributes=2, packet=64):
    return SimpleNamespace(
        bEndpointAddress=address,
        bmAttributes=attributes,
        wMaxPacketSize=packet,
    )


def interface(number, cls, subclass, endpoints):
    return Descriptor(
        bInterfaceNumber=number,
        bInterfaceClass=cls,
        bInterfaceSubClass=subclass,
        bAlternateSetting=0,
        children=endpoints,
    )


@pytest.fixture
def rig(tmp_path):
    make_device(tmp_path)

    discovered, = discover_usb(
        sysfs_root=tmp_path
    )

    instance = discovered.instance

    control = interface(
        0, 0x02, 0x02,
        [endpoint(0x82, 3)],
    )

    data = interface(
        1, 0x0A, 0x02,
        [endpoint(0x01), endpoint(0x81)],
    )

    jtag = interface(
        2, 0xFF, 0xFF,
        [endpoint(0x02), endpoint(0x83)],
    )

    configuration = Descriptor(
        bConfigurationValue=1,
        bNumInterfaces=3,
        children=[control, data, jtag],
    )

    device = Mock()

    device.idVendor = instance.identity.vid
    device.idProduct = instance.identity.pid
    device.bus = instance.bus
    device.address = instance.address

    device.port_numbers = tuple(
        int(part)
        for part in instance.topology.split("-", 1)[1].split(".")
    )

    device.serial_number = instance.identity.serial

    device.is_kernel_driver_active.return_value = True

    device.get_active_configuration.return_value = (
        configuration
    )

    core = Mock()
    core.find.return_value = [device]

    util = Mock()
    libusb1 = Mock()

    adapter = PyUSBBackend(
        core=core,
        util=util,
        libusb1=libusb1,
    )
    gate = USBExecutionGate()

    adapter.reserve(
        TEST_OWNER,
        config=adapter.config,
        execution_gate=gate,
    )

    with gate.operation("test") as permit:
        yield SimpleNamespace(
            gate=gate,
            permit=permit,
            adapter=adapter,
            instance=instance,
            device=device,
            core=core,
            util=util,
            libusb1=libusb1,
            configuration=configuration,
            control=control,
            data=data,
            jtag=jtag,
        )


def open_adapter(rig):
    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.open_handle(owner=TEST_OWNER, permit=rig.permit)


def test_initial_state(rig):
    assert rig.adapter.state is BackendState.NEW
    assert not rig.adapter.has_local_reference
    rig.core.find.assert_not_called()


def test_partial_dependencies_rejected():
    with pytest.raises(ValueError):
        PyUSBBackend(core=Mock())


def test_select_does_not_open_handle(rig):
    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.SELECTED
    assert rig.adapter.has_local_reference

    rig.device.is_kernel_driver_active.assert_not_called()
    rig.device.get_active_configuration.assert_not_called()


def test_explicit_libusb1_backend(rig):
    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    rig.libusb1.get_backend.assert_called_once_with()

    rig.core.find.assert_called_once_with(
        find_all=True,
        backend=rig.libusb1.get_backend.return_value,
        idVendor=rig.instance.identity.vid,
        idProduct=rig.instance.identity.pid,
        bus=rig.instance.bus,
        address=rig.instance.address,
    )


def test_backend_unavailable(rig):
    rig.libusb1.get_backend.return_value = None

    with pytest.raises(USBBackendError):
        rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    rig.core.find.assert_not_called()


@pytest.mark.parametrize(
    "attribute,value",
    [
        ("idVendor", 0x1234),
        ("idProduct", 0x5678),
        ("bus", 99),
        ("address", 127),
        ("port_numbers", None),
        ("port_numbers", (99,)),
    ],
)
def test_candidate_mismatch(rig, attribute, value):
    setattr(rig.device, attribute, value)

    with pytest.raises(USBBackendError):
        rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.FAULTED
    rig.device.is_kernel_driver_active.assert_not_called()


def test_no_candidate(rig):
    rig.core.find.return_value = []

    with pytest.raises(USBBackendError):
        rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)


def test_duplicate_candidates(rig):
    rig.core.find.return_value = [
        rig.device,
        rig.device,
    ]

    with pytest.raises(USBBackendError):
        rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)


def test_unauthorized_instance(rig):
    instance = replace(
        rig.instance,
        authorized=False,
    )

    with pytest.raises(USBBackendError):
        rig.adapter.select(instance, owner=TEST_OWNER, permit=rig.permit)

    rig.core.find.assert_not_called()


def test_open_handle(rig):
    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.open_handle(owner=TEST_OWNER, permit=rig.permit) is True
    assert rig.adapter.state is BackendState.OPEN

    rig.device.is_kernel_driver_active.assert_called_once_with(0)


def test_open_driver_inactive(rig):
    rig.device.is_kernel_driver_active.return_value = False

    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.open_handle(owner=TEST_OWNER, permit=rig.permit) is False
    assert rig.adapter.state is BackendState.OPEN


def test_partial_open_retains_reference(rig):
    rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)

    rig.device.is_kernel_driver_active.side_effect = (
        RuntimeError("partial open")
    )

    with pytest.raises(RuntimeError):
        rig.adapter.open_handle(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.FAULTED
    assert rig.adapter.has_local_reference

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.util.dispose_resources.assert_called_once_with(
        rig.device
    )


def test_verify_success(rig):
    open_adapter(rig)

    rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.VERIFIED


def test_serial_mismatch(rig):
    open_adapter(rig)

    rig.device.serial_number = "different"

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.FAULTED


def test_active_configuration_mismatch(rig):
    open_adapter(rig)

    rig.configuration.bConfigurationValue = 2

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_duplicate_endpoint_other_interface(rig):
    open_adapter(rig)

    rig.jtag.children.append(endpoint(0x81))

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_duplicate_interface(rig):
    open_adapter(rig)

    rig.configuration.children.append(rig.data)

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_incomplete_interface_set(rig):
    open_adapter(rig)

    rig.configuration.children.remove(rig.jtag)

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_nonzero_alternate_setting(rig):
    open_adapter(rig)

    rig.data.bAlternateSetting = 1

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


@pytest.mark.parametrize(
    "attribute,value",
    [
        ("bInterfaceClass", 0xFF),
        ("bInterfaceSubClass", 0xFF),
    ],
)
def test_invalid_control_interface(
    rig,
    attribute,
    value,
):
    open_adapter(rig)

    setattr(rig.control, attribute, value)

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_invalid_data_interface(rig):
    open_adapter(rig)

    rig.data.bInterfaceClass = 0xFF

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


@pytest.mark.parametrize(
    "attribute,value",
    [
        ("bmAttributes", 3),
        ("wMaxPacketSize", 512),
        ("bEndpointAddress", 0x84),
    ],
)
def test_invalid_bulk_endpoint(
    rig,
    attribute,
    value,
):
    open_adapter(rig)

    setattr(rig.data.children[1], attribute, value)

    with pytest.raises(USBBackendError):
        rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def test_dispose_success(rig):
    open_adapter(rig)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DISPOSED
    assert not rig.adapter.has_local_reference

    rig.util.dispose_resources.assert_called_once_with(
        rig.device
    )


def test_dispose_idempotent(rig):
    open_adapter(rig)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.util.dispose_resources.assert_called_once()


def test_dispose_failure_preserves_reference(rig):
    open_adapter(rig)

    rig.util.dispose_resources.side_effect = (
        RuntimeError("dispose failed")
    )

    with pytest.raises(RuntimeError):
        rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DISPOSE_FAILED
    assert rig.adapter.has_local_reference

    with pytest.raises(USBBackendError):
        rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.util.dispose_resources.assert_called_once()


@pytest.mark.parametrize(
    "operation",
    [
        "select",
        "open_handle",
        "verify_descriptors",
    ],
)
def test_no_reopening_after_dispose(rig, operation):
    open_adapter(rig)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    with pytest.raises(USBBackendError):
        if operation == "select":
            rig.adapter.select(rig.instance, owner=TEST_OWNER, permit=rig.permit)
        else:
            getattr(rig.adapter, operation)(owner=TEST_OWNER, permit=rig.permit)

    rig.device.is_kernel_driver_active.assert_called_once()


def test_dispose_without_selection(rig):
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DISPOSED
    rig.util.dispose_resources.assert_not_called()


def test_no_destructive_operations(rig):
    open_adapter(rig)

    rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    for name in (
        "reset",
        "set_configuration",
        "set_interface_altsetting",
        "ctrl_transfer",
        "detach_kernel_driver",
        "attach_kernel_driver",
        "read",
        "write",
    ):
        getattr(rig.device, name).assert_not_called()

    rig.util.claim_interface.assert_not_called()
    rig.util.release_interface.assert_not_called()


# D.2-A: explicit interface lifecycle operations.


def verified_adapter(rig):
    open_adapter(rig)
    rig.adapter.verify_descriptors(owner=TEST_OWNER, permit=rig.permit)


def detached_adapter(rig):
    verified_adapter(rig)
    rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)


def claimed_adapter(rig):
    detached_adapter(rig)
    rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)


def released_adapter(rig):
    claimed_adapter(rig)
    rig.adapter.release_data(owner=TEST_OWNER, permit=rig.permit)


def test_detach_control_interface(rig):
    verified_adapter(rig)

    rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.CDC_DETACHED

    rig.device.detach_kernel_driver.assert_called_once_with(0)

    rig.util.claim_interface.assert_not_called()


def test_claim_data_interface(rig):
    detached_adapter(rig)

    rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DATA_CLAIMED

    rig.util.claim_interface.assert_called_once_with(
        rig.device, 1
    )


def test_release_data_interface(rig):
    claimed_adapter(rig)

    rig.adapter.release_data(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DATA_RELEASED

    rig.util.release_interface.assert_called_once_with(
        rig.device, 1
    )


def test_restore_after_release(rig):
    released_adapter(rig)

    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.CDC_RESTORED

    rig.device.attach_kernel_driver.assert_called_once_with(0)


def test_restore_without_claim(rig):
    detached_adapter(rig)

    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.CDC_RESTORED

    rig.device.attach_kernel_driver.assert_called_once_with(0)

    rig.util.claim_interface.assert_not_called()
    rig.util.release_interface.assert_not_called()


def test_complete_interface_lifecycle(rig):
    verified_adapter(rig)

    rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.release_data(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DISPOSED

    rig.device.detach_kernel_driver.assert_called_once_with(0)
    rig.util.claim_interface.assert_called_once_with(
        rig.device, 1
    )
    rig.util.release_interface.assert_called_once_with(
        rig.device, 1
    )
    rig.device.attach_kernel_driver.assert_called_once_with(0)
    rig.util.dispose_resources.assert_called_once_with(
        rig.device
    )


@pytest.mark.parametrize(
    "operation",
    [
        "detach_cdc",
        "claim_data",
        "release_data",
        "restore_cdc",
    ],
)
def test_interface_operations_before_selection(
    rig, operation
):
    with pytest.raises(USBBackendError):
        getattr(rig.adapter, operation)(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.NEW


@pytest.mark.parametrize(
    "operation",
    [
        "claim_data",
        "release_data",
        "restore_cdc",
    ],
)
def test_interface_operations_before_detach(
    rig, operation
):
    verified_adapter(rig)

    with pytest.raises(USBBackendError):
        getattr(rig.adapter, operation)(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.VERIFIED

    rig.util.claim_interface.assert_not_called()
    rig.util.release_interface.assert_not_called()
    rig.device.attach_kernel_driver.assert_not_called()


def test_detach_requires_descriptor_verification(rig):
    open_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.device.detach_kernel_driver.assert_not_called()


def test_detach_not_repeated(rig):
    detached_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.device.detach_kernel_driver.assert_called_once()


def test_claim_not_repeated(rig):
    claimed_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)

    rig.util.claim_interface.assert_called_once()


def test_restore_while_claimed_rejected(rig):
    claimed_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.device.attach_kernel_driver.assert_not_called()


def test_release_not_repeated(rig):
    released_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.release_data(owner=TEST_OWNER, permit=rig.permit)

    rig.util.release_interface.assert_called_once()


def test_restore_not_repeated(rig):
    released_adapter(rig)

    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    with pytest.raises(USBBackendError):
        rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.device.attach_kernel_driver.assert_called_once()


def test_reclaim_after_release_rejected(rig):
    released_adapter(rig)

    with pytest.raises(USBBackendError):
        rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)

    rig.util.claim_interface.assert_called_once()


def test_detach_after_restore_rejected(rig):
    released_adapter(rig)

    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)

    with pytest.raises(USBBackendError):
        rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.device.detach_kernel_driver.assert_called_once()


@pytest.mark.parametrize(
    "stage,operation,owner,method",
    [
        (
            verified_adapter,
            "detach_cdc",
            "device",
            "detach_kernel_driver",
        ),
        (
            detached_adapter,
            "claim_data",
            "util",
            "claim_interface",
        ),
        (
            claimed_adapter,
            "release_data",
            "util",
            "release_interface",
        ),
        (
            released_adapter,
            "restore_cdc",
            "device",
            "attach_kernel_driver",
        ),
    ],
)
def test_interface_operation_failure(
    rig, stage, operation, owner, method
):
    stage(rig)

    mock_operation = getattr(
        getattr(rig, owner), method
    )

    mock_operation.side_effect = RuntimeError(
        "uncertain USB operation"
    )

    with pytest.raises(RuntimeError):
        getattr(rig.adapter, operation)(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.FAULTED
    assert rig.adapter.has_local_reference

    for forbidden in (
        "detach_cdc",
        "claim_data",
        "release_data",
        "restore_cdc",
    ):
        with pytest.raises(USBBackendError):
            getattr(rig.adapter, forbidden)(owner=TEST_OWNER, permit=rig.permit)

    mock_operation.assert_called_once()

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    assert rig.adapter.state is BackendState.DISPOSED

    rig.util.dispose_resources.assert_called_once_with(
        rig.device
    )


def test_uncertain_detach_no_automatic_restore(rig):
    verified_adapter(rig)

    rig.device.detach_kernel_driver.side_effect = (
        RuntimeError("detach uncertain")
    )

    with pytest.raises(RuntimeError):
        rig.adapter.detach_cdc(owner=TEST_OWNER, permit=rig.permit)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.device.attach_kernel_driver.assert_not_called()
    rig.util.claim_interface.assert_not_called()


def test_uncertain_claim_no_explicit_release(rig):
    detached_adapter(rig)

    rig.util.claim_interface.side_effect = (
        RuntimeError("claim uncertain")
    )

    with pytest.raises(RuntimeError):
        rig.adapter.claim_data(owner=TEST_OWNER, permit=rig.permit)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.util.release_interface.assert_not_called()
    rig.device.attach_kernel_driver.assert_not_called()


def test_uncertain_release_no_automatic_restore(rig):
    claimed_adapter(rig)

    rig.util.release_interface.side_effect = (
        RuntimeError("release uncertain")
    )

    with pytest.raises(RuntimeError):
        rig.adapter.release_data(owner=TEST_OWNER, permit=rig.permit)

    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    rig.device.attach_kernel_driver.assert_not_called()


@pytest.mark.parametrize(
    "operation",
    [
        "detach_cdc",
        "claim_data",
        "release_data",
        "restore_cdc",
    ],
)
def test_interface_operations_after_dispose(
    rig, operation
):
    verified_adapter(rig)
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    with pytest.raises(USBBackendError):
        getattr(rig.adapter, operation)(owner=TEST_OWNER, permit=rig.permit)

    rig.device.detach_kernel_driver.assert_not_called()
    rig.util.claim_interface.assert_not_called()
    rig.util.release_interface.assert_not_called()
    rig.device.attach_kernel_driver.assert_not_called()


def test_interface_lifecycle_no_forbidden_operations(rig):
    released_adapter(rig)
    rig.adapter.restore_cdc(owner=TEST_OWNER, permit=rig.permit)
    rig.adapter.dispose(owner=TEST_OWNER, permit=rig.permit)

    for name in (
        "reset",
        "set_configuration",
        "set_interface_altsetting",
        "ctrl_transfer",
        "read",
        "write",
    ):
        getattr(rig.device, name).assert_not_called()


TEST_OWNER = object()
