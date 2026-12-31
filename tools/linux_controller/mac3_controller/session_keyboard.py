"""Opt-in keyboard widget bound to the manager's published session view.

No placeholder geometry, no automatic fallback to Mac3. Never transfers
local gestures across views; wire ownership remains with InputEngine.
"""
from .core.hid_keyboard import LOGICAL_USAGES
from .keyboard import positions, WIDTHS
from .layouts import rows
from .managed_usb_keyboard import Panel, qualified_positions


def row_positions(keys, width):
    """Generic profile-selected rows; no Mac3 navigation block assumptions."""
    height=min(44, 248/len(keys))
    for i,row in enumerate(keys):
        weights=[WIDTHS.get(k.name,1) for k in row]
        unit=width/sum(weights)
        x=0
        for key,weight in zip(row,weights,strict=True):
            right=x+weight*unit
            yield key,x,i*height,right,(i+1)*height
            x=right


def keyboard_plan(profile, layout):
    grid=rows(profile,layout)
    names=[k.name for row in grid for k in row]
    if not grid or any(not row for row in grid) or len(names)!=len(set(names)):
        raise ValueError("Geometría de teclado vacía o con posiciones duplicadas")
    geometry=getattr(profile,"keyboard_geometry",None)
    if geometry=="mac3_extended":
        positioner=positions
    elif geometry=="rows":
        positioner=row_positions
    else:
        raise ValueError("Geometría de teclado no cualificada")
    # Validate geometry before it can be installed in a widget.
    tuple(positioner(grid,1000))
    return grid,positioner


class SessionKeyboardPanel(Panel):
    def __init__(self,parent,app):
        self._view=None
        self.active_layout=None
        self._positioner=None
        self.key_rows=()
        super().__init__(parent,app)

    def _current(self):
        return self._view is not None and self.app.manager.active_profile_view is self._view

    def _retire(self):
        self.cancel_gestures()
        self._view=None
        self.profile=None
        self.active_layout=None
        self.key_rows=()
        self._positioner=None
        self.delete("all")
        self.boxes.clear()

    def _install(self,view,layout,plan):
        self.cancel_gestures()
        self._view=view
        self.profile=view.profile
        self.active_layout=layout
        self.key_rows,self._positioner=plan
        self.draw()

    def sync_session(self,preferred_layout):
        """Called on the Tk owner thread, before enabling new UI actions."""
        view=self.app.manager.active_profile_view
        if view is self._view:
            return False
        self._retire()
        if view is None:
            return True
        supported=view.profile.supported_keyboard_layouts
        # The existing legends/preferences are qualified for US and ES.
        # Choose a supported local layout without overwriting preferences.
        choices=tuple(x for x in supported if x in ("US","ES"))
        if not choices:
            raise ValueError("Perfil sin distribución de teclado compatible")
        layout=preferred_layout if preferred_layout in choices else choices[0]
        plan=keyboard_plan(view.profile,layout)
        qualified_positions(view.profile)
        if self.app.manager.active_profile_view is not view:
            return True
        self._install(view,layout,plan)
        return True

    def rebuild(self,layout):
        # Base constructor calls this with the placeholder. Do not draw it.
        if self._view is None:
            self._retire()
            return
        if not self._current():
            self._retire()
            return
        if layout!=self.active_layout:
            raise ValueError("Cambio de distribución requiere barrera HID")
        self.draw()

    def apply_layout(self,layout,token):
        if not self._current():
            raise ValueError("Sesión de teclado retirada")
        view=self._view
        if layout not in ("US","ES"):
            raise ValueError("Distribución de teclado no soportada")
        plan=keyboard_plan(view.profile,layout)
        if not view.engine.layout_ready(token):
            raise ValueError("Liberaciones HID todavía pendientes")
        if not self._current():
            raise ValueError("Sesión de teclado retirada")
        self._install(view,layout,plan)

    def allowed(self,name):
        return bool(self._current() and LOGICAL_USAGES.get(name) in self._view.binding.usages
                    and super().allowed(name))

    def draw(self):
        self.delete("all")
        self.boxes.clear()
        if not self._current() or not self.palette:
            return
        for key,x,y,r,b in self._positioner(self.key_rows,max(1,self.winfo_width()-12)):
            self.boxes[key.name]=(round(x)+8,y+3,round(r)+4,b-3,key)
            self.paint(key.name)

    def paint(self,name):
        if self._current():
            super().paint(name)

    def update_keys(self):
        if not self._current():
            if self._view is not None:
                self._retire()
            return
        super().update_keys()

    def press(self,event):
        if self._current():
            super().press(event)

    def click(self,event):
        if self._current():
            super().click(event)
        elif self._view is not None:
            self._retire()

    def hold(self,event):
        if self._current():
            super().hold(event)

    def release(self,event):
        if self._current():
            super().release(event)
        elif self._view is not None:
            self._retire()
