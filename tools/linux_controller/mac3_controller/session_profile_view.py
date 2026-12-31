"""Read-only, session-bound profile projection for a future automatic UI.

A current projection is not an input permit. Focus, capture, layout changes
and the ordered input engine still enforce their own admission.
"""
from dataclasses import dataclass
from .profile_admission import ResolvedProfile
from .core.models import TransportState
from .inputs import OrderedCloseState


@dataclass(frozen=True, slots=True, eq=False)
class SessionProfileView:
    binding: ResolvedProfile
    client: object
    engine: object

    @property
    def profile(self):
        return self.binding.profile

    @property
    def generation(self):
        return self.binding.generation

    def current(self, manager):
        # Must be evaluated on the manager/UI owner thread. The engine is
        # still responsible for races with the worker and wire admission.
        return (
            manager.automatic_profile is True
            and not manager.failed
            and manager.generation == self.generation
            and manager.client is self.client
            and manager.inputs is self.engine
            and manager.profile is self.profile
            and self.client.generation == self.generation
            and self.engine.client is self.client
            and self.engine.profile is self.profile
            and self.client.state is TransportState.CONNECTED
            and not self.client.closed.is_set()
            and self.engine.stopped is False
            and self.engine.ordered_close_state is OrderedCloseState.IDLE
        )
