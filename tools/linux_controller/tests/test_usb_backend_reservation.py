"""Permanent tests for immutable backend reservation.

No real USB access. All PyUSB dependencies are injected mocks.
"""

from dataclasses import FrozenInstanceError
from queue import Queue
from threading import Barrier, Thread
from unittest.mock import Mock

import pytest

from mac3_controller.transports.usb_backend import (
    BackendState,
    PyUSBBackend,
    USBBackendError,
)
from mac3_controller.transports.usb_configuration import (
    LibUSBConfig,
)
from mac3_controller.transports.usb_discovery import (
    USBIdentity,
)
from mac3_controller.transports.usb_execution import (
    ExecutionState,
    USBExecutionError,
    USBExecutionGate,
)
from mac3_controller.transports.usb_session import (
    SessionState,
    USBSession,
)


class GateSubclass(USBExecutionGate):
    pass


def make_backend(config=None):
    if config is None:
        config = LibUSBConfig()

    core = Mock(name="core")
    util = Mock(name="util")
    libusb1 = Mock(name="libusb1")

    backend = PyUSBBackend(
        config,
        core=core,
        util=util,
        libusb1=libusb1,
    )

    return backend, config, (core, util, libusb1)


def assert_no_usb(dependencies):
    for dependency in dependencies:
        assert dependency.mock_calls == []


def assert_unbound(gate):
    snapshot = gate.snapshot()

    assert snapshot.state is ExecutionState.UNBOUND
    assert snapshot.operation is None
    assert snapshot.backend_operation is None


def assert_reservation(backend, owner, config, gate):
    reservation = backend._reservation

    assert reservation is not None
    assert reservation.owner is owner
    assert reservation.config is config
    assert reservation.execution_gate is gate
    assert backend.config is config

    return reservation


def test_initial_unreserved_state():
    backend, config, dependencies = make_backend()

    assert backend._reservation is None
    assert backend.config is config
    assert backend.state is BackendState.NEW
    assert backend.instance is None
    assert not backend.has_local_reference

    assert_no_usb(dependencies)


@pytest.mark.parametrize(
    "invalid_gate",
    [
        None,
        object(),
        True,
        0,
        "gate",
        Mock(spec=USBExecutionGate),
    ],
    ids=[
        "none",
        "object",
        "bool",
        "integer",
        "string",
        "mock-spec",
    ],
)
def test_invalid_gate_type_rejected(invalid_gate):
    backend, config, dependencies = make_backend()
    owner = object()

    with pytest.raises(TypeError, match="^Expected USBExecutionGate$"):
        backend.reserve(
            owner,
            config=config,
            execution_gate=invalid_gate,
        )

    assert backend._reservation is None
    assert backend.state is BackendState.NEW
    assert not backend.has_local_reference

    assert_no_usb(dependencies)

    # Rejection must not consume the reservation.
    gate = USBExecutionGate()

    backend.reserve(
        owner,
        config=config,
        execution_gate=gate,
    )

    assert_reservation(
        backend, owner, config, gate
    )
    assert_unbound(gate)
    assert_no_usb(dependencies)


def test_gate_subclass_rejected():
    backend, config, dependencies = make_backend()
    gate = GateSubclass()

    with pytest.raises(TypeError, match="^Expected USBExecutionGate$"):
        backend.reserve(
            object(),
            config=config,
            execution_gate=gate,
        )

    assert backend._reservation is None
    assert backend.state is BackendState.NEW

    assert_unbound(gate)
    assert_no_usb(dependencies)


def test_execution_gate_argument_is_mandatory():
    backend, config, dependencies = make_backend()

    with pytest.raises(TypeError):
        backend.reserve(
            object(),
            config=config,
        )

    assert backend._reservation is None
    assert backend.state is BackendState.NEW

    assert_no_usb(dependencies)


def test_reservation_preserves_all_identities():
    backend, config, dependencies = make_backend()

    owner = object()
    gate = USBExecutionGate()

    backend.reserve(
        owner,
        config=config,
        execution_gate=gate,
    )

    assert_reservation(
        backend, owner, config, gate
    )

    assert backend.state is BackendState.NEW
    assert backend.instance is None
    assert not backend.has_local_reference

    assert_unbound(gate)
    assert_no_usb(dependencies)


@pytest.mark.parametrize(
    "field",
    ["owner", "config", "execution_gate"],
)
def test_reservation_record_is_immutable(field):
    backend, config, dependencies = make_backend()

    owner = object()
    gate = USBExecutionGate()

    backend.reserve(
        owner,
        config=config,
        execution_gate=gate,
    )

    reservation = assert_reservation(
        backend, owner, config, gate
    )

    with pytest.raises(FrozenInstanceError):
        setattr(reservation, field, object())

    assert assert_reservation(
        backend, owner, config, gate
    ) is reservation

    assert_unbound(gate)
    assert_no_usb(dependencies)


