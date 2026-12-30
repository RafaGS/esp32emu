from mac3_controller.core.events import ControllerEvent, EventBus, EventType


def test_event_bus_continues_after_bad_handler():
    bus = EventBus()
    seen = []
    bus.subscribe(lambda event: (_ for _ in ()).throw(RuntimeError("observer failed")))
    bus.subscribe(lambda event: seen.append(event.event_type))
    failures = bus.publish(ControllerEvent(EventType.TRANSPORT_CONNECTED))
    assert len(failures) == 1
    assert seen == [EventType.TRANSPORT_CONNECTED]


def test_unsubscribe():
    bus = EventBus()
    token = bus.subscribe(lambda event: None)
    assert bus.unsubscribe(token)
    assert not bus.unsubscribe(token)


def test_snapshot():
    import pytest

    original = {"nested": [{"n": 1}]}
    event = ControllerEvent(EventType.TRANSPORT_CONNECTED, original)
    original["nested"].clear()
    with pytest.raises(TypeError):
        event.data["nested"][0]["n"] = 2
