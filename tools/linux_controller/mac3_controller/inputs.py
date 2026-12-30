"""Single controlling thread. Worker results cross the boundary through tickets."""

from enum import Enum
from time import monotonic

from .core.client import HIDFocusState
from .core.hid_protocol import HIDOperation
from .core.hid_keyboard import LOGICAL_USAGES
from .core.hid_keyboard_adapter import OrderedKeyboardAdapter
from .core.hid_ownership import HIDOwnershipError
from .core.managed_console_receiver import CommonQuery, InfoReply, RemoteCaptureError
from .managed_capture import ManagedCaptureTicket, screen_reply_to_frame

MANAGED_CAPTURE_ADMISSION_TIMEOUT = 5.0

from .core.models import (
    Operation,
)
from .core.models import (
    OperationKind as K,
)
from .core.models import (
    OperationPriority as P,
)
from .core.models import (
    OperationState as S,
)
from .core.models import (
    TransportState as T,
)


class OrderedCloseState(str, Enum):
    IDLE = "IDLE"
    DRAINING = "DRAINING"
    END_PENDING = "END_PENDING"
    END_ACKNOWLEDGED = "END_ACKNOWLEDGED"
    FAILED = "FAILED"


class InputEngine:
    def __init__(self, client, profile, warnings, *, ordered_keyboard=False, managed_capture=False):
        if type(ordered_keyboard) is not bool:
            raise TypeError("ordered_keyboard must be bool")
        if ordered_keyboard != (getattr(client, "ordered_hid_enabled", False) is True):
            raise ValueError("InputEngine and SerialClient keyboard modes must agree")
        if type(managed_capture) is not bool:
            raise TypeError("managed_capture must be bool")
        if managed_capture and not ordered_keyboard:
            raise ValueError("Captura gestionada requiere teclado HID ordenado")
        if (managed_capture and getattr(client, "managed_mouse_enabled", False) is True
                and getattr(client, "combined_capture_enabled", False) is not True):
            raise ValueError("Captura combinada no cualificada")
        self.ordered_keyboard = ordered_keyboard
        self.managed_capture = managed_capture
        self._focus_epoch = None
        self._layout_token = None
        self._close_state = OrderedCloseState.IDLE
        self._end_ticket = None
        self.client = client
        self.profile = profile
        self.warnings = warnings
        self.focused = True
        self.stopped = False
        self.transaction = None
        self.valid_capture = False
        self.pending = []
        self.presses = {}
        self.transmitted = set()
        self.confirmed = None
        self.keyboard = (ManagedKeyboardEngine(self) if ordered_keyboard
                         else KeyboardEngine(self))
        self.mouse = MouseEngine(self)

    @property
    def enabled(self):
        if self.ordered_keyboard:
            snap = self.client.hid_ownership_snapshot()
            return bool(self.focused and not self.stopped and snap
                        and snap.accepting and self._focus_epoch is None
                        and self._layout_token is None and self.transaction is None
                        and self._close_state is OrderedCloseState.IDLE)
        return (
            self.focused
            and not self.stopped
            and self.client.state == T.CONNECTED
            and not self.transaction
        )

    @property
    def capture_enabled(self):
        return bool(self.enabled and (not self.ordered_keyboard or (
            self.managed_capture and self.profile.capabilities.screen_capture
        )))

    @property
    def info_enabled(self):
        # EMUINFO is a common console command, not a screen capability.
        return bool(self.enabled and self.ordered_keyboard and self.managed_capture)

    def check(self):
        if not self.enabled:
            raise ValueError("Entradas suspendidas")

    def send(self, kind, data, *, release=False, key=None, receiver=None):
        if self.ordered_keyboard:
            raise ValueError("Operación legacy deshabilitada en teclado HID gestionado")
        if not release:
            self.check()
            if kind in (K.KEY_DOWN, K.KEY_TAP, K.TEXT) and (
                self.mouse.dx or self.mouse.dy
            ):
                self.mouse.flush()
        priority = P.CRITICAL if release else P.EXCLUSIVE if receiver else P.NORMAL
        t = self.client.submit(
            Operation(kind, data, priority, self.client.generation),
            receiver,
            self.presses.pop(key, None) if release else None,
        )
        if key is not None:
            if not release and t.result.state != S.REJECTED:
                self.presses[key] = t
            self.pending.append((t, key, release))
        if t.result.state == S.REJECTED and not release:
            raise ValueError(t.result.detail)
        return t

    def poll(self):
        if self.ordered_keyboard:
            self._poll_managed_capture()
            if self._close_state is OrderedCloseState.IDLE:
                self._poll_ordered_focus()
            else:
                self._poll_ordered_close()
            return
        if self.transaction and self.transaction.done.is_set():
            if self.transaction.result.state == S.ACKNOWLEDGED:
                self.valid_capture = True
            self.transaction = None
        if self.client.state == T.ERROR and not self.stopped:
            self.shutdown()
        while self.pending and self.pending[0][0].done.is_set():
            t, key, release = self.pending.pop(0)
            if t.result.state == S.UNCONFIRMED:
                if release:
                    self.transmitted.discard(key)
                else:
                    self.transmitted.add(key)
            elif t.dependency and t.dependency.result.state == S.REJECTED:
                continue
            elif release or t.result.write_attempted:
                self.warnings.append(
                    f"{key} · estado remoto incierto ({t.result.detail})"
                )
        if self.enabled and (not self.mouse.last or self.mouse.last.done.is_set()):
            self.mouse.flush()

    def focus(self, active):
        if self.ordered_keyboard:
            if self.stopped or self._close_state is not OrderedCloseState.IDLE or self.focused == active:
                return
            self.focused = active
            if not active:
                try:
                    self._focus_epoch = self.client.hid_suspend(epoch=self._focus_epoch
                        if self._focus_epoch is not None else self.keyboard.epoch)
                except HIDOwnershipError as exc:
                    self._fail_ordered(exc)
            else:
                self._poll_ordered_focus()
            return
        self.focused = active
        if not active:
            self.client.invalidate()
            self.mouse.discard()
            self.mouse.button(False)
            self.keyboard.release_all()

    def _fail_ordered(self, reason):
        if isinstance(self.transaction, ManagedCaptureTicket):
            self.transaction.abandon(reason)
        if not self.stopped:
            self.stopped = True
            self.client.abort_hid_ownership(str(reason))
            self.warnings.append(f"Teclado HID · estado remoto incierto ({reason})")

    def _poll_ordered_focus(self):
        if self.stopped or self._close_state is not OrderedCloseState.IDLE:
            return
        snap = self.client.hid_ownership_snapshot()
        if self.client.state == T.ERROR or (snap and snap.focus_state is HIDFocusState.TERMINAL):
            self._fail_ordered(snap.fault if snap and snap.fault else "sesión terminada")
            return
        if (self.focused and self._layout_token is None and self.transaction is None
                and self._focus_epoch is not None and snap
                and snap.focus_state is HIDFocusState.SUSPENDED):
            try:
                if self.client.hid_resume(self._focus_epoch):
                    self.keyboard = ManagedKeyboardEngine(self)
                    self._focus_epoch = None
            except HIDOwnershipError as exc:
                self._fail_ordered(exc)

    def begin_layout_change(self):
        """Close admission in the same epoch barrier used for focus loss."""
        if not self.ordered_keyboard:
            raise ValueError("Cambio gestionado requiere teclado HID")
        self.check()
        token = object()
        try:
            self._focus_epoch = self.client.hid_suspend(epoch=self.keyboard.epoch)
        except HIDOwnershipError as exc:
            self._fail_ordered(exc)
            raise ValueError(str(exc)) from exc
        self._layout_token = token
        return token

    def layout_ready(self, token):
        """True only for a live, acknowledged-empty layout barrier."""
        if token is None or token is not self._layout_token:
            raise ValueError("Barrera de distribución obsoleta")
        snap = self.client.hid_ownership_snapshot()
        if (self.stopped or self.client.state != T.CONNECTED or snap is None
                or snap.focus_epoch != self._focus_epoch
                or snap.focus_state not in (HIDFocusState.DRAINING, HIDFocusState.SUSPENDED)):
            self._fail_ordered("Barrera de distribución interrumpida")
            raise ValueError("No se confirmó la liberación del teclado HID")
        if snap.focus_state is HIDFocusState.DRAINING:
            return False
        if (snap.confirmed != frozenset() or snap.desired or snap.pending
                or snap.queued_count or snap.owners or snap.accepting):
            self._fail_ordered("Barrera de distribución no vacía")
            raise ValueError("Estado de liberación HID incoherente")
        return True

    def finish_layout_change(self, token):
        if not self.layout_ready(token):
            raise ValueError("Liberaciones HID todavía pendientes")
        # A simultaneous focus loss retains the suspension until focus returns.
        if self.focused:
            try:
                if not self.client.hid_resume(self._focus_epoch):
                    raise HIDOwnershipError("Reanudación de distribución rechazada")
                self.keyboard = ManagedKeyboardEngine(self)
                self._focus_epoch = None
            except HIDOwnershipError as exc:
                self._fail_ordered(exc)
                raise ValueError(str(exc)) from exc
        self._layout_token = None

    def abort_layout_change(self, token):
        if token is not None and token is self._layout_token:
            self._fail_ordered("Cambio de distribución HID cancelado")
            self._layout_token = None

    @property
    def ordered_close_state(self):
        return self._close_state

    @property
    def ordered_close_pending(self):
        return self._close_state in (OrderedCloseState.DRAINING, OrderedCloseState.END_PENDING)

    def begin_ordered_close(self):
        """Nonblocking close request; keep polling until ACK or terminal error."""
        if not self.ordered_keyboard:
            raise ValueError("Cierre gestionado requiere teclado HID")
        if self._close_state is not OrderedCloseState.IDLE:
            return
        self._close_state = OrderedCloseState.DRAINING
        self.focused = False
        # A pending layout callback now holds a stale token; it must not resume.
        self._layout_token = None
        if isinstance(self.transaction, ManagedCaptureTicket):
            self.transaction.abandon("Cierre del controlador")
        try:
            if self.stopped:
                raise HIDOwnershipError("Sesión HID ya terminada")
            epoch = self._focus_epoch if self._focus_epoch is not None else self.keyboard.epoch
            self._focus_epoch = self.client.hid_begin_close(epoch=epoch)
        except HIDOwnershipError as exc:
            self._fail_ordered_close(exc)
            return
        self._poll_ordered_close()

    def _fail_ordered_close(self, reason):
        self._close_state = OrderedCloseState.FAILED
        self._fail_ordered(reason)
        self.client.stop()

    def _poll_ordered_close(self):
        if not self.ordered_close_pending:
            return
        try:
            self.client.hid_close_progress()
            snap = self.client.hid_ownership_snapshot()
            if self._close_state is OrderedCloseState.DRAINING:
                if (self.client.state != T.CONNECTED or snap is None
                        or snap.focus_epoch != self._focus_epoch
                        or snap.focus_state not in (HIDFocusState.DRAINING, HIDFocusState.SUSPENDED)):
                    raise HIDOwnershipError("Liberación previa a END no confirmada")
                if snap.focus_state is HIDFocusState.DRAINING:
                    return
                if (snap.confirmed != frozenset() or snap.desired or snap.pending
                        or snap.queued_count or snap.owners or snap.accepting):
                    raise HIDOwnershipError("Barrera de cierre no vacía")
                self._end_ticket = self.client.submit_hid(HIDOperation.END)
                self._close_state = OrderedCloseState.END_PENDING
            ticket = self._end_ticket
            if ticket.done.is_set():
                if ticket.result.state != S.ACKNOWLEDGED or not self.client.ordered_end_acknowledged:
                    raise HIDOwnershipError("END no confirmado: " + str(ticket.result.detail))
                self._close_state = OrderedCloseState.END_ACKNOWLEDGED
                self.stopped = True
                # END is proven, but worker termination/USB cleanup is separate.
                self.client.stop()
            elif (self.client.state != T.CONNECTED
                    or (snap and snap.focus_state is HIDFocusState.TERMINAL
                        and not self.client.ordered_end_acknowledged)):
                raise HIDOwnershipError("Sesión terminada antes de confirmar END")
        except HIDOwnershipError as exc:
            self._fail_ordered_close(exc)

    def shutdown(self):
        if self.ordered_keyboard:
            self.focused = False
            if self.ordered_close_pending:
                self._fail_ordered_close("Cierre gestionado interrumpido")
            elif self._close_state is not OrderedCloseState.END_ACKNOWLEDGED:
                self._fail_ordered("Cierre del controlador")
            return
        self.stopped = True
        self.focus(False)
        if self.transaction:
            self.transaction.cancel()

    def _finish_managed_capture(self, t, *, frame=None, info=None, reason=None):
        t.finish(frame=frame, info=info, reason=reason)
        self.transaction = None
        if reason is not None:
            label = "Información HID" if t.query is CommonQuery.INFO else "Captura HID"
            self.warnings.append(f"{label} · {reason}")
        elif t.query is not CommonQuery.INFO:
            self.valid_capture = True

    def _poll_managed_capture(self):
        t = self.transaction
        if not isinstance(t, ManagedCaptureTicket):
            return
        worker = t._worker
        snap = self.client.hid_ownership_snapshot()
        if (self.stopped or self._close_state is not OrderedCloseState.IDLE
                or self.client.state != T.CONNECTED or snap is None
                or snap.focus_epoch != t.epoch or snap.focus_state is HIDFocusState.TERMINAL):
            t.abandon("Captura HID interrumpida por cierre o pérdida de sesión")
            if self._close_state is OrderedCloseState.IDLE and not self.stopped:
                self._fail_ordered(t._abandoned)
        if t._abandoned is not None:
            if worker is None or worker.done.is_set():
                self._finish_managed_capture(t, reason=t._abandoned)
            return
        if worker is None:
            if monotonic() >= t.admission_deadline:
                self._fail_ordered("Tiempo de admisión de captura HID agotado")
                self._finish_managed_capture(t, reason=t._abandoned)
                return
            if snap.focus_state is HIDFocusState.DRAINING:
                return
            if (snap.focus_state is not HIDFocusState.SUSPENDED
                    or snap.confirmed != frozenset() or snap.desired or snap.pending
                    or snap.queued_count or snap.owners or snap.accepting or snap.fault):
                self._fail_ordered("Barrera de captura HID incoherente")
                self._finish_managed_capture(t, reason=t._abandoned)
                return
            worker = self.client.submit_suspended_common(t.query, epoch=t.epoch)
            if worker.result.state is S.REJECTED:
                # The only retry is an explicitly local no-wire busy rejection.
                # Never resubmit an admitted cycle.
                if (worker.result.detail == "Managed console busy"
                        and not worker.result.write_attempted):
                    return
                self._finish_managed_capture(t, reason=worker.result.detail)
                return
            t._worker = worker
        if not worker.done.is_set():
            return
        # Re-read after the completion event, not the pre-completion snapshot.
        snap = self.client.hid_ownership_snapshot()
        reply = worker.common_response
        if (self.client.state != T.CONNECTED or snap is None
                or snap.focus_epoch != t.epoch or snap.focus_state is not HIDFocusState.SUSPENDED
                or not worker.temporary_end_acknowledged or not worker.replacement_begin_acknowledged
                or (getattr(self.client, "managed_mouse_enabled", False) is True
                    and not worker.replacement_mouse_acknowledged)
                or snap.confirmed != frozenset() or snap.desired or snap.pending
                or snap.queued_count or snap.owners or snap.accepting or snap.fault):
            self._fail_ordered(worker.result.detail or "Readquisición HID no confirmada")
            self._finish_managed_capture(t, reason=t._abandoned)
            return
        if worker.result.state is S.FAILED and isinstance(reply, RemoteCaptureError):
            self._finish_managed_capture(t, reason=reply.message)
            return
        if worker.result.state is not S.ACKNOWLEDGED:
            self._fail_ordered(worker.result.detail or "Resultado de captura HID incoherente")
            self._finish_managed_capture(t, reason=t._abandoned)
            return
        if t.query is CommonQuery.INFO:
            if not isinstance(reply, InfoReply):
                self._fail_ordered("Respuesta de información HID incoherente")
                self._finish_managed_capture(t, reason=t._abandoned)
                return
            self._finish_managed_capture(t, info=reply)
            return
        try:
            frame = screen_reply_to_frame(reply, self.profile.machine_id)
        except Exception as exc:
            # The wire and replacement lease are confirmed; local rendering
            # failure is not a transport fault.
            self._finish_managed_capture(t, reason=str(exc))
            return
        self._finish_managed_capture(t, frame=frame)

    def _begin_managed_query(self, query):
        try:
            self._focus_epoch = self.client.hid_suspend(epoch=self.keyboard.epoch)
        except HIDOwnershipError as exc:
            self._fail_ordered(exc)
            raise ValueError(str(exc)) from exc
        t = ManagedCaptureTicket(query, self._focus_epoch,
                                 monotonic()+MANAGED_CAPTURE_ADMISSION_TIMEOUT)
        self.transaction = t
        return t

    def request_info(self):
        if not self.info_enabled:
            raise ValueError("Información no habilitada en teclado HID gestionado")
        return self._begin_managed_query(CommonQuery.INFO)

    def capture(self, *, lcd=False):
        if type(lcd) is not bool:
            raise TypeError("lcd must be bool")
        if self.ordered_keyboard:
            if not self.capture_enabled:
                raise ValueError("Captura no habilitada en teclado HID gestionado")
            return self._begin_managed_query(
                CommonQuery.LCD_SCREEN if lcd else CommonQuery.MACHINE_SCREEN)
        if lcd:
            raise ValueError("Captura LCD requiere modo gestionado")
        self.check()
        self.mouse.discard()
        self.client.invalidate(motion_only=True)
        cmd, receiver = self.profile.capture()
        self.transaction = self.send(K.CAPTURE, cmd, receiver=receiver)
        return self.transaction


