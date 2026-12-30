#ifndef EMU_HID_MOUSE_OWNER_H
#define EMU_HID_MOUSE_OWNER_H
#include <stdbool.h>
#include <stdint.h>

#define EMU_MOUSE_SOURCES 16u
#define EMU_MOUSE_VIRTUAL_SOURCE 0u
#define EMU_MOUSE_MASK 0x07u
#define EMU_MOUSE_DELTA 127

typedef enum {
    EMU_MOUSE_LOGICAL_ONLY=0,
    EMU_MOUSE_CALLBACK_RETURNED_UNCONFIRMED,
    EMU_MOUSE_CALLBACK_OUTCOME_UNCERTAIN,
    EMU_MOUSE_INVALID,
    EMU_MOUSE_BLOCKED,
    EMU_MOUSE_STALE,
    EMU_MOUSE_BUSY,
    EMU_MOUSE_EXHAUSTED
} emu_mouse_result_t;

/* A future wrapper of a void machine callback can only return RETURNED.
 * UNCERTAIN is an explicit observation by an injectable adapter, not
 * a capability of the existing machine callback. */
typedef enum {
    EMU_MOUSE_EMIT_RETURNED=0,
    EMU_MOUSE_EMIT_UNCERTAIN
} emu_mouse_emit_result_t;
typedef emu_mouse_emit_result_t (*emu_mouse_emit_t)(
    void *context, int dx, int dy, uint8_t aggregate);

typedef struct {
    unsigned slot;
    uint64_t generation;
} emu_mouse_handle_t;

typedef struct {
    uint64_t generation;
    uint8_t mask;
    bool active;
} emu_mouse_source_t;

/* Statically allocated, externally serialized by exactly one owner.
 * Fields are implementation state; producers must not access or modify them.
 * Handles are scoped to this owner lifetime, not a wire token.
 * init is for fresh unpublished storage only; never reset/reinitialize a
 * reachable owner to recover from faults. Only explicit clean pause can resume.
 * Callback is synchronous and must not re-enter any mutation API.
 * No allocation, thread, transport, timing or delivery confirmation. */
typedef struct {
    emu_mouse_source_t sources[EMU_MOUSE_SOURCES];
    bool open;
    bool paused;
    bool faulted;
    bool in_callback;
    bool last_returned_valid;
    uint8_t last_returned_mask;
    emu_mouse_emit_t emit;
    void *context;
} emu_mouse_owner_t;

bool emu_mouse_owner_init(emu_mouse_owner_t *m, emu_mouse_emit_t emit, void *context);
bool emu_mouse_owner_accepting(const emu_mouse_owner_t *m);
/* Requires a valid initialized owner. Logical aggregate, not guest state. */
uint8_t emu_mouse_owner_aggregate(const emu_mouse_owner_t *m);
/* Diagnostic only: a callback returned with this mask; not guest state. */
bool emu_mouse_owner_last_returned(const emu_mouse_owner_t *m, uint8_t *mask);
emu_mouse_result_t emu_mouse_owner_attach(emu_mouse_owner_t *m, unsigned slot, emu_mouse_handle_t *out);
emu_mouse_result_t emu_mouse_owner_report(emu_mouse_owner_t *m, emu_mouse_handle_t h, int dx, int dy, unsigned mask);
emu_mouse_result_t emu_mouse_owner_release(emu_mouse_owner_t *m, emu_mouse_handle_t h);
emu_mouse_result_t emu_mouse_owner_detach(emu_mouse_owner_t *m, emu_mouse_handle_t h);
/* Recoverable global pause retires every handle; generations persist.
 * Resume never reopens a terminal or faulted owner. Owner-only. */
emu_mouse_result_t emu_mouse_owner_pause(emu_mouse_owner_t *m);
bool emu_mouse_owner_resume(emu_mouse_owner_t *m);
/* Terminal global close: retires logical sources before callback. */
emu_mouse_result_t emu_mouse_owner_close(emu_mouse_owner_t *m);
#endif
