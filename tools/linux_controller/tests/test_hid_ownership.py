import random

import pytest

from mac3_controller.core.hid_ownership import (
    HIDOwnership,
    HIDOwnershipError,
    HIDTransition,
    MAX_OWNERS_PER_USAGE,
)
from mac3_controller.core.hid_protocol import (
    HIDOperation as H,
    MAX_HELD,
)


def acknowledge(model, operation, usage):
    transition = model.next_transition()

    assert transition is not None
    assert transition.operation is operation
    assert transition.usage == usage

    model.complete(transition, acknowledged=True)
    return transition


def drain(model):
    transitions = []

    while True:
        transition = model.next_transition()

        if transition is None:
            break

        transitions.append(
            (transition.operation, transition.usage)
        )

        model.complete(transition, acknowledged=True)

        assert len(model.confirmed) <= MAX_HELD

    assert model.synchronized
    return transitions


def test_initial_empty_state():
    model = HIDOwnership()

    assert model.desired == frozenset()
    assert model.confirmed == frozenset()
    assert model.pending is None
    assert model.fault is None
    assert model.synchronized
    assert model.next_transition() is None


def test_confirmed_only_after_ack():
    model = HIDOwnership()

    model.press("physical", 4)

    assert model.desired == {4}
    assert model.confirmed == set()
    assert not model.synchronized

    transition = model.next_transition()

    assert model.pending is transition
    assert model.confirmed == set()
    assert model.next_transition() is None

    model.complete(transition, acknowledged=True)

    assert model.confirmed == {4}
    assert model.synchronized


def test_shared_ownership():
    model = HIDOwnership()

    assert model.press("physical", 4)
    acknowledge(model, H.DOWN, 4)

    assert model.press("graphical", 4)
    assert model.owners(4) == {"physical", "graphical"}
    assert model.next_transition() is None

    assert model.release("physical", 4)
    assert model.next_transition() is None
    assert model.confirmed == {4}

    assert model.release("graphical", 4)
    acknowledge(model, H.UP, 4)

    assert model.synchronized
    assert model.confirmed == set()


def test_duplicate_events_are_idempotent():
    model = HIDOwnership()

    assert model.press("physical", 4)

    for _ in range(1000):
        assert not model.press("physical", 4)

    acknowledge(model, H.DOWN, 4)

    assert model.release("physical", 4)

    for _ in range(1000):
        assert not model.release("physical", 4)

    acknowledge(model, H.UP, 4)

    assert model.next_transition() is None


def test_foreign_release_does_not_remove_owner():
    model = HIDOwnership()

    model.press("physical", 4)
    acknowledge(model, H.DOWN, 4)

    assert not model.release("graphical", 4)
    assert model.owners(4) == {"physical"}
    assert model.next_transition() is None


def test_release_during_pending_down():
    model = HIDOwnership()

    model.press("physical", 4)
    transition = model.next_transition()

    model.release("physical", 4)

    assert model.desired == set()
    assert model.next_transition() is None

    model.complete(transition, acknowledged=True)

    assert model.confirmed == {4}
    acknowledge(model, H.UP, 4)

    assert model.synchronized


def test_repress_during_pending_up():
    model = HIDOwnership()

    model.press("physical", 4)
    acknowledge(model, H.DOWN, 4)

    model.release("physical", 4)
    transition = model.next_transition()

    model.press("graphical", 4)

    model.complete(transition, acknowledged=True)

    assert model.confirmed == set()
    assert model.desired == {4}

    acknowledge(model, H.DOWN, 4)

    assert model.synchronized


def test_owner_release_preserves_shared_keys():
    model = HIDOwnership()

    model.press("physical", 4)
    model.press("physical", 5)
    model.press("graphical", 4)

    drain(model)

    assert model.release_owner("physical") == 2
    assert model.desired == {4}
    assert drain(model) == [(H.UP, 5)]
    assert model.confirmed == {4}


