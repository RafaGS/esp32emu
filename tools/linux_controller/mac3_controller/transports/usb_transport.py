"""Single-owner byte transport using the native USB data interface."""

from .base import Transport
from .usb_session import USBSession, USBSessionError


class LibUSBTransport(Transport):
    """One-shot adapter; no additional worker or automatic reconnect."""

    def __init__(self, session: USBSession):

        if not isinstance(session, USBSession):
            raise TypeError("Expected USBSession")

        self._session = session
        self._started = False
        self._ready = False
        self._discarded = None

    @property
    def is_open(self):
        return self._ready and self._session.operational

    @property
    def discarded_rx_bytes(self):
        return self._discarded

    def open(self):

        if self._started:
            raise USBSessionError(
                "USB transport cannot be reopened"
            )

        self._started = True

        # Session.open owns its acquisition rollback.
        self._session.open()

        try:
            self._discarded = self._session.drain_rx()

        except BaseException:
            # Preserve the primary drain failure even
            # when cleanup also fails.
            try:
                self._session.close()
            except BaseException:
                pass

            raise

        self._ready = True

    def close(self):

        # Let the session validate thread ownership.
        # Do not change adapter state before admission.
        self._session.close()

        self._ready = False
        self._started = True

    def _require_open(self):

        if not self.is_open:
            raise USBSessionError(
                "USB transport is not open"
            )

    def read(self, size: int = 4096) -> bytes:
        self._require_open()
        if type(size) is not int or size <= 0:
            raise ValueError("Invalid USB read size")

        return self._session.read(
            min(size, self._session.config.read_chunk_size)
        )

    def write(self, data: bytes) -> int:
        self._require_open()
        return self._session.write(data)

    def poll(self):
        self._require_open()

        return self._session.read(
            self._session.config.read_chunk_size
        )
