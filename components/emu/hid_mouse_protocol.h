#ifndef EMU_HID_MOUSE_PROTOCOL_H
#define EMU_HID_MOUSE_PROTOCOL_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EMU_MOUSE_PROTOCOL_VERSION 1u
#define EMU_MOUSE_PROTOCOL_MAX_LINE 127u
#define EMU_MOUSE_REPLY_CAPACITY 96u

typedef enum {
    EMU_MOUSE_PARSE_OK=0,
    EMU_MOUSE_PARSE_INVALID,
    EMU_MOUSE_PARSE_TOO_LONG,
    EMU_MOUSE_PARSE_NOT_EXTENSION
} emu_mouse_parse_result_t;
typedef enum {
    EMU_MOUSE_OP_PROBE=1, EMU_MOUSE_OP_ACTIVATE, EMU_MOUSE_OP_REPORT
} emu_mouse_op_t;
typedef struct {
    emu_mouse_op_t op;
    uint64_t boot_id, session, sequence;
    int dx, dy;
    unsigned mask;
} emu_mouse_command_t;
typedef enum {
    EMU_MOUSE_ACK_LOGICAL_ONLY=0,
    EMU_MOUSE_ACK_CALLBACK_RETURNED_UNCONFIRMED
} emu_mouse_ack_t;
typedef enum {
    EMU_MOUSE_ERROR_INVALID=0, EMU_MOUSE_ERROR_STALE_SESSION,
    EMU_MOUSE_ERROR_SEQUENCE, EMU_MOUSE_ERROR_EXHAUSTED,
    EMU_MOUSE_ERROR_DISABLED, EMU_MOUSE_ERROR_EXPIRED,
    EMU_MOUSE_ERROR_OUTCOME_UNCERTAIN, EMU_MOUSE_ERROR_INTERNAL
} emu_mouse_error_t;
typedef struct {
    char text[EMU_MOUSE_REPLY_CAPACITY];
    size_t length;
} emu_mouse_reply_t;

/* A complete line WITHOUT transport terminator; input need not be NUL
 * terminated. Output cleared on every unsuccessful parse.
 * H X/A/M prefixes are claimed even for malformed extension syntax;
 * other lines are NOT_EXTENSION, and must be routed by preexisting v1
 * policy, never by assuming they are valid legacy commands.
 * No authentication, session state, execution or negotiation here.
 * Input and output must not overlap. */
emu_mouse_parse_result_t emu_mouse_protocol_parse(const char *line,size_t length,emu_mouse_command_t *out);

/* Reply includes LF + NUL, length excludes NUL. Each formatter clears
 * output on failure. Correlated errors require a fully valid parsed M.
 * Caller must establish execution/result classification and route policy.
 * No ACK indicating machine delivery exists. */
bool emu_mouse_reply_probe(bool available,emu_mouse_reply_t *out);
bool emu_mouse_reply_active(const emu_mouse_command_t *cmd,emu_mouse_reply_t *out);
bool emu_mouse_reply_ack(const emu_mouse_command_t *cmd,emu_mouse_ack_t result,emu_mouse_reply_t *out);
bool emu_mouse_reply_error(const emu_mouse_command_t *cmd,emu_mouse_error_t error,emu_mouse_reply_t *out);
#endif
