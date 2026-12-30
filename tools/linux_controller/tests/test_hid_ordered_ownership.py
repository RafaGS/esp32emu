import random

import pytest

from mac3_controller.core.hid_ordered_ownership import (
    HIDOrderedOwnership,
    MAX_QUEUED_EDGES,
)
from mac3_controller.core.hid_ownership import (
    HIDOwnershipError,
    HIDTransition,
)
from mac3_controller.core.hid_protocol import (
    HIDOperation as H,
    MAX_HELD,
)


def ack(model, operation, usage):
    transition = model.next_transition()

    assert transition is not None
    assert transition.operation is operation
    assert transition.usage == usage

    model.complete(transition, acknowledged=True)
    return transition


def drain(model):
    result = []

    while True:
        transition = model.next_transition()

        if transition is None:
            break

        result.append(
            (transition.operation, transition.usage)
        )

        model.complete(transition, acknowledged=True)

        assert len(model.confirmed) <= MAX_HELD

    assert model.synchronized
    return result


def test_initial_state():
    model = HIDOrderedOwnership()

    assert model.capacity == MAX_QUEUED_EDGES
    assert model.queued_count == 0
    assert model.synchronized
    assert model.next_transition() is None


@pytest.mark.parametrize(
    "capacity",
    [None, True, False, 0, -1, 257, 1.0, "16"],
)
def test_invalid_capacity(capacity):
    with pytest.raises(ValueError):
        HIDOrderedOwnership(capacity=capacity)


@pytest.mark.parametrize("capacity", [1, 2, 16, 256])
def test_valid_capacity(capacity):
    assert HIDOrderedOwnership(
        capacity=capacity
    ).capacity == capacity


def test_fast_tap_preserved():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.release("physical", 4)

    assert model.desired == set()
    assert model.confirmed == set()
    assert model.queued_count == 2
    assert not model.synchronized

    assert drain(model) == [
        (H.DOWN, 4),
        (H.UP, 4),
    ]


def test_fast_tap_while_other_down_pending():
    model = HIDOrderedOwnership()

    model.press("physical", 5)
    pending = model.next_transition()

    model.press("physical", 4)
    model.release("physical", 4)

    assert model.next_transition() is None
    assert model.confirmed == set()

    model.complete(pending, acknowledged=True)

    assert drain(model) == [
        (H.DOWN, 4),
        (H.UP, 4),
    ]

    assert model.confirmed == {5}


def test_repeated_taps_preserved():
    model = HIDOrderedOwnership()

    for _ in range(100):
        model.press("physical", 4)
        model.release("physical", 4)

    assert drain(model) == [
        (H.DOWN, 4),
        (H.UP, 4),
    ] * 100


def test_duplicate_down_and_up_do_not_consume_queue():
    model = HIDOrderedOwnership(capacity=2)

    model.press("physical", 4)

    for _ in range(1000):
        assert not model.press("physical", 4)

    model.release("physical", 4)

    for _ in range(1000):
        assert not model.release("physical", 4)

    assert model.queued_count == 2

    assert drain(model) == [
        (H.DOWN, 4),
        (H.UP, 4),
    ]


def test_shared_ownership_without_extra_edges():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.press("graphical", 4)

    model.release("physical", 4)

    assert model.queued_count == 1

    model.release("graphical", 4)

    assert drain(model) == [
        (H.DOWN, 4),
        (H.UP, 4),
    ]


def test_foreign_release_is_ignored():
    model = HIDOrderedOwnership()

    model.press("physical", 4)

    assert not model.release("graphical", 4)
    assert model.queued_count == 1

    ack(model, H.DOWN, 4)

    assert model.synchronized


def test_fifo_not_sorted_by_usage():
    model = HIDOrderedOwnership()

    model.press("physical", 9)
    model.release("physical", 9)
    model.press("physical", 4)
    model.release("physical", 4)

    assert drain(model) == [
        (H.DOWN, 9),
        (H.UP, 9),
        (H.DOWN, 4),
        (H.UP, 4),
    ]


