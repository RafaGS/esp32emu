#ifndef EMU_HID_PROTOCOL_H
#define EMU_HID_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include "hid_adapter.h"

#define EMU_HID_PROTOCOL_VERSION 1u
#define EMU_HID_PROTOCOL_MAX_LINE 127u
#define EMU_HID_PROTOCOL_TOKEN_HEX 32u

typedef enum {
    EMU_HID_PARSE_OK = 0,
    EMU_HID_PARSE_INVALID,
    EMU_HID_PARSE_TOO_LONG,
    EMU_HID_PARSE_NOT_HID
} emu_hid_parse_result_t;

typedef struct {
    bool capabilities;
    uint64_t boot_id;
    emu_hid_request_t request;
} emu_hid_command_t;

/*
 * Parse a complete line, excluding its transport terminator.
 *
 * Input is not required to be NUL-terminated.
 * All bytes inside the supplied length are validated.
 *
 * Exactly one ASCII space separates tokens.
 * Leading/trailing whitespace is not accepted.
 *
 * The output is cleared on every unsuccessful parse
 * when the output pointer is valid.
 *
 * Parsing does not authenticate the boot identity,
 * access the manager or execute the request.
 *
 * Input and output storage must not overlap.
 */
emu_hid_parse_result_t emu_hid_protocol_parse(
    const char *line,
    size_t length,
    emu_hid_command_t *out
);

#endif
