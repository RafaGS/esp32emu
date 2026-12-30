"""Integrated USB lifecycle tests.

Real session, backend, execution gate, ownership ledger,
discovery and revalidation.

Only external USB operations and sysfs are simulated.
"""

from threading import current_thread
from types import SimpleNamespace
from unittest.mock import Mock

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
    PyUSBBackend,
)
from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
)
from mac3_controller.transports.usb_discovery import (
    discover_usb,
)
from mac3_controller.transports.usb_execution import (
    ExecutionState,
)
from mac3_controller.transports.usb_ownership import (
    ResourceState,
    USBResource,
)
from mac3_controller.transports.usb_revalidation import (
    USBDriverState,
    driver_signature,
    revalidate_usb,
)
from mac3_controller.transports.usb_session import (
    SessionState,
    USBSession,
)

from test_usb_discovery import make_device
from test_usb_backend import Descriptor, endpoint, interface


class ExternalUSB:
    """Stateful simulation of the external USB boundary."""

    def __init__(self, root):
        self.root = root
        self.path = make_device(root)
        self.config = LibUSBConfig()

        self.original, = discover_usb(
            self.config,
            sysfs_root=root,
        )

        self.instance = self.original.instance

        self.links = {
            number: (
                self.path
                / f"{self.path.name}:1.{number}"
                / "driver"
            )
            for number in (0, 1)
        }

        self.cdc = root / "_drivers" / "cdc_acm"
        self.usbfs = root / "_drivers" / "usbfs"
        self.usbfs.mkdir()

        self.events = []
        self.hooks = {}
        self.handle_open = False
        self.claimed = False
        self.disposed = False

        self.configuration = Descriptor(
            bConfigurationValue=1,
            bNumInterfaces=3,
            children=[
                interface(
                    0, 0x02, 0x02,
                    [endpoint(0x82, 3)],
                ),
                interface(
                    1, 0x0A, 0x02,
                    [endpoint(0x01), endpoint(0x81)],
                ),
                interface(
                    2, 0xFF, 0xFF,
                    [endpoint(0x02), endpoint(0x83)],
                ),
            ],
        )

        self.device = Mock()
        self.device.idVendor = self.instance.identity.vid
        self.device.idProduct = self.instance.identity.pid
        self.device.serial_number = self.instance.identity.serial
        self.device.bus = self.instance.bus
        self.device.address = self.instance.address

        self.device.port_numbers = tuple(
            int(part)
            for part in self.instance.topology
            .split("-", 1)[1].split(".")
        )

        self.core = Mock()
        self.util = Mock()
        self.libusb1 = Mock()

        self.native_backend = object()

        self.libusb1.get_backend.return_value = (
            self.native_backend
        )

        self.core.find.side_effect = self.find

        self.device.is_kernel_driver_active.side_effect = (
            self.open_handle
        )

        self.device.get_active_configuration.side_effect = (
            self.get_configuration
        )

        self.device.detach_kernel_driver.side_effect = (
            self.detach
        )

        self.device.attach_kernel_driver.side_effect = (
            self.restore
        )

        self.util.claim_interface.side_effect = self.claim
        self.util.release_interface.side_effect = self.release

        self.util.dispose_resources.side_effect = (
            self.dispose
        )

    def record(self, name):
        self.events.append((name, current_thread()))

        hook = self.hooks.get(name)

        if hook is not None:
            hook()

    def drivers(self):
        current, = discover_usb(
            self.config,
            sysfs_root=self.root,
        )

        return dict(driver_signature(current))

    def assert_drivers(self, control, data):
        assert self.drivers() == {
            0: control,
            1: data,
            2: None,
        }

    def find(self, **kwargs):
        self.record("find")

        assert kwargs["backend"] is self.native_backend
        assert kwargs["find_all"] is True

        assert kwargs["idVendor"] == self.instance.identity.vid
        assert kwargs["idProduct"] == self.instance.identity.pid
        assert kwargs["bus"] == self.instance.bus
        assert kwargs["address"] == self.instance.address

        assert not self.disposed

        return [self.device]

    def open_handle(self, number):
        self.record("open_handle")

        assert number == 0
        assert not self.handle_open
        assert not self.disposed

        self.assert_drivers("cdc_acm", "cdc_acm")

        self.handle_open = True

        return True

    def get_configuration(self):
        self.record("verify_descriptors")

        assert self.handle_open
        assert not self.disposed

        return self.configuration

    def detach(self, number):
        self.record("detach_cdc")

        assert number == 0
        assert self.handle_open

        self.assert_drivers("cdc_acm", "cdc_acm")

        self.links[0].unlink()
        self.links[1].unlink()

    def claim(self, device, number):
        self.record("claim_data")

        assert device is self.device
        assert number == 1
        assert self.handle_open
        assert not self.claimed

        self.assert_drivers(None, None)

        self.links[1].symlink_to(self.usbfs)

        self.claimed = True

    def release(self, device, number):
        self.record("release_data")

        assert device is self.device
        assert number == 1
        assert self.handle_open
        assert self.claimed

        self.assert_drivers(None, "usbfs")

        self.links[1].unlink()

        self.claimed = False

    def restore(self, number):
        self.record("restore_cdc")

        assert number == 0
        assert self.handle_open
        assert not self.claimed

        self.assert_drivers(None, None)

        self.links[0].symlink_to(self.cdc)
        self.links[1].symlink_to(self.cdc)

    def dispose(self, device):
        self.record("dispose")

        assert device is self.device
        assert not self.disposed

        # Local disposal does not imply CDC restoration.
        # Model only disposal of this simulated local handle.
        self.handle_open = False
        self.disposed = True

    def names(self):
        return [name for name, _ in self.events]

    def assert_no_forbidden_calls(self):
        for name in (
            "reset",
            "set_configuration",
            "set_interface_altsetting",
            "ctrl_transfer",
            "read",
            "write",
        ):
            getattr(self.device, name).assert_not_called()


