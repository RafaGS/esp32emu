#pragma once

#include <stdbool.h>
#include <stdint.h>

#define EMU_HID_BOOT_ID_MAX_ATTEMPTS 8u

/*
 * A provider returns true when it has supplied a candidate value.
 * A false return is a provider failure, not a zero-value retry.
 *
 * The provider is responsible for its own platform-specific contract.
 * This interface does not establish entropy quality or uniqueness.
 */
typedef bool (*emu_hid_boot_id_provider_t)(
    void *context,
    uint64_t *value
);

/*
 * Single-owner initialization helper.
 *
 * On success, *boot_id is nonzero.
 * On failure, *boot_id is zero if boot_id is non-NULL.
 *
 * This function does not publish the identity and does not
 * provide synchronization for concurrent callers.
 */
bool emu_hid_boot_id_generate(
    emu_hid_boot_id_provider_t provider,
    void *context,
    uint64_t *boot_id
);
