"""Conservative USB resource ownership accounting.

This module performs no USB operations.

The transport worker is the sole writer of the ledger.
Observed sysfs driver state is not proof of ownership.
"""

from dataclasses import dataclass
from enum import Enum, auto

from .usb_discovery import USBInstance


class USBOwnershipError(RuntimeError):
    """Invalid ownership transition."""


class ResourceState(Enum):
    NOT_ACQUIRED = auto()
    ACQUIRING = auto()
    ACQUIRED = auto()
    RELEASING = auto()
    UNCERTAIN = auto()


class USBResource(Enum):
    HANDLE = auto()
    CDC_DETACH = auto()
    DATA_INTERFACE = auto()


class CleanupAction(Enum):
    RELEASE_DATA = auto()
    RESTORE_CDC = auto()
    DISPOSE_HANDLE = auto()


@dataclass(frozen=True, slots=True)
class OwnershipEvent:
    resource: USBResource
    previous: ResourceState
    current: ResourceState
    operation: str
    detail: str = ""


class USBOwnership:
    """Single-session resource ledger.

    A ledger must not be reused for a different USB instance.
    All mutations must occur in the transport worker.
    """

    def __init__(self, instance: USBInstance):
        if not isinstance(instance, USBInstance):
            raise TypeError("USBInstance required")

        self._instance = instance

        self._states = {
            resource: ResourceState.NOT_ACQUIRED
            for resource in USBResource
        }

        self._events = []
        self._errors = []
        self._faulted = False
        self._closing = False
        self._restored = False
        self._finished = False
        self._handle_dispose_attempted = False

    @property
    def instance(self):
        return self._instance

    @property
    def events(self):
        return tuple(self._events)

    @property
    def errors(self):
        return tuple(self._errors)

    @property
    def faulted(self):
        return self._faulted

    @property
    def closing(self):
        return self._closing

    @property
    def finished(self):
        return self._finished

    def state(self, resource):
        return self._states[resource]

    @property
    def ready_candidate(self):
        """Ownership prerequisite only; not transport READY."""

        return (
            not self._faulted
            and not self._closing
            and not self._finished
            and all(
                state is ResourceState.ACQUIRED
                for state in self._states.values()
            )
        )

    @property
    def cleanup_complete(self):
        return (
            self._finished
            and self._restored
            and not self._errors
            and all(
                state is ResourceState.NOT_ACQUIRED
                for state in self._states.values()
            )
        )

    def _require(self, condition, message):
        if not condition:
            raise USBOwnershipError(message)

    def _transition(
        self,
        resource,
        expected,
        target,
        operation,
        detail="",
    ):
        self._require(
            not self._finished,
            "Session already finished",
        )

        previous = self.state(resource)

        self._require(
            previous is expected,
            f"{resource.name}: expected {expected.name}, "
            f"observed {previous.name}",
        )

        self._states[resource] = target

        self._events.append(
            OwnershipEvent(
                resource,
                previous,
                target,
                operation,
                detail,
            )
        )

    def begin_acquire(self, resource):
        self._require(
            not self._faulted
            and not self._closing
            and not self._finished,
            "Acquisition forbidden in current session",
        )

        if resource is USBResource.CDC_DETACH:
            self._require(
                self.state(USBResource.HANDLE)
                is ResourceState.ACQUIRED,
                "Handle must be acquired first",
            )

        elif resource is USBResource.DATA_INTERFACE:
            self._require(
                self.state(USBResource.HANDLE)
                is ResourceState.ACQUIRED
                and self.state(USBResource.CDC_DETACH)
                is ResourceState.ACQUIRED,
                "Handle and CDC detach required",
            )

        self._transition(
            resource,
            ResourceState.NOT_ACQUIRED,
            ResourceState.ACQUIRING,
            "begin_acquire",
        )

    def acquire_succeeded(self, resource):
        self._transition(
            resource,
            ResourceState.ACQUIRING,
            ResourceState.ACQUIRED,
            "acquire_succeeded",
        )

    def acquire_failed(
        self,
        resource,
        detail,
        *,
        confirmed_no_effect=False,
    ):
        """Record an acquisition failure.

        confirmed_no_effect requires independent evidence.
        An exception alone is not sufficient evidence.
        """

        target = (
            ResourceState.NOT_ACQUIRED
            if confirmed_no_effect
            else ResourceState.UNCERTAIN
        )

        self._transition(
            resource,
            ResourceState.ACQUIRING,
            target,
            "acquire_failed",
            str(detail),
        )

        self._faulted = True

        if target is ResourceState.UNCERTAIN:
            self._errors.append(
                f"{resource.name}: uncertain acquisition: "
                f"{detail}"
            )

    def mark_fault(self):
        self._require(
            not self._finished,
            "Session already finished",
        )

        self._faulted = True

    def begin_cleanup(self):
        self._require(
            not self._finished,
            "Session already finished",
        )

        self._require(
            not any(
                state in (
                    ResourceState.ACQUIRING,
                    ResourceState.RELEASING,
                )
                for state in self._states.values()
            ),
            "An operation is still unresolved",
        )

        self._closing = True

    def cleanup_actions(
        self,
        *,
        same_instance=False,
        interfaces_free=False,
    ):
        """Return ownership-authorized cleanup candidates.

        same_instance and interfaces_free must come from
        fresh external revalidation.

        These candidates are not atomic USB permissions.
        The backend must revalidate before executing them.
        """

        if not self._closing or self._finished:
            return ()

        handle = self.state(USBResource.HANDLE)
        detach = self.state(USBResource.CDC_DETACH)
        data = self.state(USBResource.DATA_INTERFACE)

        # Local disposal is permitted even if opening
        # the handle had an uncertain outcome.
        # This does not authorize release or attach.
        if handle is ResourceState.UNCERTAIN:
            if self._handle_dispose_attempted:
                return ()

            return (CleanupAction.DISPOSE_HANDLE,)

        if handle is not ResourceState.ACQUIRED:
            return ()

        if (
            same_instance
            and data is ResourceState.ACQUIRED
        ):
            return (CleanupAction.RELEASE_DATA,)

        if (
            same_instance
            and interfaces_free
            and detach is ResourceState.ACQUIRED
            and data is ResourceState.NOT_ACQUIRED
        ):
            return (CleanupAction.RESTORE_CDC,)

        # Closing our own handle is permitted even if
        # the physical device disappeared or changed.
        return (CleanupAction.DISPOSE_HANDLE,)

    def begin_release(
        self,
        resource,
        *,
        same_instance=False,
        interfaces_free=False,
    ):
        action = {
            USBResource.HANDLE:
                CleanupAction.DISPOSE_HANDLE,
            USBResource.CDC_DETACH:
                CleanupAction.RESTORE_CDC,
            USBResource.DATA_INTERFACE:
                CleanupAction.RELEASE_DATA,
        }[resource]

        self._require(
            action in self.cleanup_actions(
                same_instance=same_instance,
                interfaces_free=interfaces_free,
            ),
            f"Cleanup not authorized: {resource.name}",
        )

        expected = ResourceState.ACQUIRED

        if (
            resource is USBResource.HANDLE
            and self.state(resource)
            is ResourceState.UNCERTAIN
        ):
            expected = ResourceState.UNCERTAIN

        self._transition(
            resource,
            expected,
            ResourceState.RELEASING,
            "begin_release",
        )

        if resource is USBResource.HANDLE:
            self._handle_dispose_attempted = True

    def release_succeeded(self, resource):
        self._transition(
            resource,
            ResourceState.RELEASING,
            ResourceState.NOT_ACQUIRED,
            "release_succeeded",
        )

        if resource is USBResource.HANDLE:
            # Disposing a handle does not prove that
            # external driver state was restored.
            for dependent in (
                USBResource.DATA_INTERFACE,
                USBResource.CDC_DETACH,
            ):
                if self.state(dependent) is ResourceState.ACQUIRED:
                    self._transition(
                        dependent,
                        ResourceState.ACQUIRED,
                        ResourceState.UNCERTAIN,
                        "handle_disposed_without_confirmation",
                    )

                    self._faulted = True

                    self._errors.append(
                        f"{dependent.name}: "
                        "cleanup not confirmed before dispose"
                    )

    def release_failed(self, resource, detail):
        self._transition(
            resource,
            ResourceState.RELEASING,
            ResourceState.UNCERTAIN,
            "release_failed",
            str(detail),
        )

        self._faulted = True

        self._errors.append(
            f"{resource.name}: uncertain release: {detail}"
        )

    def finish_cleanup(self, *, restored_verified):
        self._require(
            self._closing and not self._finished,
            "Cleanup not active",
        )

        self._require(
            not any(
                state in (
                    ResourceState.ACQUIRING,
                    ResourceState.RELEASING,
                )
                for state in self._states.values()
            ),
            "An operation is still unresolved",
        )

        self._restored = restored_verified is True
        self._finished = True

        if not self._restored:
            self._faulted = True
            self._errors.append(
                "Original driver state not verified"
            )

        for resource, state in self._states.items():
            if state is not ResourceState.NOT_ACQUIRED:
                self._faulted = True
                self._errors.append(
                    f"{resource.name}: final state "
                    f"{state.name}"
                )

        return self.cleanup_complete


@dataclass(frozen=True, slots=True)
class OwnershipSnapshot:
    """Immutable observation of ownership at a stable boundary."""

    instance: USBInstance
    states: tuple[tuple[USBResource, ResourceState], ...]
    events: tuple[OwnershipEvent, ...]
    errors: tuple[str, ...]
    faulted: bool
    closing: bool
    finished: bool
    ready_candidate: bool
    cleanup_complete: bool

    def state(self, resource: USBResource) -> ResourceState:
        for candidate, value in self.states:
            if candidate is resource:
                return value
        raise KeyError(resource)

    @classmethod
    def capture(cls, ledger):
        return cls(
            instance=ledger.instance,
            states=tuple(
                (resource, ledger.state(resource))
                for resource in USBResource
            ),
            events=tuple(ledger.events),
            errors=tuple(ledger.errors),
            faulted=ledger.faulted,
            closing=ledger.closing,
            finished=ledger.finished,
            ready_candidate=ledger.ready_candidate,
            cleanup_complete=ledger.cleanup_complete,
        )
