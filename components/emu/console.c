/*
 * Line console for tools/emu_console.py on the native USB port
 * (USB-Serial-JTAG), or on the USB-to-UART port when the speaker has taken
 * the native USB pins (MaTouch). Commands: see emu/console.h.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/gptimer.h"
#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"
#include "soc/uart_pins.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "emu/board.h"
#include "emu/console.h"
#include "emu/disks.h"
#include "emu/lcd.h"
#include "emu/speaker.h"
#include "emu/touch.h"
#include "emu_internal.h"
#include "console_framing.h"
#include "console_policy.h"
#include "hid_dispatch.h"
#if CONFIG_EMU_HID_FIRMWARE_IDENTITY
#include "firmware_identity.h"
#include "esp_app_desc.h"
#endif

#if CONFIG_EMU_HID_MANAGED
#define CONSOLE_MODE EMU_CONSOLE_MODE_MANAGED
#define CONSOLE_MANAGED true
#else
#define CONSOLE_MODE EMU_CONSOLE_MODE_LEGACY
#define CONSOLE_MANAGED false
#endif

#if CONFIG_EMU_SPEAKER
#define CONSOLE_HAS_SPEAKER true
#else
#define CONSOLE_HAS_SPEAKER false
#endif

#if CONFIG_HEAP_TRACING_STANDALONE
#define CONSOLE_HAS_HEAP true
#else
#define CONSOLE_HAS_HEAP false
#endif

#if CONFIG_EMU_HID_COMBINED_STAGING
#else
static emu_hid_call_result_t console_hid_call(
    void *context,
    const emu_hid_request_t *request,
    emu_hid_response_t *response,
    uint64_t timeout_us)
{
    (void)context;
    return emu_virtual_hid_call(
        request, response, timeout_us);
}
#endif

#define UART_BAUD       921600

static const char *TAG = "console";

typedef enum {
    CONSOLE_NOT_INITIALIZED,
    CONSOLE_STARTING,
    CONSOLE_READY,
    CONSOLE_FAILED = 4,
} console_state_t;

static atomic_int s_console_state =
    CONSOLE_NOT_INITIALIZED;

static console_state_t console_state(void)
{
    return atomic_load_explicit(
        &s_console_state, memory_order_acquire);
}

static void console_set_state(console_state_t state)
{
    atomic_store_explicit(
        &s_console_state, state, memory_order_release);
}

#if CONFIG_EMU_SPEAKER && BOARD_SPEAKER_TAKES_USB

/* UART0 (the board's USB-to-UART bridge) */
static void console_write(const char *data, size_t len)
{
    uart_write_bytes(UART_NUM_0, data, len);
}

static int console_read_byte(uint8_t *byte)
{
    return uart_read_bytes(
        UART_NUM_0, byte, 1, portMAX_DELAY);
}

/* ESP logs go to the UART too: the native USB console is gone */
static int log_vprintf(const char *fmt, va_list args)
{
    char buf[256];
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n > 0) {
        console_write(buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
    }
    return n;
}

