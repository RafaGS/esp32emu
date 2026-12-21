#pragma once

/*
 * The emulator runtime on the Makerfabs MaTouch ESP32-S3 7": a machine
 * (Atari STE, Macintosh, ...) describes itself in an emu_machine_t, and
 * emu_run() does the rest:
 *
 *   core 1: the emulation task, one machine frame at a time, paced by the
 *           clock (or by the speaker's I2S clock with CONFIG_EMU_SPEAKER)
 *   core 0: presenter (machine screen scaled onto the LCD when it changed),
 *           serial console, stats (1 s), the supervisor (2 s hold on the
 *           top-right corner: the main task opens the setup screen), WiFi,
 *           NimBLE, web
 *
 * Boot order: NVS, the machine's memory (first: big blocks fragment
 * later), SD card and disks, LCD, touch, console, WiFi (before BLE: it
 * needs the bigger internal RAM blocks), web, BLE, setup screen, start.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "emu/disks.h"
#include "emu/json.h"

typedef struct {
    int width;
    int height;
    int hz;                     /* frames per second of the emulated video */
    /* Optional (0: the machine's view_width at the panel's height, every
     * column): the picture's size on the panel, centred, and the columns of
     * it shown (src_x, src_w), e.g. the Amiga's super-hires frames 1:1
     */
    int view_w, view_h;
    int src_x, src_w;
} emu_screen_t;

typedef enum {
    EMU_SCALE_NEAREST,          /* nearest pixel (colour pictures) */
    EMU_SCALE_SMOOTH,           /* filtered (black and white at odd factors) */
} emu_scale_t;

/* A row of choices on the setup screen: "System   [TOS 1.62] [TOS 2.06]".
 * Changing one while the machine runs makes "Start" a "Restart", unless
 * it's `live`: set() changes the running machine itself (between frames).
 * A row whose buttons another choice decides: the machine's choice_names().
 */
typedef struct {
    const char *label;
    const char *const *names;   /* button labels, ends with ""; "a\nb": b smaller
                                   under a ("640 x 480\nup to 256 colours") */
    int (*get)(void);
    void (*set)(int index);     /* also saves it */
    bool live;                  /* takes effect without a restart */
} emu_choice_t;

typedef struct {
    const char *name;           /* "Atari STE": titles, web page, mDNS */
    const char *short_name;     /* "Atari": "Start Atari", "Reset Atari" */
    int view_width;             /* picture width at 600 lines high (the 1024 x 600 MaTouch);
                                   other panels scale it to their height */
    emu_scale_t scale;

    /* Power-on, before anything else takes PSRAM */
    void (*reserve_memory)(void);
    /* Right after the SD card was mounted (or wasn't) */
    void (*storage)(bool sd_card);
    /* (Re)start with the current settings; false if it can't */
    bool (*start)(void);
    void (*reset)(void);        /* cold reset (emulation paused) */
    void (*run_frame)(void);
    bool (*halted)(void);       /* the CPU stopped until a reset */

    void (*screen_mode)(emu_screen_t *mode);
    uint32_t (*screen_signature)(void);     /* changes when the picture does */
    void (*render_line)(int y, uint16_t *dst);      /* RGB565, mode.width pixels */
    /* Optional: a key for line y, changing whenever what render_line(y)
     * gives does. The presenter reads a line's key before it renders the
     * line, so the machine changes the key after what it describes (the
     * emulation's writes, on the other core). With it, the presenter looks
     * after every frame (not every 40 ms) and renders only the lines whose
     * keys changed (and every line every 2 s, compared as without it), as
     * many rows a second as its budget allows; NULL: every 40 ms, every line
     * rendered to find the changed ones.
     */
    uint32_t (*line_key)(int y);

    /* Sound, 16-bit stereo (render NULL: none) */
    int audio_hz;
    void (*audio_enable)(bool on);
    int (*audio_render)(int16_t *dst, int frames);
    int (*audio_pending)(void);

    /* Input, from other tasks */
    void (*hid_key)(uint8_t usage, bool pressed);   /* HID usage, $E0-$E7 modifiers */
    void (*hid_mouse)(int dx, int dy, uint8_t buttons);
    /* Touch on the picture, in machine screen pixels (NULL: not used) */
    void (*touch)(int x, int y, bool pressed);
    /* Or the touch screen as a touchpad for the machine's mouse (NULL: not
     * used; it wins over touch): a finger's moves anywhere on the panel, in
     * machine screen pixels; buttons bit 0 the left (a tap clicks; a tap
     * and touching again drags with it), bit 1 the right (held down while
     * the finger, held still for half a second, stays)
     */
    void (*touchpad)(int dx, int dy, uint8_t buttons);

    /* Setup screen */
    const emu_choice_t *choices;
    int choice_count;
    /* Rows whose buttons another choice decides (the MSX's memory by its
     * model): row i's buttons now, or NULL for its own names. The rows
     * follow whenever a choice changes. NULL: none do.
     */
    const char *const *(*choice_names)(int i);

    /* Disk images on the SD card for the machine's drives (NULL: none) */
    const disks_config_t *disks;
    /* JavaScript for the web page, served as /machine.js (NULL: none): it can
     * call registerConverter({description, extensions, convert}) so that
     * dropped files with those extensions are turned into disk images in the
     * browser, and registerPacker({description, pack}) so that the other
     * files (loose, in dropped folders or in ZIP files) are put together on
     * one (see web/index.html). Usually an EMBED_FILES start and end.
     */
    const char *web_script, *web_script_end;

    /* Status for the web page: EMU_STATUS_ROWS adds the machine card's rows
     * (emu_json_row()), EMU_STATUS_DRIVES its drives (emu_json_drive())
     */
    void (*status)(emu_json_t *j, int section);
    void (*console_info)(char *buf, size_t len);
    /* Console lines the runtime doesn't know (e.g. 'R'); true if handled */
    bool (*console_command)(const char *line);
    /* Whether text given to the machine's typing (its console's T) is still
     * being typed: the console's u waits till it isn't. NULL: no typing.
     */
    bool (*typing)(void);
    /* Once a second from a core 0 task (e.g. save a setting) */
    void (*every_second)(void);
} emu_machine_t;

