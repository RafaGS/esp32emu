#include "hid_protocol.h"

static bool parse_hex(
    const char *p,
    size_t n,
    uint64_t *value
)
{
    if (n == 0u || n > 16u) {
        return false;
    }

    uint64_t result = 0;

    for (size_t i = 0; i < n; ++i) {
        unsigned digit;
        const unsigned char c =
            (unsigned char)p[i];

        if (c >= '0' && c <= '9') {
            digit = (unsigned)(c - '0');
        } else if (c >= 'A' && c <= 'F') {
            digit = (unsigned)(c - 'A') + 10u;
        } else if (c >= 'a' && c <= 'f') {
            digit = (unsigned)(c - 'a') + 10u;
        } else {
            return false;
        }

        result = (result << 4) | (uint64_t)digit;
    }

    *value = result;
    return true;
}

static bool valid_usage(uint64_t usage)
{
    return
        (usage >= UINT64_C(0x04) &&
         usage <= UINT64_C(0xA4)) ||
        (usage >= UINT64_C(0xE0) &&
         usage <= UINT64_C(0xE7));
}

emu_hid_parse_result_t emu_hid_protocol_parse(
    const char *line,
    size_t length,
    emu_hid_command_t *out
)
{
    if (out == NULL) {
        return EMU_HID_PARSE_INVALID;
    }

    *out = (emu_hid_command_t){0};

    if (line == NULL || length == 0u) {
        return EMU_HID_PARSE_INVALID;
    }

    if (length > EMU_HID_PROTOCOL_MAX_LINE) {
        return EMU_HID_PARSE_TOO_LONG;
    }

    for (size_t i = 0; i < length; ++i) {
        const unsigned char c =
            (unsigned char)line[i];

        if (c < 0x20u || c > 0x7Eu) {
            return EMU_HID_PARSE_INVALID;
        }
    }

    if (line[0] != 'H') {
        return EMU_HID_PARSE_NOT_HID;
    }

    if (length < 3u || line[1] != ' ') {
        return EMU_HID_PARSE_INVALID;
    }

    emu_hid_command_t command = {0};

    const char op = line[2];

    if (op == '?' || op == 'B') {
        if (length != 3u) {
            return EMU_HID_PARSE_INVALID;
        }

        if (op == '?') {
            command.capabilities = true;
        } else {
            command.request.operation =
                EMU_HID_OP_BEGIN;
        }

        *out = command;
        return EMU_HID_PARSE_OK;
    }

    const bool key = op == 'D' || op == 'U';

    switch (op) {
    case 'D':
    case 'U':
        command.request.operation = EMU_HID_OP_KEY;
        command.request.pressed = op == 'D';
        break;

    case 'P':
        command.request.operation = EMU_HID_OP_RENEW;
        break;

    case 'R':
        command.request.operation = EMU_HID_OP_RELEASE;
        break;

    case 'E':
        command.request.operation = EMU_HID_OP_END;
        break;

    default:
        return EMU_HID_PARSE_INVALID;
    }

    const size_t expected = key ? 39u : 36u;

    if (length != expected || line[3] != ' ') {
        return EMU_HID_PARSE_INVALID;
    }

    if (!parse_hex(
            line + 4, 16u, &command.boot_id) ||
        !parse_hex(
            line + 20, 16u,
            &command.request.session)) {
        return EMU_HID_PARSE_INVALID;
    }

    if (command.boot_id == 0u ||
        command.request.session == 0u) {
        return EMU_HID_PARSE_INVALID;
    }

    if (key) {
        uint64_t usage = 0;

        if (line[36] != ' ' ||
            !parse_hex(line + 37, 2u, &usage) ||
            !valid_usage(usage)) {
            return EMU_HID_PARSE_INVALID;
        }

        command.request.usage = (unsigned)usage;
    }

    *out = command;

    return EMU_HID_PARSE_OK;
}
