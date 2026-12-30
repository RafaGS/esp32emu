#include "hid_boot_id.h"

#include <stddef.h>

bool emu_hid_boot_id_generate(
    emu_hid_boot_id_provider_t provider,
    void *context,
    uint64_t *boot_id
)
{
    if (boot_id == NULL) {
        return false;
    }

    *boot_id = 0;

    if (provider == NULL) {
        return false;
    }

    for (unsigned attempt = 0;
         attempt < EMU_HID_BOOT_ID_MAX_ATTEMPTS;
         ++attempt) {

        uint64_t candidate = 0;

        if (!provider(context, &candidate)) {
            return false;
        }

        if (candidate != 0) {
            *boot_id = candidate;
            return true;
        }
    }

    return false;
}
