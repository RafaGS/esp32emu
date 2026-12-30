#ifndef EMU_FIRMWARE_IDENTITY_H
#define EMU_FIRMWARE_IDENTITY_H
#include <stddef.h>
#include <stdint.h>
enum { EMU_ID_REQUEST_LEN=20, EMU_ID_PROJECT_MAX=31, EMU_ID_REPLY_MAX=74 };
typedef enum {
    EMU_ID_NOT_COMMAND=0, EMU_ID_INVALID=1, EMU_ID_OK=2
} emu_id_parse_t;
/* Complete framed line without LF. No overlapping input/output storage.
 * On every failure, nonce is zeroed if non-null. No I/O or global state. */
emu_id_parse_t emu_id_parse(const char *line,size_t len,uint64_t *nonce);
/* Format one reply incl. LF, excluding terminating NUL from returned length.
 * Project length explicit; output capacity must include NUL.
 * On failure returns zero; clears first output byte when possible.
 * Project and output storage must not overlap. */
size_t emu_id_reply(uint64_t nonce,uint64_t boot,const char *project,
                    size_t project_len,char *out,size_t cap);
#endif
