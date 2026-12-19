#include <stdio.h>
#include <stdbool.h>
#include "emu/sdcard.h"

static __typeof__(&sdcard_mount) volatile p_mount =
    &sdcard_mount;

static __typeof__(&sdcard_info) volatile p_info =
    &sdcard_info;

static __typeof__(&sdcard_space) volatile p_space =
    &sdcard_space;

static __typeof__(&sdcard_mount_state) volatile p_state =
    &sdcard_mount_state;

void app_main(void)
{
    bool linked = p_mount && p_info && p_space && p_state;

    printf("Waveshare SD backend: %s\n",
           linked ? "linked" : "missing");
}
