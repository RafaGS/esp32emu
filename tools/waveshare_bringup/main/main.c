/*
 * Waveshare ESP32-P4-WIFI6-DEV-KIT bring-up: checks the board's hardware
 * through the esp32emu runtime's own functions (the code a machine runs on),
 * from a serial menu on the USB-C UART port (CH343P, UART0, 115200).
 *
 *   display [n]   patterns on the 1280x800 picture (lcd_flush, lcd_put_strip)
 *   backlight N   0-100 (the BSP's call; the runtime sets 80 at start)
 *   touch [s]     the touch panel, in picture pixels, for s seconds (30)
 *   sd            mount, list, write/read/compare/remove a temporary file
 *   audio         a short 440 Hz tone through the codec
 *   memory        heap report and the snapshots taken after each step
 *   all           sd, display, touch (15 s), audio, memory
 *   stress [s]    concurrent LCD/touch, SD and audio (30 s, q stops)
 *
 * Nothing here is a result until the board shows it: every output says what
 * the code did, and what only your eyes and ears can confirm.
 */
#include <stdatomic.h>
#include <dirent.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver/uart.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "bsp/esp32_p4_platform.h"
#include "emu/board.h"
#include "emu/lcd.h"
#include "emu/sdcard.h"
#include "emu/speaker.h"
#include "emu/touch.h"

#define W   BOARD_LCD_H_RES
#define H   BOARD_LCD_V_RES

static const char *TAG = "bringup";

static uint16_t *s_fb;          /* lcd_init()'s picture */
static bool s_lcd_tried, s_touch_ok, s_touch_tried;
static bool s_sd_ok;

/* ---- Memory ---- */

typedef struct {
    char label[40];
    size_t psram_free, psram_largest, int_free, int_largest, dma_free, dma_largest;
} snapshot_t;

static snapshot_t s_snaps[12];
static int s_nsnaps;

static void mem_print(const char *label, const snapshot_t *s)
{
    printf("  %-34s PSRAM free %8u (largest %8u)  internal free %7u (largest %7u)  DMA free %7u (largest %7u)\n",
           label, (unsigned)s->psram_free, (unsigned)s->psram_largest, (unsigned)s->int_free,
           (unsigned)s->int_largest, (unsigned)s->dma_free, (unsigned)s->dma_largest);
}

static void mem_snapshot(const char *label)
{
    snapshot_t s = { 0 };
    snprintf(s.label, sizeof(s.label), "%s", label);
    s.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s.psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    s.int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s.int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    s.dma_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    s.dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (s_nsnaps < (int)(sizeof(s_snaps) / sizeof(s_snaps[0]))) {
        s_snaps[s_nsnaps++] = s;
    }
    mem_print(label, &s);
}

