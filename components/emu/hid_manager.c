#include "hid_manager.h"

#include <string.h>

static bool valid_usage(unsigned usage)
{
    /*
     * Initial keyboard usage subset.
     * Exclude reserved/error usages and values above
     * the modifier range.
     */
    return (usage >= 0x04u && usage <= 0xA4u) ||
           (usage >= 0xE0u && usage <= 0xE7u);
}

static uint8_t source_mask(unsigned source)
{
    return (uint8_t)(1u << source);
}

static void emit(
    emu_hid_manager_t *m,
    unsigned usage,
    bool pressed
)
{
    if (m->emit != NULL) {
        m->emit(m->context, (uint8_t)usage, pressed);
    }
}

void emu_hid_init(
    emu_hid_manager_t *m,
    emu_hid_emit_t callback,
    void *context
)
{
    memset(m, 0, sizeof(*m));

    m->emit = callback;
    m->context = context;
}

void emu_hid_set_accepting(
    emu_hid_manager_t *m,
    bool accepting
)
{
    m->accepting = accepting;
}

static emu_hid_result_t key(
    emu_hid_manager_t *m,
    unsigned source,
    unsigned usage,
    bool pressed
)
{
    if (source >= EMU_HID_SOURCES ||
        !valid_usage(usage)) {
        return EMU_HID_INVALID;
    }

    uint8_t mask = source_mask(source);
    uint8_t before = m->owners[usage];

    if (pressed) {
        if (!m->accepting) {
            return EMU_HID_BLOCKED;
        }

        if ((before & mask) != 0u) {
            return EMU_HID_OK;
        }

        if (m->held[source] >= EMU_HID_MAX_HELD) {
            return EMU_HID_LIMIT;
        }

        m->owners[usage] = (uint8_t)(before | mask);
        m->held[source]++;

        if (before == 0u) {
            emit(m, usage, true);
        }
    } else {
        if ((before & mask) == 0u) {
            return EMU_HID_OK;
        }

        m->owners[usage] =
            (uint8_t)(before & (uint8_t)~mask);

        m->held[source]--;

        if (m->owners[usage] == 0u) {
            emit(m, usage, false);
        }
    }

    return EMU_HID_OK;
}

emu_hid_result_t emu_hid_source_key(
    emu_hid_manager_t *m,
    unsigned source,
    unsigned usage,
    bool pressed
)
{
    if (source == EMU_HID_VIRTUAL_SOURCE) {
        return EMU_HID_INVALID;
    }

    return key(m, source, usage, pressed);
}

emu_hid_result_t emu_hid_source_reconcile(
    emu_hid_manager_t *m,
    unsigned source,
    const uint8_t *usages,
    size_t count
)
{
    if (m == NULL ||
        source == EMU_HID_VIRTUAL_SOURCE ||
        source >= EMU_HID_SOURCES ||
        (count != 0u && usages == NULL)) {
        return EMU_HID_INVALID;
    }

    /*
     * Bound processing time even for malformed reports.
     * The current API accepts at most MAX_HELD entries.
     */
    if (count > EMU_HID_MAX_HELD) {
        return EMU_HID_LIMIT;
    }

    uint8_t desired[32] = {0};

    /*
     * Validate the entire report before emitting events
     * or changing ownership.
     */
    for (size_t i = 0; i < count; i++) {
        unsigned usage = usages[i];

        if (!valid_usage(usage)) {
            return EMU_HID_INVALID;
        }

        desired[usage >> 3] |=
            (uint8_t)(1u << (usage & 7u));
    }

    if (count != 0u &&
        (!m->accepting || m->emit == NULL)) {
        return EMU_HID_BLOCKED;
    }

    const uint8_t mask = source_mask(source);

    /*
     * Release absent normal keys before modifiers.
     * Retained keys never generate redundant edges.
     */
    for (unsigned usage = 0; usage < 256u; usage++) {
        const uint8_t bit =
            (uint8_t)(1u << (usage & 7u));

        if ((m->owners[usage] & mask) != 0u &&
            (desired[usage >> 3] & bit) == 0u) {
            (void)key(m, source, usage, false);
        }
    }

    /*
     * Press modifiers before normal keys.
     * Release-first processing also makes room when
     * replacing a report at full source capacity.
     */
    for (unsigned usage = 0xE0u; usage <= 0xE7u; usage++) {
        const uint8_t bit =
            (uint8_t)(1u << (usage & 7u));

        if ((desired[usage >> 3] & bit) != 0u &&
            (m->owners[usage] & mask) == 0u) {
            (void)key(m, source, usage, true);
        }
    }

    for (unsigned usage = 0x04u; usage <= 0xA4u; usage++) {
        const uint8_t bit =
            (uint8_t)(1u << (usage & 7u));

        if ((desired[usage >> 3] & bit) != 0u &&
            (m->owners[usage] & mask) == 0u) {
            (void)key(m, source, usage, true);
        }
    }

    return EMU_HID_OK;
}