def test_shift_chord_preserved():
    model = HIDOrderedOwnership()

    model.press("physical", 0xE1)
    model.press("physical", 4)
    model.release("physical", 4)
    model.release("physical", 0xE1)

    assert drain(model) == [
        (H.DOWN, 0xE1),
        (H.DOWN, 4),
        (H.UP, 4),
        (H.UP, 0xE1),
    ]


def test_no_implicit_modifier_reordering():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.press("physical", 0xE1)

    assert drain(model) == [
        (H.DOWN, 4),
        (H.DOWN, 0xE1),
    ]


def test_release_owner_preserves_shared_usage():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.press("physical", 5)
    model.press("physical", 0xE1)
    model.press("graphical", 4)

    drain(model)

    assert model.release_owner("physical") == 3

    assert drain(model) == [
        (H.UP, 5),
        (H.UP, 0xE1),
    ]

    assert model.confirmed == {4}


def test_release_all_preserves_ordered_history():
    model = HIDOrderedOwnership()

    model.press("physical", 0xE1)
    model.press("physical", 4)
    model.press("graphical", 5)

    model.release_all()

    assert drain(model) == [
        (H.DOWN, 0xE1),
        (H.DOWN, 4),
        (H.DOWN, 5),
        (H.UP, 4),
        (H.UP, 5),
        (H.UP, 0xE1),
    ]


def test_capacity_excludes_single_inflight_transition():
    model = HIDOrderedOwnership(capacity=1)

    model.press("physical", 4)
    pending = model.next_transition()

    model.release("physical", 4)

    assert model.queued_count == 1
    assert model.pending is pending

    model.complete(pending, acknowledged=True)

    ack(model, H.UP, 4)

    assert model.synchronized


@pytest.mark.parametrize(
    "overflow_operation",
    ["press", "release", "release_owner", "release_all"],
)
def test_overflow_is_terminal(overflow_operation):
    model = HIDOrderedOwnership(capacity=1)

    model.press("physical", 4)

    with pytest.raises(HIDOwnershipError):
        if overflow_operation == "press":
            model.press("physical", 5)
        elif overflow_operation == "release":
            model.release("physical", 4)
        elif overflow_operation == "release_owner":
            model.release_owner("physical")
        else:
            model.release_all()

    assert model.fault == "HID edge queue overflow"
    assert model.confirmed is None
    assert model.queued_count == 0
    assert model.pending is None
    assert not model.synchronized

    with pytest.raises(HIDOwnershipError):
        model.next_transition()

    with pytest.raises(HIDOwnershipError):
        model.press("physical", 4)


def test_overflow_with_inflight_transition():
    model = HIDOrderedOwnership(capacity=1)

    model.press("physical", 4)
    pending = model.next_transition()

    model.release("physical", 4)

    with pytest.raises(HIDOwnershipError):
        model.press("physical", 5)

    with pytest.raises(HIDOwnershipError):
        model.complete(pending, acknowledged=True)

    assert model.confirmed is None
    assert model.queued_count == 0


def test_failed_ack_discards_all_future_edges():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.release("physical", 4)
    model.press("physical", 5)

    pending = model.next_transition()

    model.complete(pending, acknowledged=False)

    assert model.fault
    assert model.queued_count == 0
    assert model.confirmed is None
    assert model.pending is None


def test_foreign_ack_discards_all_future_edges():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.release("physical", 4)

    pending = model.next_transition()

    foreign = HIDTransition(
        pending.sequence,
        pending.operation,
        pending.usage,
    )

    with pytest.raises(HIDOwnershipError):
        model.complete(foreign, acknowledged=True)

    assert model.confirmed is None
    assert model.queued_count == 0


