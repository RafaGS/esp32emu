#ifndef EMU_HID_MANAGER_H
#define EMU_HID_MANAGER_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define EMU_HID_SOURCES          4u
#define EMU_HID_VIRTUAL_SOURCE   0u
#define EMU_HID_MAX_HELD         16u
#define EMU_HID_LEASE_US         UINT64_C(15000000)

typedef enum {
    EMU_HID_OK = 0,
    EMU_HID_INVALID,
    EMU_HID_BLOCKED,
    EMU_HID_STALE_SESSION,
    EMU_HID_LIMIT,
    EMU_HID_EXHAUSTED,
    EMU_HID_BUSY
} emu_hid_result_t;

typedef void (*emu_hid_emit_t)(
    void *context,
    uint8_t usage,
    bool pressed
);

/*
 * Single-owner, externally serialized core.
 *
 * The callback must not re-enter the manager.
 * Callback invocation does not imply consumer delivery.
 */
typedef struct {
    uint8_t owners[256];
    uint8_t held[EMU_HID_SOURCES];

    bool accepting;

    uint64_t session;
    uint64_t last_session;
    uint64_t last_activity_us;

    emu_hid_emit_t emit;
    void *context;
} emu_hid_manager_t;

void emu_hid_init(
    emu_hid_manager_t *m,
    emu_hid_emit_t emit,
    void *context
);

void emu_hid_set_accepting(
    emu_hid_manager_t *m,
    bool accepting
);

emu_hid_result_t emu_hid_source_key(
    emu_hid_manager_t *m,
    unsigned source,
    unsigned usage,
    bool pressed
);

/*
 * Reconcile a complete physical keyboard report.
 *
 * Owner task only. The report must remain stable during
 * the call. Callback re-entry is forbidden.
 *
 * Duplicate usages are normalized.
 * Invalid reports cause no state changes.
 * Empty reports release the selected physical source.
 * Nonempty reports require admission and a callback.
 *
 * Generation validation and transport synchronization
 * belong to the caller.
 */
emu_hid_result_t emu_hid_source_reconcile(
    emu_hid_manager_t *m,
    unsigned source,
    const uint8_t *usages,
    size_t count
);

emu_hid_result_t emu_hid_source_release(
    emu_hid_manager_t *m,
    unsigned source
);

emu_hid_result_t emu_hid_begin(
    emu_hid_manager_t *m,
    uint64_t now_us,
    uint64_t *session
);

emu_hid_result_t emu_hid_virtual_key(
    emu_hid_manager_t *m,
    uint64_t session,
    unsigned usage,
    bool pressed,
    uint64_t now_us
);

emu_hid_result_t emu_hid_renew(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
);

emu_hid_result_t emu_hid_virtual_release(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
);

emu_hid_result_t emu_hid_end(
    emu_hid_manager_t *m,
    uint64_t session,
    uint64_t now_us
);

bool emu_hid_expire(
    emu_hid_manager_t *m,
    uint64_t now_us
);

/*
 * Close admission and release all managed sources.
 *
 * Owner task only. The consumer must still be valid.
 * Invalidate the virtual session before callbacks.
 * Preserve the monotonic session counter.
 *
 * Emit one release per aggregate held usage.
 * Release normal keys before modifiers globally.
 *
 * This operation is idempotent and does not reopen
 * admission. It is not a consumer-delivery guarantee.
 */
void emu_hid_quiesce(
    emu_hid_manager_t *m
);

void emu_hid_invalidate(
    emu_hid_manager_t *m
);

#endif