class KeyboardEngine:
    def __init__(self, engine):
        self.engine = engine
        self.profile = engine.profile
        self.leases = {}

    def canonical(self, key):
        return self.profile.modifiers.get(key, key)

    def hold(self, key, owner):
        self.engine.check()
        name = self.canonical(key)
        if name not in self.leases:
            self.engine.send(K.KEY_DOWN, self.profile.key(name, True), key=name)
            self.leases[name] = set()
        self.leases[name].add((key, owner))

    def release(self, key, owner):
        name = self.canonical(key)
        owners = self.leases.get(name)
        if not owners:
            return
        owners.discard((key, owner))
        if not owners:
            del self.leases[name]
            return self.engine.send(
                K.KEY_UP, self.profile.key(name, False), release=True, key=name
            )

    def release_all(self):
        for owners in reversed(tuple(self.leases.values())):
            for key, owner in tuple(owners):
                self.release(key, owner)

    def toggle(self, key):
        if (key, "sticky") in self.leases.get(self.canonical(key), ()):
            self.release(key, "sticky")
        else:
            self.hold(key, "sticky")

    def tap(self, key):
        if self.canonical(key) in self.leases:
            raise ValueError("Tecla mantenida")
        return self.engine.send(K.KEY_TAP, self.profile.key(key))

    def combo(self, mods, key):
        owner = object()
        held = []
        try:
            for mod in mods:
                self.hold(mod, owner)
                held.append(mod)
            return self.tap(key)
        finally:
            for mod in reversed(held):
                self.release(mod, owner)

    def text(self, value):
        if self.leases:
            raise ValueError("Libera las teclas antes de enviar texto")
        return self.engine.send(K.TEXT, self.profile.text(value))