def test_session_and_backend_share_exact_gate():
    backend, config, dependencies = make_backend()

    discover = Mock(name="discover")
    revalidate = Mock(name="revalidate")

    identity = USBIdentity(
        vid=config.vid,
        pid=config.pid,
        serial="simulated-device",
    )

    session = USBSession(
        identity,
        config,
        backend_factory=lambda effective: backend,
        discover=discover,
        revalidate=revalidate,
    )

    assert session.state is SessionState.NEW
    assert backend.state is BackendState.NEW

    gate = session._execution_gate

    assert_reservation(
        backend,
        session._owner,
        config,
        gate,
    )

    assert session.config is config
    assert_unbound(gate)

    discover.assert_not_called()
    revalidate.assert_not_called()
    assert_no_usb(dependencies)

    session.close()

    assert session.state is SessionState.CLOSED
    assert session.cleanup_complete
    assert backend.state is BackendState.DISPOSED

    assert gate.snapshot().state is ExecutionState.IDLE

    discover.assert_not_called()
    revalidate.assert_not_called()
    assert_no_usb(dependencies)


@pytest.mark.parametrize(
    "round_number",
    range(1, 21),
    ids=[f"round-{n:02d}" for n in range(1, 21)],
)
def test_concurrent_independent_gate_reservations(
    round_number,
):
    backend, config, dependencies = make_backend()

    count = 8

    owners = [object() for _ in range(count)]
    gates = [USBExecutionGate() for _ in range(count)]

    barrier = Barrier(count, timeout=5)
    results = Queue()

    def contender(index):
        try:
            barrier.wait()

            backend.reserve(
                owners[index],
                config=config,
                execution_gate=gates[index],
            )

        except USBBackendError as exc:
            results.put((index, "rejected", exc))

        except BaseException as exc:
            results.put((index, "unexpected", exc))

        else:
            results.put((index, "accepted", None))

    threads = [
        Thread(
            target=contender,
            args=(index,),
            name=f"reservation-{round_number}-{index}",
            daemon=True,
        )
        for index in range(count)
    ]

    for thread in threads:
        thread.start()

    for thread in threads:
        thread.join(timeout=10)

    assert all(
        not thread.is_alive()
        for thread in threads
    ), "Reservation thread failed to terminate"

    observed = [
        results.get(timeout=1)
        for _ in range(count)
    ]

    assert results.empty()

    assert sorted(
        index for index, _, _ in observed
    ) == list(range(count))

    unexpected = [
        result
        for result in observed
        if result[1] == "unexpected"
    ]

    assert not unexpected, unexpected

    winners = [
        index
        for index, status, _ in observed
        if status == "accepted"
    ]

    losers = [
        index
        for index, status, _ in observed
        if status == "rejected"
    ]

    assert len(winners) == 1
    assert len(losers) == 7

    winner = winners[0]
    winning_owner = owners[winner]
    winning_gate = gates[winner]

    reservation = assert_reservation(
        backend,
        winning_owner,
        config,
        winning_gate,
    )

    assert backend.state is BackendState.NEW
    assert backend.instance is None
    assert not backend.has_local_reference

    # Reservation itself must not establish affinity.
    for gate in gates:
        assert_unbound(gate)

    assert_no_usb(dependencies)

    # Rejected reservations cannot replace any component.
    for index in losers:
        with pytest.raises(USBBackendError):
            backend.reserve(
                owners[index],
                config=config,
                execution_gate=gates[index],
            )

        assert assert_reservation(
            backend,
            winning_owner,
            config,
            winning_gate,
        ) is reservation

        assert_unbound(gates[index])

    # The winning gate remains unbound until operation.
    assert_unbound(winning_gate)

    with winning_gate.operation("test") as permit:
        before = winning_gate.snapshot()

        # Losing owners cannot use the winning permit.
        for index in losers:
            with pytest.raises(USBBackendError):
                backend.dispose(
                    owner=owners[index],
                    permit=permit,
                )

            assert winning_gate.snapshot() == before
            assert backend.state is BackendState.NEW
            assert backend._reservation is reservation

        # Losing gates cannot authorize the winning owner.
        for index in losers:
            with gates[index].operation("test") as foreign:
                foreign_before = gates[index].snapshot()

                with pytest.raises(USBExecutionError):
                    backend.dispose(
                        owner=winning_owner,
                        permit=foreign,
                    )

                assert (
                    gates[index].snapshot()
                    == foreign_before
                )

                assert winning_gate.snapshot() == before
                assert backend.state is BackendState.NEW
                assert backend._reservation is reservation

        assert_no_usb(dependencies)

        # Only the winning association may dispose.
        backend.dispose(
            owner=winning_owner,
            permit=permit,
        )

        assert backend.state is BackendState.DISPOSED
        assert winning_gate.snapshot() == before

    assert (
        winning_gate.snapshot().state
        is ExecutionState.IDLE
    )

    assert backend._reservation is reservation
    assert not backend.has_local_reference

    # No selected device existed, so even disposal
    # must not access the mocked USB dependencies.
    assert_no_usb(dependencies)
