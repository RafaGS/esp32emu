#include "hid_mouse_owner.h"
#include <stddef.h>
#include <string.h>

bool emu_mouse_owner_init(emu_mouse_owner_t *m, emu_mouse_emit_t emit, void *context)
{
    if (m == NULL) return false;
    memset(m, 0, sizeof(*m));
    m->emit = emit;
    m->context = context;
    m->open = emit != NULL;
    return m->open;
}

bool emu_mouse_owner_accepting(const emu_mouse_owner_t *m)
{
    return m != NULL && m->open && !m->faulted && m->emit != NULL;
}

uint8_t emu_mouse_owner_aggregate(const emu_mouse_owner_t *m)
{
    uint8_t mask = 0;
    for (unsigned i = 0; i < EMU_MOUSE_SOURCES; ++i) {
        if (m->sources[i].active) mask |= m->sources[i].mask;
    }
    return mask;
}

bool emu_mouse_owner_last_returned(const emu_mouse_owner_t *m, uint8_t *mask)
{
    if (m == NULL || mask == NULL || !m->last_returned_valid) return false;
    *mask = m->last_returned_mask;
    return true;
}

static emu_mouse_result_t admissible(const emu_mouse_owner_t *m)
{
    if (m == NULL) return EMU_MOUSE_INVALID;
    if (m->in_callback) return EMU_MOUSE_BUSY;
    if (!emu_mouse_owner_accepting(m)) return EMU_MOUSE_BLOCKED;
    return EMU_MOUSE_LOGICAL_ONLY;
}

static emu_mouse_result_t validate(const emu_mouse_owner_t *m, emu_mouse_handle_t h)
{
    emu_mouse_result_t status = admissible(m);
    if (status != EMU_MOUSE_LOGICAL_ONLY) return status;
    if (h.slot >= EMU_MOUSE_SOURCES || h.generation == 0) return EMU_MOUSE_INVALID;
    const emu_mouse_source_t *s = &m->sources[h.slot];
    if (!s->active || s->generation != h.generation) return EMU_MOUSE_STALE;
    return EMU_MOUSE_LOGICAL_ONLY;
}

static emu_mouse_result_t publish(emu_mouse_owner_t *m, uint8_t before, int dx, int dy)
{
    uint8_t after = emu_mouse_owner_aggregate(m);
    if (before == after && dx == 0 && dy == 0) return EMU_MOUSE_LOGICAL_ONLY;
    m->in_callback = true;
    const emu_mouse_emit_result_t outcome = m->emit(m->context, dx, dy, after);
    m->in_callback = false;
    if (outcome != EMU_MOUSE_EMIT_RETURNED) {
        m->faulted = true;
        return EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN;
    }
    m->last_returned_valid = true;
    m->last_returned_mask = after;
    return EMU_MOUSE_CALLBACK_RETURNED_UNCONFIRMED;
}

emu_mouse_result_t emu_mouse_owner_attach(emu_mouse_owner_t *m, unsigned slot, emu_mouse_handle_t *out)
{
    emu_mouse_result_t status = admissible(m);
    if (status != EMU_MOUSE_LOGICAL_ONLY) return status;
    if (slot >= EMU_MOUSE_SOURCES || out == NULL) return EMU_MOUSE_INVALID;
    emu_mouse_source_t *s = &m->sources[slot];
    if (s->active) return EMU_MOUSE_BUSY;
    if (s->generation == UINT64_MAX) return EMU_MOUSE_EXHAUSTED;
    ++s->generation;
    s->mask = 0;
    s->active = true;
    *out = (emu_mouse_handle_t){slot, s->generation};
    return EMU_MOUSE_LOGICAL_ONLY;
}

emu_mouse_result_t emu_mouse_owner_report(emu_mouse_owner_t *m, emu_mouse_handle_t h, int dx, int dy, unsigned mask)
{
    emu_mouse_result_t status = validate(m, h);
    if (status != EMU_MOUSE_LOGICAL_ONLY) return status;
    if (dx < -EMU_MOUSE_DELTA || dx > EMU_MOUSE_DELTA ||
        dy < -EMU_MOUSE_DELTA || dy > EMU_MOUSE_DELTA ||
        (mask & ~EMU_MOUSE_MASK) != 0u) return EMU_MOUSE_INVALID;
    uint8_t before = emu_mouse_owner_aggregate(m);
    m->sources[h.slot].mask = (uint8_t)mask;
    return publish(m, before, dx, dy);
}

emu_mouse_result_t emu_mouse_owner_release(emu_mouse_owner_t *m, emu_mouse_handle_t h)
{
    return emu_mouse_owner_report(m, h, 0, 0, 0);
}

emu_mouse_result_t emu_mouse_owner_detach(emu_mouse_owner_t *m, emu_mouse_handle_t h)
{
    emu_mouse_result_t status = validate(m, h);
    if (status != EMU_MOUSE_LOGICAL_ONLY) return status;
    uint8_t before = emu_mouse_owner_aggregate(m);
    m->sources[h.slot].mask = 0;
    m->sources[h.slot].active = false;
    return publish(m, before, 0, 0);
}

emu_mouse_result_t emu_mouse_owner_pause(emu_mouse_owner_t *m)
{
    if (!m) return EMU_MOUSE_INVALID;
    if (m->in_callback) return EMU_MOUSE_BUSY;
    if (m->faulted) return EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN;
    if (m->paused) return EMU_MOUSE_LOGICAL_ONLY;
    if (!emu_mouse_owner_accepting(m)) return EMU_MOUSE_BLOCKED;
    uint8_t before = emu_mouse_owner_aggregate(m);
    m->open = false;
    m->paused = true;
    for (unsigned i = 0; i < EMU_MOUSE_SOURCES; ++i) {
        m->sources[i].active = false;
        m->sources[i].mask = 0;
    }
    return publish(m, before, 0, 0);
}

bool emu_mouse_owner_resume(emu_mouse_owner_t *m)
{
    if (!m || m->in_callback || !m->paused || m->open || m->faulted || !m->emit)
        return false;
    m->paused = false;
    m->open = true;
    /* Diagnostic callback result from the prior guest is not current. */
    m->last_returned_valid = false;
    return true;
}

emu_mouse_result_t emu_mouse_owner_close(emu_mouse_owner_t *m)
{
    if (m == NULL) return EMU_MOUSE_INVALID;
    if (m->in_callback) return EMU_MOUSE_BUSY;
    m->paused = false;
    if (!m->open)
        return m->faulted ? EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN : EMU_MOUSE_LOGICAL_ONLY;
    uint8_t before = emu_mouse_owner_aggregate(m);
    m->open = false;
    for (unsigned i = 0; i < EMU_MOUSE_SOURCES; ++i) {
        m->sources[i].active = false;
        m->sources[i].mask = 0;
    }
    if (m->faulted) return EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN;
    return publish(m, before, 0, 0);
}