class ManagedKeyboardEngine:
    """One immutable producer per focus epoch; projection is not an ACK."""
    def __init__(self, engine):
        self.engine = engine
        self.adapter = OrderedKeyboardAdapter(engine.client)
        snap = self.adapter.snapshot()
        self.epoch = 0 if snap is None else snap.focus_epoch

    @property
    def leases(self):
        snap = self.adapter.snapshot()
        if snap is None or snap.focus_epoch != self.epoch:
            return {}
        names = {usage: name for name, usage in LOGICAL_USAGES.items()}
        return {names[usage]: frozenset((names[usage], owner) for owner in owners)
                for usage, owners in snap.owners}

    def canonical(self, key):
        return key

    def _check(self):
        self.engine.check()
        if self.engine.keyboard is not self:
            raise ValueError("Productor HID de una generación anterior")

    def hold(self, key, owner):
        self._check()
        return self.adapter.hold(key, owner)

    def release(self, key, owner):
        self._check()
        return self.adapter.release(key, owner)

    def toggle(self, key):
        self._check()
        return self.adapter.toggle(key, "sticky")

    def tap(self, key):
        self._check()
        return self.adapter.tap(key, "tap")

    def combo(self, mods, key):
        self._check()
        return self.adapter.combo(tuple(mods), key, "combo")

    def release_all(self):
        self._check()
        return self.adapter.release_all()

    def text(self, value):
        raise ValueError("Texto legacy deshabilitado en teclado HID gestionado")