static void release_source(
    emu_hid_manager_t *m,
    unsigned source
)
{
    /*
     * Release normal keys before modifiers.
     */
    for (unsigned usage = 4; usage <= 0xA4; usage++) {
        (void)key(m, source, usage, false);
    }

    for (unsigned usage = 0xE0; usage <= 0xE7; usage++) {
        (void)key(m, source, usage, false);
    }
}

emu_hid_result_t emu_hid_source_release(
    emu_hid_manager_t *m,
    unsigned source
)
{
    if (source == EMU_HID_VIRTUAL_SOURCE ||
        source >= EMU_HID_SOURCES) {
        return EMU_HID_INVALID;
    }

    release_source(m, source);
    return EMU_HID_OK;
}

void emu_hid_quiesce(
    emu_hid_manager_t *m
)
{
    m->accepting = false;
    m->session = 0;
    m->last_activity_us = 0;

    /*
     * Remove ownership through the existing key helper.
     * Usage-major traversal ensures global release order.
     * Shared usages emit only on the last owner removal.
     */
    for (unsigned usage = 0; usage < 256u; usage++) {
        if (m->owners[usage] == 0u) {
            continue;
        }

        for (unsigned source = 0;
             source < EMU_HID_SOURCES;
             source++) {
            if ((m->owners[usage] &
                 source_mask(source)) != 0u) {
                (void)key(m, source, usage, false);
            }
        }
    }
}

void emu_hid_invalidate(
    emu_hid_manager_t *m
)
{
    m->session = 0;
    m->last_activity_us = 0;

    release_source(m, EMU_HID_VIRTUAL_SOURCE);
}

bool emu_hid_expire(
    emu_hid_manager_t *m,
    uint64_t now_us
)
{
    if (m->session == 0) {
        return false;
    }

    /*
     * Fail closed on a backward clock.
     * Subtraction avoids deadline addition overflow.
     */
    if (now_us < m->last_activity_us ||
        now_us - m->last_activity_us >= EMU_HID_LEASE_US) {
        emu_hid_invalidate(m);
        return true;
    }

    return false;
}

static bool session_valid(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
)
{
    (void)emu_hid_expire(m, now_us);

    return session != 0 &&
           session == m->session;
}

emu_hid_result_t emu_hid_begin(
    emu_hid_manager_t *m,
    uint64_t now_us,
    uint64_t *session
)
{
    if (session == NULL) {
        return EMU_HID_INVALID;
    }

    *session = 0;

    (void)emu_hid_expire(m, now_us);

    if (!m->accepting || m->emit == NULL) {
        return EMU_HID_BLOCKED;
    }

    if (m->session != 0) {
        return EMU_HID_BUSY;
    }

    if (m->last_session == UINT64_MAX) {
        return EMU_HID_EXHAUSTED;
    }

    m->session = ++m->last_session;
    m->last_activity_us = now_us;

    *session = m->session;

    return EMU_HID_OK;
}

emu_hid_result_t emu_hid_virtual_key(
    emu_hid_manager_t *m,
    uint64_t session,
    unsigned usage,
    bool pressed,
    uint64_t now_us
)
{
    if (!session_valid(m, session, now_us)) {
        return EMU_HID_STALE_SESSION;
    }

    return key(
        m,
        EMU_HID_VIRTUAL_SOURCE,
        usage,
        pressed
    );
}

emu_hid_result_t emu_hid_renew(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
)
{
    if (!session_valid(m, session, now_us)) {
        return EMU_HID_STALE_SESSION;
    }

    if (!m->accepting) {
        return EMU_HID_BLOCKED;
    }

    m->last_activity_us = now_us;

    return EMU_HID_OK;
}

emu_hid_result_t emu_hid_virtual_release(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
)
{
    if (!session_valid(m, session, now_us)) {
        return EMU_HID_STALE_SESSION;
    }

    release_source(m, EMU_HID_VIRTUAL_SOURCE);

    return EMU_HID_OK;
}

emu_hid_result_t emu_hid_end(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
)
{
    if (!session_valid(m, session, now_us)) {
        return EMU_HID_STALE_SESSION;
    }

    emu_hid_invalidate(m);

    return EMU_HID_OK;
}