static emu_console_start_result_t console_open(void)
{
    const uart_config_t cfg = {
        .baud_rate = UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_XTAL, /* 921600 needs a stable clock */
    };
    /* Param and pins before install (IDF examples). TX ring: try 16 KB for
     * screen dumps, then 2 KB if internal RAM is tight after lcd_init. */
    if (uart_param_config(UART_NUM_0, &cfg) != ESP_OK ||
        uart_set_pin(UART_NUM_0, U0TXD_GPIO_NUM, U0RXD_GPIO_NUM,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK) {
        return EMU_CONSOLE_START_DRIVER_ERROR;
    }
    if (uart_driver_install(UART_NUM_0, 1024, 16384, 0, NULL, 0) != ESP_OK &&
        uart_driver_install(UART_NUM_0, 1024, 2048, 0, NULL, 0) != ESP_OK) {
        return EMU_CONSOLE_START_DRIVER_ERROR;
    }
    esp_log_set_vprintf(log_vprintf);
    ESP_LOGI(TAG, "console on UART0, %d baud", UART_BAUD);
    return EMU_CONSOLE_START_OK;
}

#else

/* USB-Serial-JTAG (native USB port) */
#if CONFIG_EMU_BOARD_WAVESHARE
#if !CONFIG_ESP_CONSOLE_UART || CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG
#error "Waveshare USB commands require UART diagnostics without secondary USB output"
#endif
#if !CONFIG_USJ_ENABLE_USB_SERIAL_JTAG
#error "Waveshare USB commands require USB Serial/JTAG enabled"
#endif
#endif
static void console_write(const char *data, size_t len)
{
    if (console_state() != CONSOLE_READY) {
        return;
    }

    /* Straight to the driver in chunks that fit its TX ring; stdio would
     * drop data whenever the host is slower than 50 ms. Give up if the
     * host stops reading.
     */
    for (size_t off = 0; off < len;) {
        size_t chunk = len - off < 1024 ? len - off : 1024;
        int n = usb_serial_jtag_write_bytes(data + off, chunk, pdMS_TO_TICKS(2000));
        if (n <= 0) {
            break;
        }
        off += n;
    }
}

static int console_read_byte(uint8_t *byte)
{
#if CONFIG_EMU_BOARD_WAVESHARE
    return usb_serial_jtag_read_bytes(
        byte, 1, portMAX_DELAY);
#else
    int c = fgetc(stdin);

    if (c == EOF) {
        clearerr(stdin);
        return -1;
    }

    *byte = (uint8_t)c;
    return 1;
#endif
}

static emu_console_start_result_t console_open(void)
{
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.tx_buffer_size = 4096;
    if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
        return EMU_CONSOLE_START_DRIVER_ERROR;
    }

#if CONFIG_EMU_BOARD_WAVESHARE
    /* Keep ESP-IDF diagnostics on UART. USB has a dedicated command reader. */
    ESP_LOGI(TAG, "console on USB Serial/JTAG (direct RX/TX)");
#else
    usb_serial_jtag_vfs_use_driver();
    setvbuf(stdin, NULL, _IONBF, 0);
#endif
    return EMU_CONSOLE_START_OK;
}

#endif

void emu_console_printf(const char *fmt, ...)
{
    if (console_state() != CONSOLE_READY) {
        return;
    }

    char buf[256];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0) {
        console_write(buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1);
    }
}

