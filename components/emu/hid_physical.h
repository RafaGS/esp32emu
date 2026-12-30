#ifndef EMU_HID_PHYSICAL_H
#define EMU_HID_PHYSICAL_H

#include <stdatomic.h>
#include "hid_manager.h"

#define EMU_HID_PHYSICAL_CAPACITY 32u

typedef enum {
    EMU_HID_PHYSICAL_OK = 0,
    EMU_HID_PHYSICAL_INVALID,
    EMU_HID_PHYSICAL_CLOSED,
    EMU_HID_PHYSICAL_STALE,
    EMU_HID_PHYSICAL_OVERFLOW,
    EMU_HID_PHYSICAL_EXHAUSTED
} emu_hid_physical_result_t;

typedef struct {
    unsigned epoch;
    unsigned generation;
    size_t count;
    uint8_t usages[EMU_HID_MAX_HELD];
} emu_hid_physical_report_t;

typedef struct {
    _Atomic unsigned head;
    _Atomic unsigned tail;
    _Atomic unsigned generation;

    unsigned observed_generation;

    emu_hid_physical_report_t
        reports[EMU_HID_PHYSICAL_CAPACITY];
} emu_hid_physical_source_t;

typedef struct {
    _Atomic unsigned epoch;

    emu_hid_physical_source_t
        sources[EMU_HID_SOURCES - 1u];
} emu_hid_physical_t;

void emu_hid_physical_init(
    emu_hid_physical_t *p
);

/* Owner only. */
bool emu_hid_physical_open(
    emu_hid_physical_t *p
);

/* Owner only. Manager quiesce is a separate operation. */
void emu_hid_physical_close(
    emu_hid_physical_t *p
);

/* Producer captures tokens before acquiring a report. */
unsigned emu_hid_physical_epoch(
    const emu_hid_physical_t *p
);

unsigned emu_hid_physical_generation(
    const emu_hid_physical_t *p,
    unsigned source
);

/* Designated producer only. */
emu_hid_physical_result_t emu_hid_physical_invalidate(
    emu_hid_physical_t *p,
    unsigned source
);

/* Designated producer only. */
emu_hid_physical_result_t emu_hid_physical_publish(
    emu_hid_physical_t *p,
    unsigned source,
    unsigned epoch,
    unsigned generation,
    const uint8_t *usages,
    size_t count
);

/* Owner only. At most one queued report per call. */
bool emu_hid_physical_service(
    emu_hid_physical_t *p,
    emu_hid_manager_t *manager,
    unsigned source
);

#endif