static void cmd_memory(void)
{
    printf("-- memory (heap_caps) --\n");
    printf("  PSRAM total %u, free %u, largest free block %u, minimum ever free %u\n",
           (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
    printf("  internal total %u, free %u, largest free block %u, minimum ever free %u\n",
           (unsigned)heap_caps_get_total_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    printf("  internal DMA-capable: free %u, largest %u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    printf("  snapshots (taken after each step; the heap's own figures, nothing added up):\n");
    for (int i = 0; i < s_nsnaps; i++) {
        mem_print(s_snaps[i].label, &s_snaps[i]);
    }
    if (s_nsnaps >= 2) {
        printf("  PSRAM taken since the first snapshot: %d bytes\n",
               (int)s_snaps[0].psram_free - (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

/* ---- Drawing: RGB565 into the picture, a 5x7 font ---- */

#define RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define BLACK   0x0000
#define WHITE   0xFFFF
#define RED     RGB(255, 0, 0)
#define GREEN   RGB(0, 255, 0)
#define BLUE    RGB(0, 0, 255)
#define YELLOW  RGB(255, 255, 0)
#define CYAN    RGB(0, 255, 255)
#define MAGENTA RGB(255, 0, 255)
#define GREY    RGB(80, 80, 80)

typedef struct {
    char c;
    uint8_t rows[7];
} glyph_t;

static const glyph_t font[] = {
    { '0', { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E } }, { '1', { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E } },
    { '2', { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F } }, { '3', { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E } },
    { '4', { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 } }, { '5', { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E } },
    { '6', { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E } }, { '7', { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
    { '8', { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E } }, { '9', { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C } },
    { 'A', { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } }, { 'B', { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E } },
    { 'C', { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E } }, { 'D', { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E } },
    { 'E', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F } }, { 'F', { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 } },
    { 'G', { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F } }, { 'H', { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 } },
    { 'I', { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E } }, { 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F } },
    { 'M', { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 } }, { 'N', { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 } },
    { 'O', { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } }, { 'P', { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 } },
    { 'R', { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 } }, { 'S', { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E } },
    { 'T', { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 } }, { 'U', { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E } },
    { 'W', { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 } }, { 'X', { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 } },
    { 'Y', { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 } }, { ':', { 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00 } },
    { '-', { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 } }, { '=', { 0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00 } },
};

static void fill_rect(int x, int y, int w, int h, uint16_t c)
{
    for (int j = y < 0 ? 0 : y; j < y + h && j < H; j++) {
        for (int i = x < 0 ? 0 : x; i < x + w && i < W; i++) {
            s_fb[j * W + i] = c;
        }
    }
}

static int text_width(const char *s, int scale)
{
    return (int)strlen(s) * 6 * scale;
}

static void draw_text(int x, int y, int scale, const char *s, uint16_t c)
{
    for (; *s; s++, x += 6 * scale) {
        for (size_t g = 0; g < sizeof(font) / sizeof(font[0]); g++) {
            if (font[g].c != *s) {
                continue;
            }
            for (int r = 0; r < 7; r++) {
                for (int b = 0; b < 5; b++) {
                    if (font[g].rows[r] & (0x10 >> b)) {
                        fill_rect(x + b * scale, y + r * scale, scale, scale, c);
                    }
                }
            }
            break;
        }
    }
}

static void draw_centered(int cx, int y, int scale, const char *s, uint16_t c)
{
    draw_text(cx - text_width(s, scale) / 2, y, scale, s, c);
}

static void line_h(int y, int thick, uint16_t c)
{
    fill_rect(0, y, W, thick, c);
}

static void line_v(int x, int thick, uint16_t c)
{
    fill_rect(x, 0, thick, H, c);
}

static void border(int t, uint16_t c)
{
    fill_rect(0, 0, W, t, c);
    fill_rect(0, H - t, W, t, c);
    fill_rect(0, 0, t, H, c);
    fill_rect(W - t, 0, t, H, c);
}

static void corners(int size)
{
    fill_rect(0, 0, size, size, RED);                   /* top left */
    fill_rect(W - size, 0, size, size, GREEN);          /* top right */
    fill_rect(0, H - size, size, size, BLUE);           /* bottom left */
    fill_rect(W - size, H - size, size, size, YELLOW);  /* bottom right */
}

/* ---- Display ---- */

static bool ensure_lcd(void)
{
    if (!s_lcd_tried) {
        s_lcd_tried = true;
        ESP_LOGI(TAG, "lcd_init(): DSI, JD9365, PPA, framebuffers, backlight %d%%", BOARD_LCD_BRIGHTNESS);
        s_fb = lcd_init();
        mem_snapshot("after lcd_init (DSI+panel+buffers)");
        if (s_fb == NULL) {
            ESP_LOGE(TAG, "lcd_init() failed: see the messages above");
        }
    }
    return s_fb != NULL;
}

enum { PAT_BLACK, PAT_WHITE, PAT_BARS, PAT_GRID, PAT_ORIENT, PAT_STRIPS, PAT_COUNT };
static const char *const pattern_names[PAT_COUNT] = {
    "black (whole screen black)", "white (whole screen white)",
    "colour bars (white yellow cyan green magenta red blue black; grey ramp below)",
    "grid (80 px; corners TL red, TR green, BL blue, BR yellow; centre cross)",
    "orientation (TOP/BOTTOM/LEFT/RIGHT, a big F top left, ticks every 100 px)",
    "strips (lcd_put_strip: red top row, green bottom row, blue left, yellow right)",
};

static void strip(int x, int w, int y, int n, uint16_t c)
{
    uint16_t *buf = heap_caps_malloc((size_t)w * n * sizeof(uint16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (buf == NULL) {
        ESP_LOGE(TAG, "no internal DMA RAM for a strip (%d bytes)", w * n * 2);
        return;
    }
    for (int i = 0; i < w * n; i++) {
        buf[i] = c;
    }
    lcd_put_strip(buf, x, w, y, n);
    lcd_strips_wait(0);
    heap_caps_free(buf);
}

static void show_pattern(int p)
{
    printf("  pattern %d: %s\n", p, pattern_names[p]);
    switch (p) {
    case PAT_BLACK:
        fill_rect(0, 0, W, H, BLACK);
        break;
    case PAT_WHITE:
        fill_rect(0, 0, W, H, WHITE);
        break;
    case PAT_BARS: {
        static const uint16_t bars[8] = { WHITE, YELLOW, CYAN, GREEN, MAGENTA, RED, BLUE, BLACK };
        for (int i = 0; i < 8; i++) {
            fill_rect(i * W / 8, 0, W / 8 + 1, H / 2, bars[i]);
        }
        for (int x = 0; x < W; x++) {
            int v = x * 255 / (W - 1);
            fill_rect(x, H / 2, 1, H / 2, RGB(v, v, v));
        }
        break;
    }
    case PAT_GRID:
        fill_rect(0, 0, W, H, BLACK);
        for (int x = 0; x < W; x += 80) {
            line_v(x, 1, GREY);
        }
        for (int y = 0; y < H; y += 80) {
            line_h(y, 1, GREY);
        }
        line_v(W / 2 - 1, 2, WHITE);
        line_h(H / 2 - 1, 2, WHITE);
        border(4, WHITE);
        corners(64);
        draw_centered(W / 2, H / 2 + 20, 6, "1280X800", WHITE);
        break;
    case PAT_ORIENT:
        fill_rect(0, 0, W, H, RGB(0, 0, 90));
        border(8, WHITE);
        for (int x = 100; x < W; x += 100) {
            char t[8];
            snprintf(t, sizeof(t), "%d", x);
            fill_rect(x, 8, 2, 30, WHITE);
            draw_text(x + 4, 40, 2, t, YELLOW);
        }
        for (int y = 100; y < H; y += 100) {
            char t[8];
            snprintf(t, sizeof(t), "%d", y);
            fill_rect(8, y, 30, 2, WHITE);
            draw_text(44, y - 7, 2, t, CYAN);
        }
        draw_centered(W / 2, 110, 8, "TOP", WHITE);
        draw_centered(W / 2, H - 170, 8, "BOTTOM", WHITE);
        draw_text(60, H / 2 - 28, 8, "LEFT", WHITE);
        draw_text(W - 60 - text_width("RIGHT", 8), H / 2 - 28, 8, "RIGHT", WHITE);
        draw_text(130, 180, 16, "F", RED);      /* upright and unmirrored only if the rotation is right */
        corners(40);
        break;
    case PAT_STRIPS:
        fill_rect(0, 0, W, H, RGB(40, 40, 40));
        draw_centered(W / 2, H / 2 - 20, 6, "STRIPS", WHITE);
        break;
    }
    lcd_flush(0, H);
    if (p == PAT_STRIPS) {
        strip(0, W, 0, 8, RED);
        strip(0, W, H - 8, 8, GREEN);
        strip(0, 32, H / 2 - 8, 16, BLUE);
        strip(W - 32, 32, H / 2 - 8, 16, YELLOW);
    }
}

static void cmd_display(int only)
{
    printf("-- display --\n");
    if (!ensure_lcd()) {
        printf("DISPLAY: FAIL (lcd_init returned NULL)\n");
        return;
    }
    printf("  picture %dx%d landscape, panel %dx%d portrait, PPA rotation, backlight %d%%\n", W, H,
           BOARD_PANEL_W, BOARD_PANEL_H, BOARD_LCD_BRIGHTNESS);
    for (int p = only >= 0 ? only : 0; p < (only >= 0 ? only + 1 : PAT_COUNT); p++) {
        show_pattern(p);
        if (only < 0) {
            vTaskDelay(pdMS_TO_TICKS(3000));
        }
    }
    printf("DISPLAY: initialised and drawn; the image itself is for you to judge:\n"
           "  F upright and not mirrored, TOP at the top, LEFT on the left, red corner top left,\n"
           "  all four coloured corners visible, white border complete on every side, no shift or cut.\n");
}

static void cmd_backlight(int percent)
{
    if (percent < 0 || percent > 100) {
        printf("BACKLIGHT: expected 0..100\n");
        return;
    }
    if (!ensure_lcd()) {
        printf("BACKLIGHT: FAIL (LCD unavailable)\n");
        return;
    }
    esp_err_t e = bsp_display_brightness_set(percent);
    printf("backlight %d%%: bsp_display_brightness_set -> %s\n", percent, esp_err_to_name(e));
}

/* ---- Touch ---- */

static bool ensure_touch(void)
{
    if (!ensure_lcd()) {
        return false;
    }
    if (!s_touch_tried) {
        s_touch_tried = true;
        s_touch_ok = touch_init();
        mem_snapshot("after touch_init");
        char id[5];
        if (s_touch_ok && touch_controller_id(id)) {
            printf("  touch: product ID register 0x8140 = \"%s\" (the BSP drives it with the GT911 driver;\n"
                   "  \"9271\" would be a GT9271, \"911\" a GT911: this register is what the chip says)\n", id);
        } else {
            printf("  touch: no controller ID read\n");
        }
    }
    return s_touch_ok;
}

static bool serial_key(void)
{
    uint8_t c;
    return uart_read_bytes(UART_NUM_0, &c, 1, 0) > 0;
}

static void touch_label(const char *s)
{
    fill_rect(20, 20, 760, 70, BLACK);
    draw_text(30, 30, 6, s, WHITE);
    lcd_flush(0, 110);
}

static void cmd_touch(int seconds)
{
    printf("-- touch (%d s; any key on the serial line stops it) --\n", seconds);
    if (!ensure_touch()) {
        printf("TOUCH: FAIL (no touch panel from touch_init)\n");
        return;
    }
    show_pattern(PAT_GRID);
    touch_label("TOUCH THE PANEL");
    int minx = W, maxx = -1, miny = H, maxy = -1, contacts = 0, releases = 0, samples = 0;
    bool was_down = false;
    int lx = -100, ly = -100;
    int64_t end = esp_timer_get_time() + (int64_t)seconds * 1000000;
    while (esp_timer_get_time() < end && !serial_key()) {
        int x = 0, y = 0;
        bool down = false;
        if (touch_read(&x, &y, &down) && down) {
            samples++;
            if (x < minx) minx = x;
            if (x > maxx) maxx = x;
            if (y < miny) miny = y;
            if (y > maxy) maxy = y;
            if (!was_down) {
                contacts++;
                printf("  DOWN  x=%4d y=%4d\n", x, y);
            } else if (abs(x - lx) + abs(y - ly) > 24) {
                printf("  MOVE  x=%4d y=%4d\n", x, y);
            }
            if (!was_down || abs(x - lx) + abs(y - ly) > 24) {
                char t[32];
                snprintf(t, sizeof(t), "X=%d Y=%d DOWN", x, y);
                fill_rect(x - 4, y - 4, 9, 9, MAGENTA);
                lcd_flush(y - 4 < 0 ? 0 : y - 4, y + 5 > H ? H : y + 5);
                touch_label(t);
                lx = x;
                ly = y;
            }
            was_down = true;
        } else if (was_down) {
            was_down = false;
            releases++;
            printf("  UP    last x=%4d y=%4d\n", lx, ly);
            char t[32];
            snprintf(t, sizeof(t), "UP X=%d Y=%d", lx, ly);
            touch_label(t);
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
    printf("  contacts %d, releases %d, samples %d\n", contacts, releases, samples);
    if (samples > 0) {
        printf("  range seen: x %d..%d of 0..%d, y %d..%d of 0..%d\n", minx, maxx, W - 1, miny, maxy, H - 1);
    }
    printf("TOUCH: %s\n  Orientation check: touching the red corner (top left of the picture) must report\n"
           "  small x and small y; the green corner (top right) large x, small y; the magenta trail must\n"
           "  appear under your finger. Coordinates are what touch_read() gives the machine (picture pixels).\n",
           contacts > 0 && releases > 0 ? "contact and release seen" : "NO contact/release seen in this run");
}

/* ---- microSD ---- */

#define SD_TEST_BYTES   (64 * 1024)

static void cmd_sd(void)
{
    printf("-- microSD --\n");
    mem_snapshot("before sdcard_mount");
    if (!sdcard_mount()) {
        s_sd_ok = false;

        if (sdcard_mount_state() != SDCARD_STATE_UNAVAILABLE) {
            printf("SD: FAIL_UNCERTAIN; bring-up stopped\n"
                   "LDO/DMA resources preserved; no automatic retry\n");

            for (;;) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }
        printf("SD: FAIL (sdcard_mount: no card or mount error, see the messages above; the card is not formatted)\n");
        return;
    }
    s_sd_ok = true;
    mem_snapshot("after sdcard_mount");
    sdcard_info_t info;
    if (sdcard_info(&info)) {
        printf("  card \"%s\" mfg 0x%02x, %s%s, %llu bytes (%llu MB), sector %d, bus %d-bit, "
               "max %d kHz, running %d kHz\n",
               info.name, info.manufacturer_id, info.is_mmc ? "MMC" : "SD", info.high_capacity ? " HC/XC" : "",
               (unsigned long long)info.capacity_bytes, (unsigned long long)(info.capacity_bytes >> 20),
               info.sector_size, info.bus_width, info.max_freq_khz, info.real_freq_khz);
    }
    uint64_t total, free_bytes;
    if (sdcard_space(&total, &free_bytes)) {
        printf("  FAT volume: %llu MB total, %llu MB free\n", (unsigned long long)(total >> 20),
               (unsigned long long)(free_bytes >> 20));
    }

    printf("  root folder (first 20 entries):\n");
    DIR *d = opendir(SDCARD_MOUNT_POINT);
    int n = 0;
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (n++ < 20) {
            printf("    %s%s\n", e->d_name, e->d_type == DT_DIR ? "/" : "");
        }
    }
    if (d) {
        closedir(d);
    }
    printf("  %d entries\n", n);

    char path[96];
    snprintf(path, sizeof(path), SDCARD_MOUNT_POINT "/ESP32EMU_BRINGUP_%08" PRIx32 ".TMP",
             (uint32_t)esp_timer_get_time());
    uint8_t *wbuf = heap_caps_malloc(SD_TEST_BYTES, MALLOC_CAP_SPIRAM);
    uint8_t *rbuf = heap_caps_malloc(SD_TEST_BYTES, MALLOC_CAP_SPIRAM);
    bool ok = false, created = false;
    if (wbuf && rbuf) {
        for (int i = 0; i < SD_TEST_BYTES; i++) {
            wbuf[i] = (uint8_t)(i * 31 + (i >> 8));
        }
        FILE *f = fopen(path, "wbx");       /* x: never touches an existing file */
        if (f == NULL) {
            printf("  cannot create %s (read-only card, write protect or full)\n", path);
        } else {
            created = true;
            size_t w = fwrite(wbuf, 1, SD_TEST_BYTES, f);
            int c = fclose(f);
            printf("  wrote %u of %d bytes to %s (close %d)\n", (unsigned)w, SD_TEST_BYTES, path, c);
            f = fopen(path, "rb");
            if (f != NULL) {
                size_t r = fread(rbuf, 1, SD_TEST_BYTES, f);
                fclose(f);
                ok = w == SD_TEST_BYTES && r == SD_TEST_BYTES && memcmp(wbuf, rbuf, SD_TEST_BYTES) == 0;
                printf("  read back %u bytes, %s\n", (unsigned)r, ok ? "identical" : "DIFFERENT");
            }
        }
    }
    if (created) {
        printf("  removing %s: %s\n", path, remove(path) == 0 ? "done" : "FAILED");
    }
    heap_caps_free(wbuf);
    heap_caps_free(rbuf);
    printf("SD: %s\n", ok ? "PASS (mount, list, write, read, compare, remove)" : "FAIL");
}

/* ---- Audio ---- */

static _Atomic bool s_tone;
static bool s_audio_stop_failed;
static uint32_t s_phase;

//#define AUDIO_HZ    22255       /* esp32mac3's MAC_AUDIO_HZ */
#define AUDIO_HZ    22050       /* esp32mac3's MAC_AUDIO_HZ */

static int tone_render(int16_t *dst, int frames)
{
    for (int i = 0; i < frames; i++) {
        int16_t v = 0;
        if (s_tone) {
            /* 440 Hz square-ish at 1/8 of full scale: a triangle keeps it gentle */
            uint32_t p = s_phase;
            int tri = (p < 0x80000000u) ? (int)(p >> 16) - 16384 : 16384 - (int)((p - 0x80000000u) >> 16);
            v = (int16_t)(tri / 4);
            s_phase += (uint32_t)(440.0 * 4294967296.0 / AUDIO_HZ);
        }
        dst[2 * i] = v;
        dst[2 * i + 1] = v;
    }
    return frames;
}

static void cmd_audio(void)
{
    printf("-- audio --\n");
    if (s_audio_stop_failed) {
        printf("AUDIO: FAIL (previous stop not confirmed; reboot required)\n");
        return;
    }

    speaker_load(30);

    /*
     * Use a moderate but clearly audible level.
     * The generated triangle itself is approximately 1/8 full scale.
     */
    speaker_set_muted(false);
    speaker_set_volume(60);

    s_phase = 0;
    s_tone = false;

    if (!speaker_start(AUDIO_HZ, tone_render)) {
        printf("AUDIO: FAIL (speaker_start failed)\n");
        return;
    }

    mem_snapshot("after speaker_start (I2S+ES8311)");

    printf("  playing 440 Hz for 1.5 s, volume 60 of 100,\n"
           "  16-bit dual mono at %d Hz through ES8311 and NS4150B\n",
           AUDIO_HZ);

    s_tone = true;

    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Stop generating the tone, then stop the audio subsystem. */
    s_tone = false;

    if (!speaker_stop()) {
        s_audio_stop_failed = true;
        printf("AUDIO: FAIL (speaker stop or stream fault; resources retained)\n");
        return;
    }

    printf("AUDIO: stop complete; missing frames: %u\n",
           (unsigned)speaker_missing_frames());
}

/* ---- Concurrent peripheral stress (single command owner) ---- */

#define STRESS_SD_INTERVAL_MS 100
#define STRESS_JOIN_MS 15000

typedef struct {
    atomic_bool stop, done, failed;
    atomic_uint blocks;
    uint8_t *wbuf, *rbuf;
} stress_sd_t;

/* Static lifetime: a timeout never leaves a worker with a dangling pointer. */
static stress_sd_t s_stress_sd;
static atomic_uint s_stress_frames;

static int stress_render(int16_t *dst, int frames)
{
    int n = tone_render(dst, frames);
    atomic_fetch_add(&s_stress_frames, (unsigned)n);
    return n;
}

static bool stress_sd_cycle(stress_sd_t *s, unsigned sequence)
{
    char path[96];
    snprintf(path, sizeof(path), SDCARD_MOUNT_POINT "/ESP32EMU_STRESS_%08" PRIx32 "_%08x.TMP",
             (uint32_t)esp_timer_get_time(), sequence);
    for (unsigned i = 0; i < SD_TEST_BYTES; ++i) {
        s->wbuf[i] = (uint8_t)(i * 31u + (i >> 8) + sequence * 17u + (sequence >> 8));
    }
    FILE *f = fopen(path, "wbx");
    if (!f) {
        printf("STRESS SD: cannot exclusively create %s\n", path);
        return false;
    }
    size_t written = fwrite(s->wbuf, 1, SD_TEST_BYTES, f);
    int write_close = fclose(f);
    bool ok = written == SD_TEST_BYTES && write_close == 0;
    if (ok) {
        f = fopen(path, "rb");
        if (!f) {
            ok = false;
        } else {
            size_t read = fread(s->rbuf, 1, SD_TEST_BYTES, f);
            bool read_error = ferror(f) != 0;
            int read_close = fclose(f);
            ok = read == SD_TEST_BYTES && !read_error && read_close == 0 &&
                 memcmp(s->wbuf, s->rbuf, SD_TEST_BYTES) == 0;
        }
    }
    /* Only delete the path this cycle created. No wildcard cleanup. */
    if (remove(path) != 0) {
        printf("STRESS SD: remove failed: %s\n", path);
        ok = false;
    }
    return ok;
}

static void stress_sd_worker(void *arg)
{
    stress_sd_t *s = arg;
    while (!atomic_load(&s->stop)) {
        unsigned n = atomic_load(&s->blocks);
        if (!stress_sd_cycle(s, n)) {
            atomic_store(&s->failed, true);
            break;
        }
        atomic_fetch_add(&s->blocks, 1);
        TickType_t delay = pdMS_TO_TICKS(STRESS_SD_INTERVAL_MS);
        vTaskDelay(delay ? delay : 1);
    }
    heap_caps_free(s->wbuf);
    heap_caps_free(s->rbuf);
    s->wbuf = NULL;
    s->rbuf = NULL;
    /* ACK is the last context access; the worker deletes itself. */
    atomic_store(&s->done, true);
    vTaskDelete(NULL);
}

static void stress_halt(const char *reason)
{
    s_tone = false;
    printf("STRESS: FAIL_UNCERTAIN (%s); no more commands or automatic reset\n", reason);
    fflush(stdout);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void cmd_stress(const char *arg)
{
    char *tail = NULL;
    long seconds = arg ? strtol(arg, &tail, 10) : 30;
    if ((arg && (tail == arg || *tail)) || seconds < 1 || seconds > 600) {
        printf("STRESS: expected duration 1..600 seconds\n");
        return;
    }
    if (s_audio_stop_failed) {
        printf("STRESS: FAIL (previous audio stop not confirmed)\n");
        return;
    }
    if (!ensure_touch()) {
        printf("STRESS: FAIL (LCD/touch unavailable)\n");
        return;
    }
    if (!sdcard_mount()) {
        if (sdcard_mount_state() != SDCARD_STATE_UNAVAILABLE) {
            stress_halt("SD mount ownership");
        }
        printf("STRESS: FAIL (SD unavailable)\n");
        return;
    }
    s_sd_ok = true;
    if (bsp_display_brightness_set(60) != ESP_OK) {
        printf("STRESS: FAIL (backlight)\n");
        return;
    }
    mem_snapshot("stress before buffers/audio");
    stress_sd_t *s = &s_stress_sd;
    atomic_store(&s->stop, false);
    atomic_store(&s->done, false);
    atomic_store(&s->failed, false);
    atomic_store(&s->blocks, 0);
    atomic_store(&s_stress_frames, 0);
    s->wbuf = heap_caps_malloc(SD_TEST_BYTES, MALLOC_CAP_SPIRAM);
    s->rbuf = heap_caps_malloc(SD_TEST_BYTES, MALLOC_CAP_SPIRAM);
    if (!s->wbuf || !s->rbuf) {
        heap_caps_free(s->wbuf);
        heap_caps_free(s->rbuf);
        s->wbuf = s->rbuf = NULL;
        printf("STRESS: FAIL (SD buffers)\n");
        return;
    }

    /* The menu task is the sole speaker control owner. No NVS writes. */
    speaker_load(30);
    speaker_set_muted(false);
    speaker_set_volume(30);
    s_phase = 0;
    s_tone = false;
    if (!speaker_start(AUDIO_HZ, stress_render)) {
        heap_caps_free(s->wbuf);
        heap_caps_free(s->rbuf);
        s->wbuf = s->rbuf = NULL;
        printf("STRESS: FAIL (speaker start)\n");
        return;
    }
    uint32_t missing_before = speaker_missing_frames();
    s_tone = true;
    if (xTaskCreatePinnedToCore(stress_sd_worker, "stress_sd", 8192, s, 5, NULL, 1) != pdPASS) {
        s_tone = false;
        heap_caps_free(s->wbuf);
        heap_caps_free(s->rbuf);
        s->wbuf = s->rbuf = NULL;
        if (!speaker_stop()) {
            s_audio_stop_failed = true;
            stress_halt("audio stop after SD task creation failure");
        }
        printf("STRESS: FAIL (SD task creation)\n");
        return;
    }

    printf("STRESS: %ld s, 440 Hz/30%%, full LCD flush, touch, SD 64 KiB cycles; q stops\n", seconds);
    uint32_t frames = 0, polls = 0, contacts = 0, releases = 0, bad_coords = 0, read_fail = 0;
    uint32_t last_frames = 0, last_polls = 0, last_blocks = 0;
    uint32_t audio_base = atomic_load(&s_stress_frames), last_audio = audio_base;
    uint32_t windows = 0, active_windows = 0;
    bool was_down = false, aborted = false;
    int64_t start = esp_timer_get_time();
    int64_t end = start + (int64_t)seconds * 1000000;
    int64_t report = start + 1000000;
    while (esp_timer_get_time() < end && !atomic_load(&s->failed)) {
        uint8_t key;
        if (uart_read_bytes(UART_NUM_0, &key, 1, 0) > 0 && (key == 'q' || key == 'Q')) {
            aborted = true;
            break;
        }
        /* Only this task writes the picture and calls LCD/touch. */
        int x = 0, y = 0;
        bool down = false;
        bool valid = touch_read(&x, &y, &down);
        polls++;
        if (!valid) {
            read_fail++;
        } else {
            if (down && !was_down) contacts++;
            if (!down && was_down) releases++;
            was_down = down;
            if (down && (x < 0 || x >= W || y < 0 || y >= H)) {
                bad_coords++;
                down = false;
            }
        }
        fill_rect(0, 0, W, H, RGB(0, 0, 45));
        for (int i = 0; i < W; i += 80) line_v(i, 1, GREY);
        for (int i = 0; i < H; i += 80) line_h(i, 1, GREY);
        fill_rect((int)((frames * 16u) % W), 100, 32, H - 200, CYAN);
        border(4, WHITE);
        corners(40);
        draw_text(60, 20, 4, "STRESS", WHITE);
        if (valid && down) fill_rect(x - 9, y - 9, 19, 19, MAGENTA);
        lcd_flush(0, H);
        frames++;

        int64_t now = esp_timer_get_time();
        if (now >= report) {
            unsigned blocks = atomic_load(&s->blocks);
            unsigned audio = atomic_load(&s_stress_frames);
            bool active = frames > last_frames && polls > last_polls &&
                          blocks > last_blocks && audio > last_audio;
            windows++;
            if (active) active_windows++;
            printf("STRESS t=%lld ms lcd=%u touch=%u sd=%u audio=%u active=%d\n",
                   (long long)((now - start) / 1000), (unsigned)(frames - last_frames),
                   (unsigned)(polls - last_polls), (unsigned)(blocks - last_blocks), (unsigned)(audio - last_audio), active);
            last_frames = frames;
            last_polls = polls;
            last_blocks = blocks;
            last_audio = audio;
            report = now + 1000000;
        }
        TickType_t delay = pdMS_TO_TICKS(20);
        vTaskDelay(delay ? delay : 1);
    }
    int64_t elapsed = esp_timer_get_time() - start;
    unsigned audio = atomic_load(&s_stress_frames) - audio_base;
    unsigned blocks_at_end = atomic_load(&s->blocks);
    atomic_store(&s->stop, true);
    s_tone = false;
    bool audio_ok = speaker_stop();
    if (!audio_ok) s_audio_stop_failed = true;
    int64_t join_end = esp_timer_get_time() + STRESS_JOIN_MS * 1000LL;
    while (!atomic_load(&s->done) && esp_timer_get_time() < join_end) {
        vTaskDelay(1);
    }
    if (!atomic_load(&s->done) || !audio_ok) {
        stress_halt(!audio_ok ? "speaker stop" : "SD worker ACK timeout");
    }
    lcd_strips_wait(0);
    /* Let FreeRTOS idle reclaim the two self-deleted task stacks. */
    vTaskDelay(pdMS_TO_TICKS(500));
    uint32_t missing = speaker_missing_frames() - missing_before;
    unsigned blocks = atomic_load(&s->blocks);
    printf("STRESS summary: ms=%lld lcd=%u polls=%u contacts=%u releases=%u invalid_xy=%u touch_fail=%u\n",
           (long long)(elapsed / 1000), (unsigned)frames, (unsigned)polls,
           (unsigned)contacts, (unsigned)releases, (unsigned)bad_coords, (unsigned)read_fail);
    printf("STRESS summary: sd_cycles=%u sd_during=%u written_and_verified=%llu audio_rendered_during=%u missing=%u windows=%u/%u\n",
           blocks, blocks_at_end, (unsigned long long)blocks * SD_TEST_BYTES,
           audio, (unsigned)missing, (unsigned)active_windows, (unsigned)windows);
    mem_snapshot("stress after ACKs");
    bool ok = !aborted && !atomic_load(&s->failed) && elapsed >= seconds * 1000000LL &&
              frames > 0 && blocks_at_end > 0 && windows > 0 && windows == active_windows &&
              audio >= (uint64_t)AUDIO_HZ * elapsed * 9 / 10000000 &&
              missing == 0 && bad_coords == 0 && read_fail == 0;
    if (aborted) {
        printf("STRESS: ABORTED (cooperative stop complete)\n");
    } else if (!ok) {
        printf("STRESS: FAIL (see counters)\n");
    } else if (contacts == 0 || releases == 0) {
        printf("STRESS: INCOMPLETE (no physical contact/release)\n");
    } else {
        printf("STRESS: PASS_COUNTERS (visual and audible checks still required)\n");
    }
}

/* ---- Boot report and menu ---- */

static void boot_report(void)
{
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    printf("\n==== Waveshare bring-up ====\n");
    printf("board config : %s (CONFIG_EMU_BOARD_WAVESHARE), panel %dx%d, picture %dx%d\n", BOARD_NAME,
           BOARD_PANEL_W, BOARD_PANEL_H, W, H);
    printf("chip         : ESP32-P4 rev v%d.%d, %d cores\n", ci.revision / 100, ci.revision % 100, ci.cores);
    printf("ESP-IDF      : %s\n", esp_get_idf_version());
    printf("BSP          : waveshare/esp32_p4_platform %s (from dependencies.lock.waveshare)\n", BSP_PINNED_VERSION);
    printf("flash        : %u MB\n", (unsigned)(flash >> 20));
    printf("PSRAM        : %u MB at boot, %u bytes free in the heap\n", (unsigned)(esp_psram_get_size() >> 20),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    printf("peripherals  : none initialised yet; each test starts what it needs\n");
    mem_snapshot("boot");
    printf("commands     : display [0-5]  backlight N  touch [s]  sd  audio  memory  all  stress [s]  help\n");
}

static void run_all(void)
{
    cmd_sd();
    cmd_display(-1);
    cmd_touch(15);
    cmd_audio();
    cmd_memory();
    printf("==== all: display, touch and audio need your eyes, finger and ears ====\n");
}

static void handle(char *line)
{
    char *cmd = strtok(line, " \t");
    char *arg = strtok(NULL, " \t");
    if (cmd == NULL) {
        return;
    }
    if (!strcmp(cmd, "display")) {
        cmd_display(arg ? atoi(arg) % PAT_COUNT : -1);
    } else if (!strcmp(cmd, "backlight") && arg) {
        cmd_backlight(atoi(arg));
    } else if (!strcmp(cmd, "touch")) {
        cmd_touch(arg ? atoi(arg) : 30);
    } else if (!strcmp(cmd, "sd")) {
        cmd_sd();
    } else if (!strcmp(cmd, "audio")) {
        cmd_audio();
    } else if (!strcmp(cmd, "memory")) {
        cmd_memory();
    } else if (!strcmp(cmd, "stress")) {
        cmd_stress(arg);
    } else if (!strcmp(cmd, "all")) {
        run_all();
    } else {
        boot_report();
    }
}

void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s; NVS preserved",
                 esp_err_to_name(e));
        return;
    }

    e = uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "UART0 driver install failed: %s",
                 esp_err_to_name(e));
        return;
    }
    boot_report();

    char line[64];
    int n = 0;
    printf("> ");
    fflush(stdout);
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, pdMS_TO_TICKS(100)) <= 0) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            line[n] = 0;
            printf("\n");
            n = 0;
            handle(line);
            printf("> ");
            fflush(stdout);
        } else if ((c == 8 || c == 127) && n > 0) {
            n--;
            printf("\b \b");
            fflush(stdout);
        } else if (c >= 32 && n < (int)sizeof(line) - 1) {
            line[n++] = (char)c;
            putchar(c);
            fflush(stdout);
        }
    }
}