class MouseEngine:
    def __init__(self, engine):
        self.engine = engine
        self.last = None
        self.pressed = False
        self.discard()

    def discard(self):
        self.dx = self.dy = self.samples = 0

    def move(self, dx, dy):
        if self.engine.ordered_keyboard:
            raise ValueError("Ratón no habilitado en teclado HID gestionado")
        self.engine.check()
        if self.samples >= 256 or max(abs(self.dx + dx), abs(self.dy + dy)) > 32767:
            self.flush()
        if max(abs(dx), abs(dy)) > 32767:
            raise ValueError("Delta fuera de rango")
        self.dx += dx
        self.dy += dy
        self.samples += 1

    def flush(self):
        if not (self.dx or self.dy):
            self.discard()
            return
        data = self.engine.profile.mouse(self.dx, self.dy, self.pressed)
        self.discard()
        self.last = self.engine.send(K.MOUSE_MOVE, data)
        return self.last

    def button(self, pressed):
        if self.engine.ordered_keyboard:
            raise ValueError("Ratón no habilitado en teclado HID gestionado")
        if self.pressed == pressed:
            return
        if pressed:
            self.engine.check()
        try:
            self.flush()
        finally:
            if not pressed:
                self._button(False)
        if pressed:
            self._button(True)

    def _button(self, pressed):
        t = self.engine.send(
            K.MOUSE_BUTTON,
            self.engine.profile.mouse(0, 0, pressed),
            release=not pressed,
            key="Mouse",
        )
        self.pressed = pressed
        return t
