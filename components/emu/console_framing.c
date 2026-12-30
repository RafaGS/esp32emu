#include "console_framing.h"

#include <string.h>

void emu_console_framer_init(
    emu_console_framer_t *f
)
{
    memset(f, 0, sizeof(*f));
}

void emu_console_framer_discard(
    emu_console_framer_t *f
)
{
    emu_console_framer_init(f);
    f->rejected = true;
}

emu_console_frame_result_t emu_console_framer_feed(
    emu_console_framer_t *f,
    uint8_t byte
)
{
    if (f->completed) {
        emu_console_framer_init(f);
    }

    if (byte == (uint8_t)'\n') {
        f->completed = true;
        f->pending_cr = false;

        if (f->rejected) {
            f->length = 0u;
            f->line[0] = '\0';
            return EMU_CONSOLE_FRAME_REJECTED;
        }

        f->line[f->length] = '\0';

        return f->length == 0u
            ? EMU_CONSOLE_FRAME_EMPTY
            : EMU_CONSOLE_FRAME_LINE;
    }

    if (f->rejected) {
        return EMU_CONSOLE_FRAME_MORE;
    }

    if (f->pending_cr) {
        f->rejected = true;
        return EMU_CONSOLE_FRAME_MORE;
    }

    if (byte == (uint8_t)'\r') {
        f->pending_cr = true;
        return EMU_CONSOLE_FRAME_MORE;
    }

    if ((byte < 0x20u && byte != 0x09u) ||
        byte == 0x7Fu ||
        f->length >= EMU_CONSOLE_MAX_LINE) {

        f->rejected = true;
        return EMU_CONSOLE_FRAME_MORE;
    }

    f->line[f->length++] = (char)byte;
    f->line[f->length] = '\0';

    return EMU_CONSOLE_FRAME_MORE;
}