@pytest.fixture
def integrated(tmp_path):
    external = ExternalUSB(tmp_path)

    backend = PyUSBBackend(
        external.config,
        core=external.core,
        util=external.util,
        libusb1=external.libusb1,
    )

    session = USBSession(
        external.instance.identity,
        external.config,
        sysfs_root=tmp_path,
        backend_factory=lambda config: backend,
    )

    result = SimpleNamespace(
        external=external,
        backend=backend,
        session=session,
        gate=session._execution_gate,
        owner=session._owner,
    )

    yield result

    external.assert_no_forbidden_calls()


OPEN_EVENTS = [
    "find",
    "open_handle",
    "verify_descriptors",
    "detach_cdc",
    "claim_data",
]

CLOSE_EVENTS = [
    "release_data",
    "restore_cdc",
    "dispose",
]


def assert_acquired(rig):
    assert rig.session.state is SessionState.ACQUIRED
    assert rig.backend.state is BackendState.DATA_CLAIMED
    assert rig.session.ledger.ready_candidate

    for resource in USBResource:
        assert (
            rig.session.ledger.state(resource)
            is ResourceState.ACQUIRED
        )

    rig.external.assert_drivers(None, "usbfs")

    assert rig.external.handle_open
    assert rig.external.claimed
    assert not rig.external.disposed

    assert rig.gate.snapshot().state is ExecutionState.IDLE


def assert_closed(rig):
    assert rig.session.state is SessionState.CLOSED
    assert rig.backend.state is BackendState.DISPOSED

    assert rig.session.cleanup_complete
    assert rig.session.ledger.cleanup_complete

    for resource in USBResource:
        assert (
            rig.session.ledger.state(resource)
            is ResourceState.NOT_ACQUIRED
        )

    rig.external.assert_drivers("cdc_acm", "cdc_acm")

    assert not rig.external.handle_open
    assert not rig.external.claimed
    assert rig.external.disposed
    assert not rig.backend.has_local_reference

    assert rig.gate.snapshot().state is ExecutionState.IDLE


