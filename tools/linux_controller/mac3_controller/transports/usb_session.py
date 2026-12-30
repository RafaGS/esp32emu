"""Single-use USB acquisition and cleanup coordinator.

All operations must run on the same transport worker.

ACQUIRED does not authorize ordinary Bulk traffic.
Initial draining is implemented separately.
"""

from threading import Lock
from .usb_ownership import OwnershipSnapshot

from enum import Enum, auto
from functools import partial

from .usb_backend import PyUSBBackend
from .usb_configuration import LibUSBConfig
from .usb_execution import USBExecutionGate

from .usb_discovery import (
    DEFAULT_SYSFS,
    discover_usb,
    select_usb,
)

from .usb_revalidation import (
    USBDriverState,
    revalidate_usb,
)

from .usb_ownership import (
    CleanupAction,
    ResourceState,
    USBResource,
    USBOwnership,
)


class USBSessionError(RuntimeError):
    pass


class SessionState(Enum):
    NEW = auto()
    OPENING = auto()
    ACQUIRED = auto()
    CLOSING = auto()
    CLOSED = auto()
    FAULTED = auto()


H = USBResource.HANDLE
D = USBResource.CDC_DETACH
I = USBResource.DATA_INTERFACE


class USBSession:
    """Coordinate one USB instance and its ownership ledger."""

    def __init__(
        self,
        identity,
        config=None,
        *,
        sysfs_root=DEFAULT_SYSFS,
        backend_factory=None,
        discover=discover_usb,
        revalidate=revalidate_usb,
    ):
        self._execution_gate = USBExecutionGate()
        self._identity = identity
        if config is None:
            config = LibUSBConfig()

        if type(config) is not LibUSBConfig:
            raise TypeError("Expected LibUSBConfig")

        self._config = config
        self._sysfs_root = sysfs_root

        self._owner = object()

        factory = (
            PyUSBBackend
            if backend_factory is None
            else backend_factory
        )

        candidate = factory(self._config)

        # No rollback on factory or reservation failure:
        # this session has not acquired responsibility.
        candidate.reserve(
            self._owner,
            config=self._config,
            execution_gate=self._execution_gate,
        )

        self._backend = candidate

        self._discover = discover
        self._revalidate = revalidate

        self._original = None
        self._ledger = None
        self._ledger_snapshot = None
        self._ledger_snapshot_lock = Lock()
        self._ledger_snapshot_error = None
        self._operational_fault = False
        self._state = SessionState.NEW

        self._errors = []
        self._cleanup_attempted = False
        self._cleanup_complete = False
        self._dispose_attempted = False
        self._dispose_succeeded = False
        self._ledger_fault = False
        self._cleanup_operation_error = None
        self._cleanup_interrupt = None

    @property
    def config(self) -> LibUSBConfig:
        """Effective immutable USB configuration."""
        return self._config

    @property
    def state(self):
        return self._state

    @property
    def ledger(self):
        with self._ledger_snapshot_lock:
            return self._ledger_snapshot

    @property
    def ledger_snapshot_error(self):
        with self._ledger_snapshot_lock:
            return self._ledger_snapshot_error

    def _invalidate_ledger_snapshot(self, error):
        with self._ledger_snapshot_lock:
            self._ledger_snapshot = None
            self._ledger_snapshot_error = type(error).__name__

    def _publish_ledger_snapshot(self):
        ledger = self._ledger

        candidate = (
            None
            if ledger is None
            else OwnershipSnapshot.capture(ledger)
        )

        with self._ledger_snapshot_lock:
            self._ledger_snapshot = candidate
            self._ledger_snapshot_error = None

    @property
    def errors(self):
        return tuple(self._errors)

    @property
    def cleanup_complete(self):
        return self._cleanup_complete

    def _record_error(self, stage, exc):
        if (
            self._cleanup_attempted
            and not isinstance(exc, Exception)
            and self._cleanup_interrupt is None
        ):
            self._cleanup_interrupt = exc

        try:
            detail = str(exc)
        except BaseException:
            detail = "<exception detail unavailable>"

        self._errors.append(
            f"{stage}: {type(exc).__name__}: {detail}"
        )

    def _record_ledger_error(self, stage, exc):
        self._ledger_fault = True
        self._record_error(stage, exc)

    def _mark_fault_safely(self):
        if self._ledger is None:
            return

        try:
            self._ledger.mark_fault()

        except BaseException as exc:
            self._record_ledger_error(
                "ledger_mark_fault", exc
            )

    def _check(self, expected):
        return self._revalidate(
            self._original,
            self._config,
            expected,
            sysfs_root=self._sysfs_root,
        )

    def _observe(self, expected):
        try:
            self._check(expected)
            return True

        except Exception as exc:
            self._record_error(
                f"revalidate_{expected.name}", exc
            )
            return False

    def _acquire(self, resource, operation):
        try:
            self._ledger.begin_acquire(resource)

        except BaseException as exc:
            self._record_ledger_error(
                f"begin_acquire_{resource.name}", exc
            )
            raise

        try:
            result = operation()

        except BaseException as primary:
            try:
                self._ledger.acquire_failed(
                    resource,
                    str(primary),
                )

            except BaseException as secondary:
                self._record_ledger_error(
                    f"acquire_failed_{resource.name}",
                    secondary,
                )

            raise

        try:
            self._ledger.acquire_succeeded(resource)

        except BaseException as exc:
            self._record_ledger_error(
                f"acquire_succeeded_{resource.name}",
                exc,
            )
            raise

        return result

    def open(self):
        with self._execution_gate.operation("open") as permit:
            try:
                result = self._open_impl(permit)
            except BaseException:
                try:
                    self._publish_ledger_snapshot()
                except BaseException as secondary:
                    self._invalidate_ledger_snapshot(secondary)
                raise

            try:
                self._publish_ledger_snapshot()
            except BaseException as primary:
                self._invalidate_ledger_snapshot(primary)

                # Do not report a failed open while deliberately
                # leaving an acquired session without cleanup.
                try:
                    self._close_impl(permit)
                except BaseException as secondary:
                    self._record_error(
                        "snapshot_failure_cleanup",
                        secondary,
                    )

                self._state = SessionState.FAULTED
                raise

            return result

    def _open_impl(self, permit):
        if self._state is not SessionState.NEW:
            raise USBSessionError(
                "USB session is single-use"
            )

        self._state = SessionState.OPENING

        try:
            devices = self._discover(
                self._config,
                sysfs_root=self._sysfs_root,
            )

            self._original = select_usb(
                devices,
                self._identity,
            )

            self._ledger = USBOwnership(
                self._original.instance
            )

            self._backend.select(
                self._original.instance,
                owner=self._owner,
                permit=permit,
            )

            self._check(USBDriverState.INITIAL)

            active = self._acquire(
                H,
                partial(
                    self._backend.open_handle,
                    owner=self._owner,
                    permit=permit,
                ),
            )

            if active is not True:
                raise USBSessionError(
                    "CDC control driver not active"
                )

            self._backend.verify_descriptors(
                owner=self._owner,
                permit=permit,
            )

            self._check(USBDriverState.INITIAL)

            self._acquire(
                D,
                partial(
                    self._backend.detach_cdc,
                    owner=self._owner,
                    permit=permit,
                ),
            )

            self._check(USBDriverState.DETACHED)

            self._acquire(
                I,
                partial(
                    self._backend.claim_data,
                    owner=self._owner,
                    permit=permit,
                ),
            )

            self._check(USBDriverState.CLAIMED)

            if not self._ledger.ready_candidate:
                raise USBSessionError(
                    "Incomplete USB ownership"
                )

            self._state = SessionState.ACQUIRED

        except BaseException as exc:
            self._record_error("open", exc)

            self._mark_fault_safely()

            try:
                self._cleanup(permit)

            except BaseException as cleanup_exc:
                self._record_error(
                    "rollback", cleanup_exc
                )

            self._state = SessionState.FAULTED
            raise

    def _release(
        self,
        resource,
        operation,
        *,
        same_instance=False,
        interfaces_free=False,
    ):
        try:
            self._ledger.begin_release(
                resource,
                same_instance=same_instance,
                interfaces_free=interfaces_free,
            )

        except BaseException as exc:
            self._record_ledger_error(
                f"begin_release_{resource.name}", exc
            )
            raise

        try:
            operation()

        except BaseException as primary:
            if self._cleanup_operation_error is None:
                self._cleanup_operation_error = primary

            self._record_error(
                f"release_{resource.name}", primary
            )

            try:
                self._ledger.release_failed(
                    resource,
                    str(primary),
                )

            except BaseException as secondary:
                self._record_ledger_error(
                    f"release_failed_{resource.name}",
                    secondary,
                )

            if not isinstance(primary, Exception):
                raise

            return False

        try:
            self._ledger.release_succeeded(resource)

        except BaseException as exc:
            self._record_ledger_error(
                f"release_succeeded_{resource.name}",
                exc,
            )
            raise

        return True

    def _dispose_once(self, permit):
        """One local disposal attempt, independent of ledger."""

        if self._dispose_attempted:
            raise USBSessionError(
                "Local disposal already attempted"
            )

        self._dispose_attempted = True

        self._backend.dispose(
            owner=self._owner,
            permit=permit,
        )

        self._dispose_succeeded = True

    def _dispose_local(self, permit):
        """Account for disposal when possible.

        If ledger accounting fails before the actual
        disposal attempt, still attempt local disposal.
        Never retry an already attempted disposal.
        """

        if self._dispose_attempted:
            return self._dispose_succeeded

        ledger = self._ledger

        if ledger is not None and not self._ledger_fault:
            try:
                actions = ledger.cleanup_actions()

                if CleanupAction.DISPOSE_HANDLE in actions:
                    return self._release(
                        H,
                        partial(self._dispose_once, permit),
                    )

            except BaseException as exc:
                self._record_ledger_error(
                    "dispose_accounting", exc
                )

                if not isinstance(exc, Exception):
                    try:
                        if not self._dispose_attempted:
                            self._dispose_once(permit)
                    except BaseException as secondary:
                        self._record_error(
                            "dispose_local", secondary
                        )

                    raise

        if self._dispose_attempted:
            return self._dispose_succeeded

        try:
            self._dispose_once(permit)
            return True

        except BaseException as exc:
            if self._cleanup_operation_error is None:
                self._cleanup_operation_error = exc

            self._record_error(
                "dispose_local", exc
            )

            if not isinstance(exc, Exception):
                raise

            return False

    def _cleanup(self, permit):
        if self._cleanup_attempted:
            return self._cleanup_complete

        self._cleanup_attempted = True
        self._state = SessionState.CLOSING

        ledger = self._ledger

        if ledger is None:
            self._cleanup_complete = self._dispose_local(permit)
            return self._cleanup_complete

        primary = None
        disposed = False
        restored = False
        ledger_complete = False

        try:
            try:
                ledger.begin_cleanup()

            except BaseException as exc:
                self._record_ledger_error(
                    "ledger_begin_cleanup", exc
                )
                raise

            if (
                not self._ledger_fault
                and ledger.state(I)
                is ResourceState.ACQUIRED
            ):
                same = self._observe(
                    USBDriverState.CLAIMED
                )

                actions = ledger.cleanup_actions(
                    same_instance=same
                )

                if CleanupAction.RELEASE_DATA in actions:
                    self._release(
                        I,
                        partial(
                            self._backend.release_data,
                            owner=self._owner,
                            permit=permit,
                        ),
                        same_instance=True,
                    )

            if (
                not self._ledger_fault
                and ledger.state(D)
                is ResourceState.ACQUIRED
                and ledger.state(I)
                is ResourceState.NOT_ACQUIRED
            ):
                free = self._observe(
                    USBDriverState.DETACHED
                )

                actions = ledger.cleanup_actions(
                    same_instance=free,
                    interfaces_free=free,
                )

                if CleanupAction.RESTORE_CDC in actions:
                    self._release(
                        D,
                        partial(
                            self._backend.restore_cdc,
                            owner=self._owner,
                            permit=permit,
                        ),
                        same_instance=True,
                        interfaces_free=True,
                    )

        except BaseException as exc:
            primary = exc
            self._record_error(
                "cleanup_primary", exc
            )

        finally:
            try:
                disposed = self._dispose_local(permit)

            except BaseException as exc:
                self._record_error(
                    "cleanup_dispose", exc
                )

                if primary is None:
                    primary = exc

        try:
            restored = self._observe(
                USBDriverState.RESTORED
            )

        except BaseException as exc:
            self._record_error(
                "cleanup_revalidation", exc
            )

            if primary is None:
                primary = exc

        try:
            ledger_complete = ledger.finish_cleanup(
                restored_verified=restored
            )

        except BaseException as exc:
            self._record_ledger_error(
                "ledger_finish_cleanup", exc
            )

            if primary is None:
                primary = exc

        self._cleanup_complete = (
            disposed
            and restored
            and ledger_complete
            and not self._ledger_fault
            and primary is None
        )

        if self._cleanup_interrupt is not None:
            self._cleanup_complete = False
            raise self._cleanup_interrupt

        operation_error = self._cleanup_operation_error

        if operation_error is not None:
            self._cleanup_complete = False

            if not isinstance(operation_error, Exception):
                raise operation_error

            # Do not suppress a later process interruption.
            if (
                primary is not None
                and not isinstance(primary, Exception)
            ):
                raise primary

            raise USBSessionError(
                "USB cleanup incomplete"
            ) from operation_error

        if primary is not None:
            raise primary

        return self._cleanup_complete


    @property
    def operational(self):
        return (
            self._state is SessionState.ACQUIRED
            and not self._operational_fault
            and self.ledger_snapshot_error is None
        )

    def _require_operational(self):
        if not self.operational:
            raise USBSessionError(
                "USB session is not operational"
            )

    def _bulk_failed(self, operation, error):
        # Operational failure does not invalidate the
        # acquisition state of the backend. Cleanup
        # must remain possible.
        self._operational_fault = True
        self._state = SessionState.FAULTED

        try:
            self._record_error(operation, error)
        except BaseException:
            pass

        try:
            self._mark_fault_safely()
        except BaseException:
            pass

        try:
            self._publish_ledger_snapshot()
        except BaseException as secondary:
            try:
                self._invalidate_ledger_snapshot(secondary)
            except BaseException:
                pass

    def _read_bulk(self, size, permit):
        self._check(USBDriverState.CLAIMED)

        return self._backend.bulk_read(
            size,
            owner=self._owner,
            permit=permit,
        )

    def read(self, size):
        with self._execution_gate.operation("read") as permit:

            self._require_operational()

            if (
                type(size) is not int
                or not 1 <= size <= self._config.read_chunk_size
            ):
                raise ValueError("Invalid USB read size")

            try:
                return self._read_bulk(size, permit)
            except BaseException as primary:
                self._bulk_failed("read", primary)
                raise

    def write(self, data):
        with self._execution_gate.operation("write") as permit:

            self._require_operational()

            if type(data) is not bytes:
                raise TypeError("USB write requires bytes")

            if not data:
                raise ValueError("Empty USB write")

            try:
                self._check(USBDriverState.CLAIMED)

                return self._backend.bulk_write(
                    data,
                    owner=self._owner,
                    permit=permit,
                )

            except BaseException as primary:
                self._bulk_failed("write", primary)
                raise

    def drain_rx(self):
        """Discard stale RX data until a bounded quiet period."""

        from time import monotonic, sleep

        with self._execution_gate.operation("drain_rx") as permit:

            self._require_operational()

            config = self._config
            started = monotonic()
            deadline = started + config.drain_timeout_s
            quiet_since = started
            discarded = 0

            try:
                while True:

                    now = monotonic()

                    if now >= deadline:
                        raise USBSessionError(
                            "RX drain deadline exceeded"
                        )

                    remaining = (
                        config.drain_max_bytes - discarded
                    )

                    if remaining <= 0:
                        raise USBSessionError(
                            "RX drain byte limit reached"
                        )

                    size = min(
                        config.read_chunk_size,
                        remaining,
                    )

                    data = self._read_bulk(size, permit)

                    now = monotonic()

                    if now >= deadline:
                        raise USBSessionError(
                            "RX drain deadline exceeded"
                        )

                    if data:
                        discarded += len(data)
                        quiet_since = now

                        if discarded >= config.drain_max_bytes:
                            raise USBSessionError(
                                "RX drain byte limit reached"
                            )

                    elif now - quiet_since >= config.quiet_period_s:
                        return discarded

                    # Avoid spinning when a read returns
                    # immediately without data.
                    remaining_time = deadline - monotonic()

                    if remaining_time > 0:
                        sleep(min(
                            config.poll_timeout_s,
                            remaining_time,
                        ))

            except BaseException as primary:
                self._bulk_failed("drain_rx", primary)
                raise

    def close(self):
        with self._execution_gate.operation("close") as permit:
            try:
                result = self._close_impl(permit)
            except BaseException:
                try:
                    self._publish_ledger_snapshot()
                except BaseException as secondary:
                    self._invalidate_ledger_snapshot(secondary)
                raise

            try:
                self._publish_ledger_snapshot()
            except BaseException as primary:
                self._invalidate_ledger_snapshot(primary)
                raise

            return result

    def _close_impl(self, permit):
        if self._cleanup_attempted:
            if not self._cleanup_complete:
                raise USBSessionError(
                    "Previous USB cleanup incomplete"
                )

            return

        if self._state is SessionState.OPENING:
            raise USBSessionError(
                "Concurrent close is unsupported"
            )

        try:
            complete = self._cleanup(permit)

        except BaseException as exc:
            self._record_error("close", exc)
            self._state = SessionState.FAULTED
            raise

        if self._cleanup_interrupt is not None:
            self._cleanup_complete = False
            self._state = SessionState.FAULTED
            raise self._cleanup_interrupt

        if not complete:
            self._state = SessionState.FAULTED

            error = USBSessionError(
                "USB cleanup incomplete"
            )

            if self._cleanup_operation_error is not None:
                raise error from self._cleanup_operation_error

            raise error

        self._state = SessionState.CLOSED