def test_release_all_with_pending_down():
    model = HIDOwnership()

    model.press("physical", 4)
    model.press("graphical", 5)

    transition = model.next_transition()
    model.release_all()

    model.complete(transition, acknowledged=True)

    assert drain(model) == [(H.UP, 4)]
    assert model.confirmed == set()


def test_unsubmitted_pulse_is_coalesced():
    model = HIDOwnership()

    model.press("physical", 4)
    model.release("physical", 4)

    assert model.next_transition() is None
    assert model.synchronized


def test_modifier_order():
    model = HIDOwnership()

    model.press("physical", 4)
    model.press("physical", 0xE1)
    model.press("physical", 0xE4)

    assert drain(model) == [
        (H.DOWN, 0xE1),
        (H.DOWN, 0xE4),
        (H.DOWN, 4),
    ]

    model.release_all()

    assert drain(model) == [
        (H.UP, 4),
        (H.UP, 0xE1),
        (H.UP, 0xE4),
    ]


def test_all_modifier_sides_distinct():
    model = HIDOwnership()

    for usage in range(0xE0, 0xE8):
        model.press("physical", usage)

    drain(model)

    assert model.confirmed == set(range(0xE0, 0xE8))

    model.release("physical", 0xE1)
    acknowledge(model, H.UP, 0xE1)

    assert 0xE5 in model.confirmed


def test_key_limit_is_atomic():
    model = HIDOwnership()

    for usage in range(4, 4 + MAX_HELD):
        model.press("physical", usage)

    before = model.desired

    with pytest.raises(ValueError):
        model.press("physical", 4 + MAX_HELD)

    assert model.desired == before
    assert model.press("graphical", 4)

    drain(model)
    assert len(model.confirmed) == MAX_HELD


def test_owner_limit_is_atomic():
    model = HIDOwnership()

    for index in range(MAX_OWNERS_PER_USAGE):
        model.press(f"owner-{index}", 4)

    before = model.owners(4)

    with pytest.raises(ValueError):
        model.press("overflow", 4)

    assert model.owners(4) == before
    assert not model.press("owner-0", 4)


def test_full_key_set_replacement():
    model = HIDOwnership()

    for usage in range(4, 4 + MAX_HELD):
        model.press("physical", usage)

    drain(model)
    model.release_all()

    for usage in range(32, 32 + MAX_HELD):
        model.press("graphical", usage)

    transitions = drain(model)

    assert len(transitions) == MAX_HELD * 2

    assert all(
        operation is H.UP
        for operation, _ in transitions[:MAX_HELD]
    )

    assert all(
        operation is H.DOWN
        for operation, _ in transitions[MAX_HELD:]
    )


@pytest.mark.parametrize(
    "owner",
    [None, "", True, False, 4, b"physical", [], "x" * 129],
)
def test_invalid_owner(owner):
    model = HIDOwnership()

    with pytest.raises(ValueError):
        model.press(owner, 4)

    with pytest.raises(ValueError):
        model.release(owner, 4)

    with pytest.raises(ValueError):
        model.release_owner(owner)

    assert model.synchronized


@pytest.mark.parametrize(
    "usage",
    [None, True, False, -1, 0, 3, 0xA5, 0xDF, 0xE8, 256, 4.0, "4"],
)
def test_invalid_usage(usage):
    model = HIDOwnership()

    with pytest.raises(ValueError):
        model.press("physical", usage)

    with pytest.raises(ValueError):
        model.release("physical", usage)

    with pytest.raises(ValueError):
        model.owners(usage)

    assert model.synchronized


@pytest.mark.parametrize("operation", [H.DOWN, H.UP])
def test_failed_transition_invalidates(operation):
    model = HIDOwnership()

    model.press("physical", 4)

    if operation is H.UP:
        acknowledge(model, H.DOWN, 4)
        model.release("physical", 4)

    transition = model.next_transition()

    assert transition.operation is operation

    model.complete(transition, acknowledged=False)

    assert model.confirmed is None
    assert model.pending is None
    assert model.fault
    assert not model.synchronized

    with pytest.raises(HIDOwnershipError):
        model.next_transition()

    with pytest.raises(HIDOwnershipError):
        model.press("physical", 4)


