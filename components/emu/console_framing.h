#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EMU_CONSOLE_MAX_LINE 127u

typedef enum {
    EMU_CONSOLE_FRAME_MORE = 0,
    EMU_CONSOLE_FRAME_LINE,
    EMU_CONSOLE_FRAME_EMPTY,
    EMU_CONSOLE_FRAME_REJECTED
} emu_console_frame_result_t;

typedef struct {
    char line[EMU_CONSOLE_MAX_LINE + 1u];
    size_t length;
    bool pending_cr;
    bool rejected;
    bool completed;
} emu_console_framer_t;

/*
 * Single owner. No dynamic allocation.
 *
 * Feed exactly one byte at a time.
 * LF terminates a frame.
 * CR is permitted only immediately before LF.
 *
 * LINE exposes line and length until the next feed.
 * EMPTY and REJECTED expose no executable command.
 *
 * Bytes >= 0x80 are preserved for legacy text.
 * The HID parser independently enforces ASCII.
 *
 * TAB is preserved for legacy arguments.
 * Other C0 controls and DEL are rejected.
 *
 * Invalid frames are discarded through LF.
 * A transport discontinuity requires discard(),
 * not init(), to prevent execution of a suffix.
 */
void emu_console_framer_init(
    emu_console_framer_t *f
);

void emu_console_framer_discard(
    emu_console_framer_t *f
);

emu_console_frame_result_t emu_console_framer_feed(
    emu_console_framer_t *f,
    uint8_t byte
);
