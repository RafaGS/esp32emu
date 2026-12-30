#include "console_policy.h"
#include "console_framing.h"

#include <string.h>

static bool ascii_alpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z');
}

static bool ascii_digit(unsigned char c)
{
    return c >= '0' && c <= '9';
}

static bool common_command(
    char c,
    bool speaker_enabled,
    bool heap_enabled
)
{
    switch (c) {
    case 'i':
    case 's':
    case 'L':
    case 'r':
    case 'F':
    case 't':
    case 'x':
    case 'u':
    case 'p':
        return true;

    case 'v':
        return speaker_enabled;

    case 'h':
        return heap_enabled;

    default:
        return false;
    }
}

emu_console_route_t emu_console_policy_route(
    emu_console_mode_t mode,
    bool started,
    bool speaker_enabled,
    bool heap_enabled,
    const char *line,
    size_t length
)
{
    if (mode != EMU_CONSOLE_MODE_LEGACY &&
        mode != EMU_CONSOLE_MODE_MANAGED) {
        return EMU_CONSOLE_ROUTE_BLOCKED;
    }

    if (line == NULL ||
        length == 0u ||
        length > EMU_CONSOLE_MAX_LINE) {
        return EMU_CONSOLE_ROUTE_IGNORE;
    }

    for (size_t i = 0u; i < length; ++i) {
        unsigned char c = (unsigned char)line[i];

        if ((c < 0x20u && c != 0x09u) ||
            c == 0x7Fu) {
            return EMU_CONSOLE_ROUTE_IGNORE;
        }
    }

    /*
     * Reserve H even when its syntax is invalid.
     * The HID parser will reject malformed H lines.
     * Never fall through to a machine command.
     */
    if (line[0] == 'H') {
        return EMU_CONSOLE_ROUTE_HID;
    }

    if (!ascii_alpha((unsigned char)line[0]) ||
        (length > 1u && line[1] != ' ')) {
        return EMU_CONSOLE_ROUTE_IGNORE;
    }

    /* Preserve the original echoed-log filter. */
    if (length >= 4u &&
        strchr("IWEDV", line[0]) != NULL &&
        line[1] == ' ' &&
        line[2] == '(' &&
        ascii_digit((unsigned char)line[3])) {
        return EMU_CONSOLE_ROUTE_IGNORE;
    }

    if (mode == EMU_CONSOLE_MODE_MANAGED) {
        switch (line[0]) {
        case 'i':
        case 's':
        case 'L':
        case 'r':
            /*
             * Strict no-argument syntax in MANAGED.
             */
            if (length != 1u) {
                return EMU_CONSOLE_ROUTE_BLOCKED;
            }

            if (!started && line[0] != 'i') {
                return EMU_CONSOLE_ROUTE_NOT_RUNNING;
            }

            return EMU_CONSOLE_ROUTE_COMMON;

        default:
            return EMU_CONSOLE_ROUTE_BLOCKED;
        }
    }

    if (!started && line[0] != 'i') {
        return EMU_CONSOLE_ROUTE_NOT_RUNNING;
    }

    if (common_command(
            line[0],
            speaker_enabled,
            heap_enabled)) {
        return EMU_CONSOLE_ROUTE_COMMON;
    }

    return EMU_CONSOLE_ROUTE_DELEGATE;
}