def test_first_fault_preserved():
    model = HIDOrderedOwnership()

    model.press("physical", 4)
    model.invalidate("Transport lost")
    model.invalidate("Secondary error")

    assert model.fault == "Transport lost"
    assert model.queued_count == 0
    assert model.confirmed is None


def test_no_replay_into_new_model():
    first = HIDOrderedOwnership()

    first.press("physical", 4)
    pending = first.next_transition()

    first.release("physical", 4)
    first.invalidate("Disconnected")

    second = HIDOrderedOwnership()

    assert second.synchronized
    assert second.queued_count == 0
    assert second.next_transition() is None

    with pytest.raises(HIDOwnershipError):
        second.complete(pending, acknowledged=True)


def test_full_key_set_replacement():
    model = HIDOrderedOwnership()

    for usage in range(4, 4 + MAX_HELD):
        model.press("physical", usage)

    drain(model)

    for usage in range(4, 4 + MAX_HELD):
        model.release("physical", usage)
        model.press("graphical", usage + 32)

    expected = []

    for usage in range(4, 4 + MAX_HELD):
        expected.extend([
            (H.UP, usage),
            (H.DOWN, usage + 32),
        ])

    assert drain(model) == expected

    assert len(model.confirmed) == MAX_HELD


def test_rejected_seventeenth_key_does_not_add_edge():
    model = HIDOrderedOwnership()

    for usage in range(4, 4 + MAX_HELD):
        model.press("physical", usage)

    before = model.queued_count

    with pytest.raises(ValueError):
        model.press("physical", 4 + MAX_HELD)

    assert model.queued_count == before
    assert model.fault is None

    drain(model)


@pytest.mark.parametrize("seed", range(64))
def test_randomized_effective_edge_fifo(seed):
    rng = random.Random(seed)

    model = HIDOrderedOwnership()

    reference = {}
    expected = []
    observed = []

    owners = ["physical", "graphical", "shortcut"]
    usages = list(range(4, 36)) + list(range(0xE0, 0xE8))

    pending = None
    remote = set()

    def finish_pending():
        nonlocal pending

        if pending is None:
            return

        operation = pending.operation
        usage = pending.usage

        if operation is H.DOWN:
            assert usage not in remote
            remote.add(usage)
        else:
            assert usage in remote
            remote.remove(usage)

        observed.append((operation, usage))

        model.complete(
            pending,
            acknowledged=True,
        )

        pending = None

    def drain_reference():
        nonlocal pending

        finish_pending()

        while True:
            pending = model.next_transition()

            if pending is None:
                break

            finish_pending()

        assert observed == expected
        assert model.synchronized

    for _ in range(3000):
        if model.queued_count >= 200:
            drain_reference()

        owner = rng.choice(owners)
        usage = rng.choice(usages)
        action = rng.randrange(6)

        if action in (0, 1):
            if usage not in reference and len(reference) >= MAX_HELD:
                with pytest.raises(ValueError):
                    model.press(owner, usage)
            else:
                was_held = usage in reference

                model.press(owner, usage)

                reference.setdefault(usage, set()).add(owner)

                if not was_held:
                    expected.append((H.DOWN, usage))

        elif action in (2, 3):
            model.release(owner, usage)

            if usage in reference:
                reference[usage].discard(owner)

                if not reference[usage]:
                    del reference[usage]
                    expected.append((H.UP, usage))

        elif action == 4:
            if pending is None:
                pending = model.next_transition()
            else:
                assert model.next_transition() is None

        else:
            finish_pending()

        assert model.desired == set(reference)
        assert model.confirmed == remote
        assert len(remote) <= MAX_HELD

        assert observed == expected[:len(observed)]

        assert model.queued_count == (
            len(expected)
            - len(observed)
            - int(pending is not None)
        )

    drain_reference()

    for usage in sorted(
        reference,
        key=lambda u: (0xE0 <= u <= 0xE7, u),
    ):
        expected.append((H.UP, usage))

    model.release_all()

    drain_reference()

    assert model.confirmed == set()
    assert model.synchronized
