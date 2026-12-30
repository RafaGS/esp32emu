"""Opt-in logical keyboard producer for one ordered SerialClient.

No ADB, GUI toolkit, transport access, session negotiation, or lease table.
The caller supplies stable string owner identifiers scoped to its session.
A new client or focus epoch requires a new adapter; never rebind a producer.
"""
from .hid_keyboard import logical_usage


class OrderedKeyboardAdapter:
    __slots__ = ("_client", "_epoch")

    def __init__(self, client):
        self._client = client
        snapshot = client.hid_ownership_snapshot()
        self._epoch = 0 if snapshot is None else snapshot.focus_epoch

    def snapshot(self):
        """One immutable snapshot; None before successful HID BEGIN."""
        return self._client.hid_ownership_snapshot()

    def hold(self, key, owner):
        return self._client.hid_press(owner, logical_usage(key), epoch=self._epoch)

    def release(self, key, owner):
        return self._client.hid_release(owner, logical_usage(key), epoch=self._epoch)

    def toggle(self, key, owner):
        return self._client.hid_toggle(owner, logical_usage(key), epoch=self._epoch)

    def tap(self, key, owner):
        return self._client.hid_tap(owner, logical_usage(key), epoch=self._epoch)

    def combo(self, modifiers, key, owner):
        if type(modifiers) is not tuple or len(modifiers) > 8:
            raise ValueError("Invalid logical modifier tuple")
        return self._client.hid_combo(
            owner, tuple(logical_usage(mod) for mod in modifiers),
            logical_usage(key), epoch=self._epoch,
        )

    def release_owner(self, owner):
        return self._client.hid_release_owner(owner, epoch=self._epoch)

    def release_all(self):
        return self._client.hid_release_all(epoch=self._epoch)
