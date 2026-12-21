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
bool emu_console_start(uint16_t *lcd_fb);
void emu_web_start(void);
