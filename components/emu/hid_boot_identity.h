#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "hid_boot_id.h"

typedef struct {
    _Atomic unsigned state;
    uint64_t value;
} emu_hid_boot_identity_t;

#define EMU_HID_BOOT_IDENTITY_INITIALIZER { 0 }

/*
 * Static lifetime.
 * Initialize once, before publication.
 * Concurrent initialization attempts are rejected.
 * A failed initialization is terminal.
 * No reset or reinitialization operation exists.
 */
bool emu_hid_boot_identity_init(
    emu_hid_boot_identity_t *identity,
    emu_hid_boot_id_provider_t provider,
    void *context
);

/*
 * Returns zero until a valid identity has been published.
 * Safe for concurrent readers.
 */
uint64_t emu_hid_boot_identity_get(
    const emu_hid_boot_identity_t *identity
);