def test_construction_is_inert(integrated):
    rig = integrated

    assert rig.session.state is SessionState.NEW
    assert rig.backend.state is BackendState.NEW
    assert rig.session.ledger is None

    assert rig.gate.snapshot().state is ExecutionState.UNBOUND

    assert rig.backend.config is rig.session.config
    assert rig.backend._reservation.owner is rig.owner

    assert (
        rig.backend._reservation.execution_gate
        is rig.gate
    )

    assert not rig.external.events

    for mock in (
        rig.external.core,
        rig.external.util,
        rig.external.device,
        rig.external.libusb1,
    ):
        assert not mock.mock_calls

    rig.external.assert_drivers("cdc_acm", "cdc_acm")


def test_complete_lifecycle(integrated):
    rig = integrated

    rig.session.open()

    assert_acquired(rig)
    assert rig.external.names() == OPEN_EVENTS

    rig.session.close()

    assert_closed(rig)

    assert rig.external.names() == (
        OPEN_EVENTS + CLOSE_EVENTS
    )

    assert all(
        thread is current_thread()
        for _, thread in rig.external.events
    )

    rig.external.util.dispose_resources.assert_called_once_with(
        rig.external.device
    )


def test_driver_revalidation_is_real(integrated):
    rig = integrated

    revalidate_usb(
        rig.external.original,
        rig.external.config,
        USBDriverState.INITIAL,
        sysfs_root=rig.external.root,
    )

    rig.session.open()

    revalidate_usb(
        rig.external.original,
        rig.external.config,
        USBDriverState.CLAIMED,
        sysfs_root=rig.external.root,
    )

    rig.session.close()

    revalidate_usb(
        rig.external.original,
        rig.external.config,
        USBDriverState.RESTORED,
        sysfs_root=rig.external.root,
    )

    assert_closed(rig)


def test_close_is_idempotent(integrated):
    rig = integrated

    rig.session.open()
    rig.session.close()

    assert_closed(rig)

    before = tuple(rig.external.events)
    ledger_before = rig.session.ledger.events

    for _ in range(3):
        rig.session.close()

    assert tuple(rig.external.events) == before
    assert rig.session.ledger.events == ledger_before

    assert_closed(rig)

    rig.external.util.dispose_resources.assert_called_once()


def test_backend_contexts_and_permit_identity(integrated):
    rig = integrated

    observed = []

    def observe(expected_public, expected_backend):
        snapshot = rig.gate.snapshot()

        assert snapshot.state is ExecutionState.BUSY
        assert snapshot.operation == expected_public
        assert snapshot.backend_operation == expected_backend

        with rig.gate._lock:
            permit = rig.gate._permit
            owner_thread = rig.gate._owner_thread

        assert permit is not None
        assert owner_thread is current_thread()

        observed.append(
            (expected_public, expected_backend, permit)
        )

    mapping = {
        "find": ("open", "select"),
        "open_handle": ("open", "open_handle"),
        "verify_descriptors": ("open", "verify_descriptors"),
        "detach_cdc": ("open", "detach_cdc"),
        "claim_data": ("open", "claim_data"),
        "release_data": ("close", "release_data"),
        "restore_cdc": ("close", "restore_cdc"),
        "dispose": ("close", "dispose"),
    }

    for name, arguments in mapping.items():
        rig.external.hooks[name] = (
            lambda args=arguments: observe(*args)
        )

    rig.session.open()
    rig.session.close()

    assert_closed(rig)

    assert len(observed) == 8

    open_permits = [
        permit
        for public, _, permit in observed
        if public == "open"
    ]

    close_permits = [
        permit
        for public, _, permit in observed
        if public == "close"
    ]

    assert len(open_permits) == 5
    assert len(close_permits) == 3

    assert all(
        permit is open_permits[0]
        for permit in open_permits
    )

    assert all(
        permit is close_permits[0]
        for permit in close_permits
    )

    assert open_permits[0] is not close_permits[0]

    assert rig.gate.snapshot().operation is None
    assert rig.gate.snapshot().backend_operation is None