enum { EMU_STATUS_ROWS, EMU_STATUS_DRIVES };

/* Call it last in app_main(). With the setup screen it never returns: the
 * calling task (the main task, its stack in internal RAM) goes on to show
 * the setup screen whenever the corner is held. Without one it returns once
 * everything runs in tasks.
 */
void emu_run(const emu_machine_t *machine);

const emu_machine_t *emu_machine(void);

typedef enum {
    EMU_SETUP,                  /* setup screen before the first start */
    EMU_RUNNING,
    EMU_PAUSED,                 /* setup screen while the machine waits */
    EMU_HALTED,                 /* the CPU stopped until a reset */
    EMU_STOPPED,                /* the debugger stopped it (emudbg.h) */
} emu_state_t;

typedef struct {
    emu_state_t state;
    float fps;                  /* frames emulated per second, last second */
    int speed;                  /* % of real speed */
    float load[2];              /* % busy, cores 0 and 1, last second */
    float temperature;          /* chip, degrees C, as last measured; NAN if never */
    uint32_t session_s;         /* seconds since the machine was (re)started */
    bool sd_card;
} emu_info_t;

/* Updated about once a second; safe from any task */
void emu_info(emu_info_t *info);

/* Have the chip temperature measured (at most every 5 s) */
void emu_measure_temperature(void);

/* Cold reset from the emulation task */
void emu_request_reset(void);

/* Run fn only on a started machine, after CPU and presenter pause ACKs.
 * False if unavailable, busy, or a pause acknowledgement times out.
 */
bool emu_paused(void (*fn)(void *arg), void *arg);

/* Start the running machine again after CPU, presenter and audio ACKs.
 * A failed initialization/reopen leaves it stopped; no automatic retry.
 */
bool emu_restart(void);

/* Take the machine's offer for a drive's disk (disks_config_t.offer): its
 * settings change and a running machine restarts with them.
 * False if unavailable or restart fails; no automatic second start.
 */
bool emu_take_offer(int drive);

/* Restart the board and go straight into the machine (for memory that only
 * fits in one block right after power-on)
 */
void emu_reboot_into_machine(void);

/* Text for the setup screen: what the SD card is used for (by default
 * "Disk images on the SD card" or "No SD card")
 */
void emu_set_drive_info(const char *text);

/* Why the machine can't start (e.g. "No ROM"), shown on the setup screen;
 * NULL clears it
 */
void emu_set_message(const char *text);
