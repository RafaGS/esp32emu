/*
 * Between the runtime's own modules. Not for machines.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "emu/emu.h"

/* emu.c */
const char *emu_drive_info(void);
const char *emu_message(void);          /* why the machine didn't start, "" if it did */
bool emu_started(void);
bool emu_failed(void);
int emu_view_width(void);               /* the machine's picture width on this panel */
const char *emu_reset_reason(void);     /* why the chip last restarted: "power-on", "panic", ... */
bool emu_present_hold(bool hold);       /* the console's dump: no presenter round meanwhile (nests) */

/* setup_ui.c */
#define EMU_UI_MAX_CHOICES  6

typedef struct {
    bool reset;                         /* [Reset] pressed */
    bool changed;                       /* a choice differs from when the screen opened */
    int before[EMU_UI_MAX_CHOICES];     /* the choices then */
} emu_ui_result_t;

/* The setup screen in the LCD framebuffer; returns once the user starts
 * (or, with `running`, goes back to) the machine. LVGL is shut down again.
 */
void emu_ui_run(uint16_t *fb, bool running, emu_ui_result_t *result);

/* heap_watch.c: the console's h in a measurement build (heap tracing) */
void heap_watch_command(const char *arg);

/* console.c, web.c */
typedef enum {
    EMU_CONSOLE_START_OK = 0,
    EMU_CONSOLE_START_DRIVER_ERROR = 2,
    EMU_CONSOLE_START_TASK_ERROR = 3,
    EMU_CONSOLE_START_CLEANUP_ERROR = 4,
} emu_console_start_result_t;

emu_console_start_result_t emu_console_start(uint16_t *lcd_fb);
void emu_web_start(void);

/* Internal virtual HID interface; task-context only. */
#include "hid_requester.h"

emu_hid_call_result_t emu_virtual_hid_call(
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout_us
);



/* Immutable firmware boot identity; zero means unavailable. */
uint64_t emu_virtual_hid_boot_id(void);


#if CONFIG_EMU_HID_COMBINED_STAGING
#include "hid_dispatch.h"
/* Serialized non-owner console task; resolves publication per line. */
bool emu_virtual_hid_dispatch_combined(const char *line, size_t length,
                                      emu_hid_reply_t *reply);
#endif