def test_invalidation_preserves_first_fault():
    model = HIDOwnership()

    model.press("physical", 4)
    acknowledge(model, H.DOWN, 4)

    model.invalidate("Transport lost")
    model.invalidate("Secondary error")

    assert model.fault == "Transport lost"
    assert model.confirmed is None
    assert not model.synchronized

    with pytest.raises(HIDOwnershipError):
        model.release_all()


def test_duplicate_completion_faults():
    model = HIDOwnership()

    model.press("physical", 4)
    transition = acknowledge(model, H.DOWN, 4)

    with pytest.raises(HIDOwnershipError):
        model.complete(transition, acknowledged=True)

    assert model.confirmed is None


def test_equal_but_foreign_transition_rejected():
    model = HIDOwnership()

    model.press("physical", 4)
    transition = model.next_transition()

    foreign = HIDTransition(
        transition.sequence,
        transition.operation,
        transition.usage,
    )

    assert foreign == transition
    assert foreign is not transition

    with pytest.raises(HIDOwnershipError):
        model.complete(foreign, acknowledged=True)

    assert model.confirmed is None


def test_cross_session_completion_rejected():
    first = HIDOwnership()
    second = HIDOwnership()

    first.press("physical", 4)
    second.press("physical", 4)

    old = first.next_transition()
    current = second.next_transition()

    assert old == current

    with pytest.raises(HIDOwnershipError):
        second.complete(old, acknowledged=True)

    assert second.confirmed is None
    assert first.pending is old


@pytest.mark.parametrize("value", [None, 0, 1, "OK", b"OK"])
def test_invalid_acknowledgement(value):
    model = HIDOwnership()

    model.press("physical", 4)
    transition = model.next_transition()

    with pytest.raises(HIDOwnershipError):
        model.complete(transition, acknowledged=value)

    assert model.confirmed is None


@pytest.mark.parametrize("seed", range(32))
def test_randomized_ownership_invariants(seed):
    rng = random.Random(seed)

    model = HIDOwnership()
    reference = {}
    remote = set()

    owners = ["physical", "graphical", "shortcut"]
    usages = list(range(4, 36)) + list(range(0xE0, 0xE8))

    pending = None

    for _ in range(2000):
        owner = rng.choice(owners)
        usage = rng.choice(usages)
        action = rng.randrange(8)

        if action in (0, 1):
            if usage not in reference and len(reference) >= MAX_HELD:
                with pytest.raises(ValueError):
                    model.press(owner, usage)
            else:
                model.press(owner, usage)
                reference.setdefault(usage, set()).add(owner)

        elif action in (2, 3):
            model.release(owner, usage)

            if usage in reference:
                reference[usage].discard(owner)

                if not reference[usage]:
                    del reference[usage]

        elif action == 4:
            model.release_owner(owner)

            for key in tuple(reference):
                reference[key].discard(owner)

                if not reference[key]:
                    del reference[key]

        elif action == 5:
            if pending is None:
                pending = model.next_transition()
            else:
                assert model.next_transition() is None

        elif action == 6 and pending is not None:
            if pending.operation is H.DOWN:
                assert pending.usage not in remote
                remote.add(pending.usage)
            else:
                assert pending.usage in remote
                remote.remove(pending.usage)

            model.complete(pending, acknowledged=True)
            pending = None

        elif action == 7:
            model.release_all()
            reference.clear()

        assert model.desired == set(reference)
        assert model.confirmed == remote
        assert model.pending is pending
        assert len(remote) <= MAX_HELD
        assert len(reference) <= MAX_HELD

        for key in usages:
            assert model.owners(key) == reference.get(key, set())

    if pending is not None:
        model.complete(pending, acknowledged=True)

    model.release_all()
    drain(model)

    assert model.confirmed == set()
    assert model.synchronized
