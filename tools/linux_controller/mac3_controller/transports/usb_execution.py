"""Single-owner execution gate for a USB transport session.

The first admitted public operation binds the gate
irreversibly to the current Thread object.

Contexts must be entered and exited on the owner thread,
in properly nested order.

Ordinary synchronous callbacks outside the admission
lock are supported. Calls from signal handlers,
finalizers or asynchronous instrumentation interrupting
the gate's critical sections are not supported.

No USB access, worker creation or resource ownership
accounting is performed here.
"""

from dataclasses import dataclass
from enum import Enum, auto
from threading import Lock, current_thread


class USBExecutionError(RuntimeError):
    """Execution authorization contract violation."""


class ExecutionState(Enum):
    UNBOUND = auto()
    IDLE = auto()
    BUSY = auto()


class _ContextState(Enum):
    NEW = auto()
    ACTIVE = auto()
    FINISHED = auto()


@dataclass(frozen=True, slots=True)
class ExecutionSnapshot:
    """Immutable diagnostic snapshot."""

    state: ExecutionState
    operation: str | None
    backend_operation: str | None


class _ExecutionContext:
    """Single-use context with recoverable rejected exit."""

    def __init__(self, gate, name, *, backend=False, permit=None):
        self._gate = gate
        self._name = name
        self._backend = backend
        self._parent_permit = permit
        self._token = object()
        self._state = _ContextState.NEW

    def __enter__(self):
        return self._gate._enter_context(self)

    def __exit__(self, exc_type, exc_value, traceback):
        self._gate._exit_context(self)

        # Never suppress an exception from the body.
        return False


class USBExecutionGate:
    """Irreversible thread affinity and non-reentrant execution."""

    def __init__(self):
        self._lock = Lock()
        self._owner_thread = None
        self._permit = None
        self._operation = None
        self._backend_token = None
        self._backend_operation = None

    @staticmethod
    def _validate_name(name):
        if type(name) is not str or not name.strip():
            raise ValueError("Nonempty operation name required")

    def snapshot(self):
        """Read a consistent diagnostic snapshot."""

        with self._lock:
            if self._owner_thread is None:
                state = ExecutionState.UNBOUND
            elif self._permit is None:
                state = ExecutionState.IDLE
            else:
                state = ExecutionState.BUSY

            return ExecutionSnapshot(
                state=state,
                operation=self._operation,
                backend_operation=self._backend_operation,
            )

    def operation(self, name):
        """Create a single-use public operation context."""

        return _ExecutionContext(self, name)

    def backend_operation(self, permit, name):
        """Create a backend context tied to a public permit."""

        return _ExecutionContext(
            self,
            name,
            backend=True,
            permit=permit,
        )

    def _enter_context(self, context):
        self._validate_name(context._name)

        thread = current_thread()

        with self._lock:
            if context._gate is not self:
                raise USBExecutionError(
                    "Foreign execution context"
                )

            if context._state is not _ContextState.NEW:
                raise USBExecutionError(
                    "Execution context already used"
                )

            if (
                self._owner_thread is not None
                and self._owner_thread is not thread
            ):
                raise USBExecutionError(
                    "Foreign execution thread"
                )

            if context._backend:
                if self._owner_thread is not thread:
                    raise USBExecutionError(
                        "Foreign backend execution thread"
                    )

                if (
                    context._parent_permit is None
                    or self._permit is not context._parent_permit
                ):
                    raise USBExecutionError(
                        "Invalid or expired execution permit"
                    )

                if self._backend_token is not None:
                    raise USBExecutionError(
                        "Reentrant backend operation"
                    )

                self._backend_token = context._token
                self._backend_operation = context._name
                context._state = _ContextState.ACTIVE

                return None

            if self._permit is not None:
                raise USBExecutionError(
                    "Reentrant public operation"
                )

            if self._owner_thread is None:
                self._owner_thread = thread

            self._permit = context._token
            self._operation = context._name
            context._state = _ContextState.ACTIVE

            return context._token

    def _exit_context(self, context):
        thread = current_thread()

        with self._lock:
            if context._gate is not self:
                raise USBExecutionError(
                    "Foreign execution context"
                )

            if self._owner_thread is not thread:
                raise USBExecutionError(
                    "Foreign execution finalization thread"
                )

            if context._state is not _ContextState.ACTIVE:
                raise USBExecutionError(
                    "Execution context is not active"
                )

            if context._backend:
                if self._permit is not context._parent_permit:
                    raise USBExecutionError(
                        "Expired parent execution permit"
                    )

                if self._backend_token is not context._token:
                    raise USBExecutionError(
                        "Invalid backend execution token"
                    )

                self._backend_token = None
                self._backend_operation = None
                context._state = _ContextState.FINISHED

                return

            if self._permit is not context._token:
                raise USBExecutionError(
                    "Invalid public execution token"
                )

            if self._backend_token is not None:
                raise USBExecutionError(
                    "Backend operation still active"
                )

            self._operation = None
            self._permit = None
            context._state = _ContextState.FINISHED
