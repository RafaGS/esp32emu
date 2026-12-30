#include "hid_boot_identity.h"

#include <stddef.h>

_Static_assert(
    ATOMIC_INT_LOCK_FREE == 2,
    "Boot identity requires lock-free unsigned atomics"
);

enum {
    BOOT_EMPTY = 0,
    BOOT_INITIALIZING,
    BOOT_READY,
    BOOT_FAILED
};

bool emu_hid_boot_identity_init(
    emu_hid_boot_identity_t *identity,
    emu_hid_boot_id_provider_t provider,
    void *context
)
{
    if (identity == NULL) {
        return false;
    }

    unsigned expected = BOOT_EMPTY;

    if (!atomic_compare_exchange_strong_explicit(
            &identity->state,
            &expected,
            BOOT_INITIALIZING,
            memory_order_acq_rel,
            memory_order_acquire)) {
        return false;
    }

    uint64_t value = 0;

    if (!emu_hid_boot_id_generate(
            provider, context, &value)) {

        atomic_store_explicit(
            &identity->state,
            BOOT_FAILED,
            memory_order_release
        );

        return false;
    }

    identity->value = value;

    atomic_store_explicit(
        &identity->state,
        BOOT_READY,
        memory_order_release
    );

    return true;
}

uint64_t emu_hid_boot_identity_get(
    const emu_hid_boot_identity_t *identity
)
{
    if (identity == NULL) {
        return 0;
    }

    if (atomic_load_explicit(
            &identity->state,
            memory_order_acquire) != BOOT_READY) {
        return 0;
    }

    return identity->value;
}