static void base64_line(const uint8_t *in, size_t len, char *out)
{
    static const char table[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = in[i] << 16;
        if (i + 1 < len) v |= in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = table[(v >> 18) & 63];
        out[o++] = table[(v >> 12) & 63];
        out[o++] = i + 1 < len ? table[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? table[v & 63] : '=';
    }
    out[o] = 0;
}

static uint16_t *s_lcd_fb;

/* Screen as big-endian RGB565: the machine's screen at its own resolution,
 * or with `lcd` the whole panel. A few rows at a time (a whole screen and
 * its base64 would take MBs): 12 rows of any width are whole 96-byte lines.
 */
#define DUMP_ROWS   12

/* A machine's line is drawn into a line of its own and the mode's width of
 * it taken: a machine whose mode changes on its own task between
 * screen_mode() and render_line() (the ST's resolution, the C128's 40/80
 * key) draws a line of the new width, and drawn straight into buf the last
 * row of every DUMP_ROWS overran it. No machine draws a wider line (the
 * presenter takes 1536 pixels at most).
 */
#define DUMP_LINE   2048

static void dump_screen(bool lcd)
{
    const emu_machine_t *m = emu_machine();
    emu_screen_t mode = { 0 };
    int repeat = 1;
    if (lcd) {
        if (s_lcd_fb == NULL) {
            emu_console_printf("EMUSCREEN ERROR no LCD\n");
            return;
        }
        mode = (emu_screen_t){ .width = BOARD_LCD_H_RES, .height = BOARD_LCD_V_RES };
    } else {
        m->screen_mode(&mode);
        if (mode.width <= 0 || mode.height <= 0 ||
            mode.width > DUMP_LINE || mode.height > 2048) {
            emu_console_printf("EMUSCREEN ERROR invalid geometry\n");
            return;
        }
        /* Pixel shape on the panel: view width / width wide, panel height / height tall */
        int view_w = mode.view_w > 0 ? mode.view_w : emu_view_width();
        int view_h = mode.view_h > 0 ? mode.view_h : BOARD_LCD_V_RES;
        int cols = mode.src_w > 0 ? mode.src_w : mode.width;
        repeat = (view_h * cols + view_w * mode.height / 2) / (view_w * mode.height);
        repeat = repeat < 1 ? 1 : repeat;
    }
    size_t row_bytes = mode.width * sizeof(uint16_t);
    size_t chunk = row_bytes * DUMP_ROWS;
    uint16_t *buf = heap_caps_malloc(chunk, MALLOC_CAP_SPIRAM);
    char *text = heap_caps_malloc(chunk / 96 * 130 + 160, MALLOC_CAP_SPIRAM);
    int line_w = mode.width > DUMP_LINE ? mode.width : DUMP_LINE;
    uint16_t *line = lcd ? NULL : heap_caps_malloc(line_w * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (buf == NULL || text == NULL || (!lcd && line == NULL)) {
        emu_console_printf("EMUSCREEN ERROR\n");
        free(buf);
        free(text);
        free(line);
        return;
    }

    /* The machine's lines rendered here, not by the presenter meanwhile
     * (render_line() isn't for two tasks at once); the panel's read back
     * as the presenter left it
     */
    if (!emu_present_hold(true)) {
        emu_console_printf("EMUSCREEN ERROR presenter busy\n");
        free(buf);
        free(text);
        free(line);
        return;
    }
    /* stdout stays locked so log lines from other tasks wait meanwhile */
    fflush(stdout);
    flockfile(stdout);
    size_t len = sprintf(text, "\nEMUSCREEN %d %d %d\n", mode.width, mode.height, repeat);
    console_write(text, len);
    for (int y = 0; y < mode.height; y += DUMP_ROWS) {
        int rows = mode.height - y < DUMP_ROWS ? mode.height - y : DUMP_ROWS;
        if (lcd) {
            lcd_read(y, rows, buf);     /* (the Tab5's panel, not the copy) */
        }
        for (int r = 0; r < rows; r++) {
            uint16_t *row = buf + r * mode.width;
            const uint16_t *from = row;
            if (!lcd) {
                m->render_line(y + r, line);
                from = line;
            }
            for (int x = 0; x < mode.width; x++) {
                row[x] = __builtin_bswap16(from[x]);
            }
        }
        size_t bytes = rows * row_bytes;
        len = 0;
        for (size_t off = 0; off < bytes; off += 96) {
            size_t n = bytes - off < 96 ? bytes - off : 96;
            base64_line((const uint8_t *)buf + off, n, text + len);
            len += strlen(text + len);
            text[len++] = '\n';
        }
        console_write(text, len);
    }
    console_write("EMUSCREEN END\n", 14);
    funlockfile(stdout);
    emu_present_hold(false);
    free(buf);
    free(text);
    free(line);
}

/* Machine state for debugging */
#if CONFIG_EMU_HID_FIRMWARE_IDENTITY
/* Read-only descriptor query; no HID manager/session operation. */
static bool console_firmware_identity(const char *line, size_t len)
{
    uint64_t nonce = 0;
    emu_id_parse_t result = emu_id_parse(line, len, &nonce);
    if (result == EMU_ID_NOT_COMMAND) return false;
    if (result != EMU_ID_OK) {
        static const char error[] = "EMUID ERROR INVALID\n";
        console_write(error, sizeof(error) - 1);
        return true;
    }
    const uint64_t boot = emu_virtual_hid_boot_id();
    const esp_app_desc_t *app = esp_app_get_description();
    if (boot == 0 || app == NULL) {
        static const char error[] = "EMUID ERROR NOT_READY\n";
        console_write(error, sizeof(error) - 1);
        return true;
    }
    const char *end = memchr(app->project_name, 0, sizeof(app->project_name));
    char reply[EMU_ID_REPLY_MAX + 1];
    size_t written = end == NULL ? 0 :
        emu_id_reply(nonce, boot, app->project_name,
                     (size_t)(end - app->project_name), reply, sizeof(reply));
    if (written == 0) {
        static const char error[] = "EMUID ERROR PROJECT\n";
        console_write(error, sizeof(error) - 1);
        return true;
    }
    console_write(reply, written);
    return true;
}
#endif

static void print_info(void)
{
    const emu_machine_t *m = emu_machine();
    emu_info_t info;
    emu_info(&info);
    emu_screen_t mode = { 0 };
    char line[160] = "";
    if (emu_started()) {
        m->screen_mode(&mode);
        if (m->console_info) {
            m->console_info(line, sizeof(line));
        }
    }
    static const char *const states[] = { "setup", "running", "paused", "halted", "stopped" };
    const char *state = emu_failed() ? "failed" : states[info.state];
    emu_console_printf("EMUINFO %s %s mode %dx%d %d Hz signature %08lx %s\n", m->short_name,
                       state, mode.width, mode.height, mode.hz,
                       emu_started() ? (unsigned long)m->screen_signature() : 0ul, line);
}

typedef struct {
    int drive;
    const char *name;
} disk_cmd_t;

/* Insert `name`, "" ejects, "+" makes a new blank disk */
static void disk_command(void *arg)
{
    const disk_cmd_t *c = arg;
    char made[32];
    if (c->name[0] == 0) {
        disks_eject(c->drive);
    } else if (strcmp(c->name, "+") == 0) {
        disks_create(c->drive, disks_default_size(c->drive), made, sizeof(made));
    } else {
        disks_insert(c->drive, c->name);
    }
}

/* ---- p: a profile of a core (1: the emulation, 0: the presenter, WiFi, ...) ---- */

#define PROFILE_HZ      20000
#define PROFILE_MAX     32000

static uint32_t *s_prof;
static int s_prof_size;
static volatile int s_prof_n, s_prof_want;

/* The interrupted program counter (Xtensa: a level 1 interrupt's EPC1;
 * RISC-V: mepc)
 */
static bool IRAM_ATTR profile_tick(gptimer_handle_t t, const gptimer_alarm_event_data_t *e, void *ctx)
{
    uint32_t pc;
#if __XTENSA__
    __asm__ volatile("rsr.epc1 %0" : "=a"(pc));
#else
    __asm__ volatile("csrr %0, mepc" : "=r"(pc));
#endif
    if (s_prof_n < s_prof_want) {
        s_prof[s_prof_n++] = pc;
    }
    return false;
}

/* On the core sampled, above the emulation (it doesn't yield while it's
 * behind), so the timer's interrupt is that core's
 */
static void profile_task(void *arg)
{
    TaskHandle_t console = arg;
    gptimer_handle_t t = NULL;
    gptimer_config_t cfg = { .clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP,
                             .resolution_hz = 1000000 };
    gptimer_event_callbacks_t cbs = { .on_alarm = profile_tick };
    gptimer_alarm_config_t alarm = { .alarm_count = 1000000 / PROFILE_HZ, .flags.auto_reload_on_alarm = true };
    if (gptimer_new_timer(&cfg, &t) == ESP_OK && gptimer_register_event_callbacks(t, &cbs, NULL) == ESP_OK &&
        gptimer_set_alarm_action(t, &alarm) == ESP_OK && gptimer_enable(t) == ESP_OK && gptimer_start(t) == ESP_OK) {
        while (s_prof_n < s_prof_want) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        gptimer_stop(t);
        gptimer_disable(t);
    }
    if (t) {
        gptimer_del_timer(t);
    }
    xTaskNotifyGive(console);
    vTaskDelete(NULL);
}

static void profile(int samples, int core)
{
    if (samples <= 0 || samples > PROFILE_MAX) {
        samples = 8000;
    }
    /* Only what's asked: on the MaTouch a running machine leaves ~200 KB
     * of PSRAM, too little for the largest buffer at once
     */
    if (s_prof_size < samples) {
        heap_caps_free(s_prof);
        s_prof = heap_caps_malloc(samples * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
        if (s_prof == NULL) {
            s_prof = heap_caps_malloc(samples * sizeof(uint32_t), MALLOC_CAP_DEFAULT);
        }
        s_prof_size = s_prof ? samples : 0;
        if (s_prof == NULL) {
            emu_console_printf("EMUPROF END\n");
            return;
        }
    }
    s_prof_n = 0;
    s_prof_want = samples;
    xTaskCreatePinnedToCore(profile_task, "profile", 3072, xTaskGetCurrentTaskHandle(), 20, NULL, core == 0 ? 0 : 1);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(samples * 1000 / PROFILE_HZ + 5000));
    for (int i = 0; i < s_prof_n; i += 16) {
        char line[16 * 9 + 16];
        int n = snprintf(line, sizeof(line), "EMUPROF");
        for (int j = i; j < i + 16 && j < s_prof_n; j++) {
            n += snprintf(line + n, sizeof(line) - n, " %08lx", (unsigned long)s_prof[j]);
        }
        emu_console_printf("%s\n", line);
    }
    emu_console_printf("EMUPROF END\n");
}

static void console_task(void *arg)
{
    while (console_state() == CONSOLE_STARTING) {
        vTaskDelay(1);
    }

    if (console_state() != CONSOLE_READY) {
        vTaskDelete(NULL);
        return;
    }

    emu_console_framer_t framer;
    emu_console_framer_init(&framer);

#if CONFIG_EMU_HID_COMBINED_STAGING
#else
    const emu_hid_dispatch_t dispatch = {
        .managed = CONSOLE_MANAGED,
        .boot_id = emu_virtual_hid_boot_id(),
        .call = console_hid_call,
        .context = NULL
    };
#endif

    for (;;) {
        uint8_t byte = 0;
        int received = console_read_byte(&byte);

        if (received != 1) {
            /*
             * A zero-byte read does not prove a discontinuity.
             * A reported error invalidates the partial frame.
             */
            if (received < 0 || received > 1) {
                emu_console_framer_discard(&framer);
            }

            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        emu_console_frame_result_t frame =
            emu_console_framer_feed(&framer, byte);

        if (frame != EMU_CONSOLE_FRAME_LINE) {
            continue;
        }

        const char *line = framer.line;

        emu_console_route_t route =
            emu_console_policy_route(
                CONSOLE_MODE,
                emu_started(),
                CONSOLE_HAS_SPEAKER,
                CONSOLE_HAS_HEAP,
                line,
                framer.length);

        switch (route) {
        case EMU_CONSOLE_ROUTE_IGNORE:
            continue;

        case EMU_CONSOLE_ROUTE_HID: {
#if CONFIG_EMU_HID_FIRMWARE_IDENTITY
            if (console_firmware_identity(line, framer.length)) continue;
#endif
            emu_hid_reply_t reply;

#if CONFIG_EMU_HID_COMBINED_STAGING
            if (emu_virtual_hid_dispatch_combined(
#else
            if (emu_hid_dispatch(
                    &dispatch,
#endif
                    line,
                    framer.length,
                    &reply)) {
                console_write(reply.text, reply.length);
            }
            continue;
        }

        case EMU_CONSOLE_ROUTE_BLOCKED:
            emu_console_printf("EMUERROR command blocked\n");
            continue;

        case EMU_CONSOLE_ROUTE_NOT_RUNNING:
            emu_console_printf("EMUERROR machine not running\n");
            continue;

        case EMU_CONSOLE_ROUTE_DELEGATE:
            if (CONSOLE_MODE == EMU_CONSOLE_MODE_LEGACY &&
                emu_machine()->console_command) {
                emu_machine()->console_command(line);
            }
            continue;

        case EMU_CONSOLE_ROUTE_COMMON:
            break;

        default:
            continue;
        }

        switch (line[0]) {
        case 's':
            if (emu_started()) {
                dump_screen(false);
            }
            break;
        case 'L':
            dump_screen(true);
            break;
        case 'r':
            emu_request_reset();
            break;
        case 'x': {
            /* Hold off this core's (core 0's) interrupts, as a flash write
             * does: the RGB panel loses refills and must be back in step
             * at the next VSYNC (lcd_resyncs())
             */
            int ms = atoi(line + 1);
            ms = ms < 1 ? 1 : ms > 100 ? 100 : ms;
            portDISABLE_INTERRUPTS();
            esp_rom_delay_us(ms * 1000);
            portENABLE_INTERRUPTS();
            break;
        }
        case 'F': {
            int drive = -1, at = 0;
            if (sscanf(line + 1, " %d %n", &drive, &at) >= 1 && drive >= 0 &&
                disks_ready() && drive < disks_config()->drives) {
                disk_cmd_t c = { drive, line + 1 + at };
                emu_paused(disk_command, &c);
            }
            break;
        }
        case 't': {
            int x = 0, y = 0, ms = 150, x2 = 0, y2 = 0;
            int n = sscanf(line + 1, "%d %d %d %d %d", &x, &y, &ms, &x2, &y2);
            if (n == 5) {
                touch_inject_drag(x, y, x2, y2, ms);
            } else if (n >= 2) {
                touch_inject(x, y, ms);
            }
            break;
        }
        case 'i':
            print_info();
            break;
        case 'u': {
            /* Until the machine has typed what it was given */
            const emu_machine_t *m = emu_machine();
            float limit = 60;
            sscanf(line + 1, "%f", &limit);
            if (!(limit >= 0 && limit <= 60)) {
                limit = 60;
            }
            if (m->typing == NULL) {
                emu_console_printf("no typing\n");
                break;
            }
            int64_t until = esp_timer_get_time() + (int64_t)(limit * 1e6f);
            while (m->typing() && esp_timer_get_time() < until) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            if (m->typing()) {
                emu_console_printf("still typing after %g s\n", (double)limit);
            } else {
                emu_console_printf("typed\n");
            }
            break;
        }
        case 'p': {
            int samples = 0, core = 1;
            sscanf(line + 1, "%d %d", &samples, &core);
            profile(samples, core);
            break;
        }
#if CONFIG_HEAP_TRACING_STANDALONE
        case 'h':
            heap_watch_command(line + 1);
            break;
#endif
#if CONFIG_EMU_SPEAKER
        case 'v': {
            const char *arg = line + 1 + strspn(line + 1, " ");
            if (*arg == 'm') {
                speaker_set_muted(!speaker_muted());
            } else if (*arg != 0) {
                speaker_set_volume(atoi(arg));
            }
            if (*arg != 0) {
                speaker_save();
            }
            emu_console_printf("volume %d%s\n", speaker_volume(), speaker_muted() ? ", muted" : "");
            break;
        }
#endif
        default:
            break;
        }
    }
}

emu_console_start_result_t emu_console_start(uint16_t *lcd_fb)
{
    int expected = CONSOLE_NOT_INITIALIZED;

    if (!atomic_compare_exchange_strong_explicit(
            &s_console_state, &expected,
            CONSOLE_STARTING,
            memory_order_acq_rel,
            memory_order_acquire)) {
        ESP_LOGE(TAG, "console startup already attempted");
        return EMU_CONSOLE_START_DRIVER_ERROR;
    }

    s_lcd_fb = lcd_fb;

    emu_console_start_result_t result = console_open();

    if (result != EMU_CONSOLE_START_OK) {
        console_set_state(CONSOLE_FAILED);

        ESP_LOGE(TAG, "console open failed: %d", (int)result);
        return result;
    }

    /* Commands may write NVS: keep stack internal. */
    if (xTaskCreatePinnedToCoreWithCaps(
            console_task, "console", 8192, NULL, 3,
            NULL, 0,
            MALLOC_CAP_INTERNAL |
            MALLOC_CAP_DMA |
            MALLOC_CAP_8BIT) != pdPASS) {

        console_set_state(CONSOLE_FAILED);

        ESP_LOGE(TAG,
                 "console task creation failed (driver retained)");

        return EMU_CONSOLE_START_TASK_ERROR;
    }

    console_set_state(CONSOLE_READY);

    ESP_LOGI(TAG, "CONSOLE_READY");

    return EMU_CONSOLE_START_OK;
}
