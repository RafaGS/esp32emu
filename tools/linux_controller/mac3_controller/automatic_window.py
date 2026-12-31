"""Opt-in automatic window. No installed entry point is changed."""
from tkinter import filedialog
from . import ui
from .controls import Options
from .managed_usb_combined import AutomaticIdentityCombinedManager, CombinedPad, CombinedWindow
from .session_keyboard import SessionKeyboardPanel


class SessionOptions(Options):
    def __init__(self,parent,app):
        self._view=None
        self._pending=None
        super().__init__(parent,app)
        self.bind_session(None)

    def bind_session(self,view):
        self._pending=None
        self._view=view
        self.layout.set(self.app.keyboard.active_layout if view else self.app.preferences.layout)
        self.machine_label.config(text=(f"{view.profile.name}  /  {view.profile.version}"
                                        if view else "Sin emulador conectado"))
        self.refresh_layout_controls()

    def refresh_layout_controls(self):
        view=self._view
        for layout,button in self.layout_buttons.items():
            button.config(state="normal" if view is not None and self.app.enabled
                          and layout in view.profile.supported_keyboard_layouts
                          else "disabled")

    def change_layout(self):
        app=self.app
        desired=self.layout.get()
        view=self._view
        self.layout.set(app.keyboard.active_layout or app.preferences.layout)
        if (view is None or app.session_view is not view or not app.enabled
                or desired==app.keyboard.active_layout or desired not in self.layout_buttons
                or desired not in view.profile.supported_keyboard_layouts):
            return
        try:
            token=view.engine.begin_layout_change()
        except ValueError as exc:
            app.log(exc)
            return
        pending=(view,token,desired)
        self._pending=pending
        app.switching=True
        try:
            app.keyboard.cancel_gestures()
            self.refresh_layout_controls()
            self._finish(pending)
        except Exception as exc:
            view.engine.abort_layout_change(token)
            if self._pending is pending:
                self._pending=None
                app.switching=False
            app.log(exc)
            app.sync_session()

    def _finish(self,pending):
        if self._pending is not pending:
            return  # a retired callback cannot modify the next session
        app=self.app
        view,token,layout=pending
        if app.session_view is not view or app.closing is not None:
            self._pending=None
            app.switching=False
            return
        engine=view.engine
        try:
            if not engine.layout_ready(token):
                self.after(20,self._finish,pending)
                return
            app.keyboard.apply_layout(layout,token)
            engine.finish_layout_change(token)
        except Exception as exc:
            engine.abort_layout_change(token)
            app.log(exc)
        else:
            self.layout.set(layout)
            self.save(layout=layout)
        self._pending=None
        app.switching=False
        app.sync_session()
        self.refresh_layout_controls()
        app.keyboard.update_keys()


class SessionScreenViewer(ui.ScreenViewer):
    def clear(self):
        self.image=self.zoom=self.photo=None
        self.canvas.delete("all")
        self.canvas.configure(scrollregion=(0,0,0,0))
        self.canvas.xview_moveto(0)
        self.canvas.yview_moveto(0)

    def show(self,frame):
        view=self.app.session_view
        if view is None or frame.machine_id!=view.profile.machine_id:
            return
        super().show(frame)
        print(f'CAPTURE_FRAME_RENDERED width={frame.width} height={frame.height} machine={frame.machine_id}',flush=True)

    def save(self):
        view=self.app.session_view
        image=self.image
        if view is None or image is None:
            self.app.log("Todavía no hay captura")
            return
        path=filedialog.asksaveasfilename(defaultextension=".png",filetypes=[("PNG","*.png")])
        if path and self.app.session_view is view and self.image is image:
            self.app.call(image.save,path,"PNG")


class AutomaticCombinedWindow(CombinedWindow):
    def __init__(self,root,*,manager_factory=AutomaticIdentityCombinedManager):
        self._session_view=None
        # The existing combined window and entrypoints retain their factories.
        ui.MainWindow.__init__(self,root,demo=False,manager_factory=manager_factory,
            keyboard_factory=SessionKeyboardPanel,mousepad_factory=CombinedPad,
            options_factory=SessionOptions,viewer_factory=SessionScreenViewer)
        self.profiles.configure(values=(ui.NATIVE_USB,))
        self.profiles.set(ui.NATIVE_USB)
        self.refresh()
        self.root.title("linux_controller · USB gestionado · identificación automática")

    @property
    def session_view(self):
        view=self._session_view
        return view if view is not None and self.manager.active_profile_view is view else None

    @property
    def enabled(self):
        return self.session_view is not None and super().enabled

    @property
    def managed_capture_mode(self):
        return self.session_view is not None and super().managed_capture_mode

    def physical_connection_ready(self):
        return self.native_usb_selected() and super().physical_connection_ready()

    def sync_session(self):
        view=self.manager.active_profile_view
        if view is self._session_view:
            self.options.refresh_layout_controls()
            return
        # Gate all UI actions until the new session's widgets are ready.
        old=self._session_view
        self._session_view=None
        if old is not None:
            print(f'AUTOMATIC_GUI_PROFILE_RETIRED generation={old.generation}',flush=True)
        self.switching=False
        self.options.bind_session(None)
        self.pad.leave()
        if self.ticket is not None:
            self.ticket.cancel()
            self.ticket=self._managed_capture_owner=None
        self.viewer.clear()
        try:
            self.keyboard.sync_session(self.preferences.layout)
            if view is not None and self.manager.active_profile_view is view and self.keyboard._view is view:
                self._session_view=view
                self.options.bind_session(view)
                print(f'AUTOMATIC_GUI_PROFILE_BOUND generation={view.generation} profile={view.profile.machine_id} layout={self.keyboard.active_layout}',flush=True)
        except Exception as exc:
            self._session_view=None
            self.manager.failed=True
            self.keyboard.sync_session(self.preferences.layout)
            self.options.bind_session(None)
            self.log(exc)
            self.manager.disconnect()
        self.keyboard.update_keys()

    def connect(self):
        try:
            return super().connect()
        finally:
            self.sync_session()

    def poll_capture_view(self):
        # MainWindow polls the worker first: retire before publishing a frame.
        self.sync_session()
        if self.session_view is not None:
            return super().poll_capture_view()

    def tick(self):
        self.sync_session()
        return super().tick()

    def close(self):
        super().close()
        self.sync_session()
