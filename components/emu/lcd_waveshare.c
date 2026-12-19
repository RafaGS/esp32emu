/*
 * Waveshare ESP32-P4 MIPI-DSI display: JD9365, 800x1280 portrait,
 * with its framebuffer in PSRAM. The runtime draws a 1280x800
 * landscape picture; lcd_flush() has the PPA turn the changed
 * rows by 90 degrees into the panel's framebuffer.
 * The presenter's rows go there straight from internal RAM
 * (lcd_put_strip()), past the landscape copy, the PPA turning a strip while
 * the presenter makes the next.
 */
#include <string.h>
#include "bsp/esp32_p4_platform.h"
#include "bsp/display.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "emu/board.h"
#include "emu/lcd.h"

_Static_assert(BOARD_LCD_H_RES == BOARD_PANEL_H,
               "Invalid landscape width");
_Static_assert(BOARD_LCD_V_RES == BOARD_PANEL_W,
               "Invalid landscape height");
_Static_assert(BOARD_LCD_V_RES % LCD_STRIP_ROWS == 0,
               "Invalid strip row alignment");
_Static_assert(BOARD_LCD_H_RES % LCD_STRIP_COLS == 0,
               "Invalid strip column alignment");

static const char *TAG = "lcd";

static uint16_t *s_picture;         /* landscape, what the runtime draws */
static uint16_t *s_panel_fb;        /* portrait, what the panel shows */
static ppa_client_handle_t s_ppa;   /* lcd_flush()'s, blocking */
static ppa_client_handle_t s_strips;    /* lcd_put_strip()'s, not blocking */
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_turned;  /* a strip done (given by the PPA's interrupt) */
static int s_queued;                /* strips given to the PPA, not yet counted back (s_lock) */

/* A block of a landscape picture (pic_w x pic_h, the block w x n from
 * (in_x, in_y)) onto the panel at (x, y) of the landscape picture: a quarter
 * turn counter-clockwise, (x, y) -> (y, 1279 - x)
 */
static esp_err_t turn(ppa_client_handle_t client, const uint16_t *in, int pic_w, int pic_h,
                      int in_x, int in_y, int w, int n, int x, int y)
{
    const ppa_srm_oper_config_t op = {
        .in = {
            .buffer = in,
            .pic_w = pic_w,
            .pic_h = pic_h,
            .block_w = w,
            .block_h = n,
            .block_offset_x = in_x,
            .block_offset_y = in_y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = s_panel_fb,
            .buffer_size = BOARD_PANEL_W * BOARD_PANEL_H * sizeof(uint16_t),
            .pic_w = BOARD_PANEL_W,
            .pic_h = BOARD_PANEL_H,
            .block_offset_x = y,
            .block_offset_y = BOARD_LCD_H_RES - x - w,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_90,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = client == s_strips ? PPA_TRANS_MODE_NON_BLOCKING : PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(client, &op);
}

/* Landscape rows y0 .. y1 - 1 become panel columns y0 .. y1 - 1 */
static esp_err_t rotate(int y0, int y1)
{
    return turn(s_ppa, s_picture, BOARD_LCD_H_RES, BOARD_LCD_V_RES, 0, y0, BOARD_LCD_H_RES,
                y1 - y0, 0, y0);
}

/* (the PPA's interrupt) */
static bool strip_turned(ppa_client_handle_t client, ppa_event_data_t *event, void *arg)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_turned, &woken);
    return woken == pdTRUE;
}

/* Until at most n strips are left to turn (s_lock held). A turn not done
 * in 500 ms is counted as done: a lost interrupt mustn't stop the picture
 */
static void strips_left(int n)
{
    while (s_queued > n) {
        if (xSemaphoreTake(s_turned, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGW(TAG, "PPA strip not done in 500 ms");
        }
        s_queued--;
    }
}

void lcd_strips_wait(int n)
{
    if (s_strips == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strips_left(n);
    xSemaphoreGive(s_lock);
}

void lcd_flush(int y0, int y1)
{
    if (s_ppa == NULL) {
        return;
    }
    y0 = y0 < 0 ? 0 : y0;
    y1 = y1 > BOARD_LCD_V_RES ? BOARD_LCD_V_RES : y1;
    if (y0 >= y1) {
        return;
    }
    /* IDF 5.5's SRM workaround checks the unrotated dimensions (DIG-734).
     * With our 1280-wide RGB565 source, eight-row strips keep the rotated
     * DMA tail above the FIFO threshold for either macroblock size.
     * Expand both ends together: source rows and destination columns
     * retain their coordinates, including the neighboring rows. */
    y0 &= ~7;
    y1 = (y1 + 7) & ~7;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = rotate(y0, y1);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PPA rotate failed: %s", esp_err_to_name(err));
    }
}

/* (The rotated block's last macroblocks are what DIG-734 is about: its
 * width (n) and height (w) as lcd.h asks keep them above the FIFO's
 * threshold, as lcd_flush()'s eight rows by 1280 do.) Queued behind the
 * strips before it (the PPA's engine takes its clients' turns in order)
 */
void lcd_put_strip(const uint16_t *pixels, int x, int w, int y, int n)
{
    if (s_strips == NULL || w <= 0 || n <= 0) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strips_left(LCD_STRIP_BUFFERS - 1);     /* (the client's room: one turn each) */
    esp_err_t err = turn(s_strips, pixels, w, n, 0, 0, w, n, x, y);
    s_queued += err == ESP_OK;
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PPA strip failed: %s", esp_err_to_name(err));
    }
}

/* The panel's own pixels, turned back (each landscape row a panel column):
 * the strips turned, then the cache forgets the framebuffer, the PPA wrote it
 */
void lcd_read(int y, int n, uint16_t *dst)
{
    if (s_ppa == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strips_left(0);
    esp_cache_msync(s_panel_fb, BOARD_PANEL_W * BOARD_PANEL_H * sizeof(uint16_t),
                    ESP_CACHE_MSYNC_FLAG_DIR_M2C);
    for (int py = 0; py < BOARD_PANEL_H; py++) {
        const uint16_t *p = s_panel_fb + py * BOARD_PANEL_W + y;
        uint16_t *d = dst + (BOARD_LCD_H_RES - 1 - py);
        for (int r = 0; r < n; r++) {
            d[r * BOARD_LCD_H_RES] = p[r];
        }
    }
    xSemaphoreGive(s_lock);
}

/* The corners land where the orientation above says */
static bool rotation_works(void)
{
    const uint16_t red = 0xF800, green = 0x07E0, blue = 0x001F;
    s_picture[0] = red;                                         /* top left */
    s_picture[BOARD_LCD_H_RES - 1] = green;                     /* top right */
    s_picture[(BOARD_LCD_V_RES - 1) * BOARD_LCD_H_RES] = blue;  /* bottom left */
    bool ok = rotate(0, BOARD_LCD_V_RES) == ESP_OK &&
              s_panel_fb[(BOARD_PANEL_H - 1) * BOARD_PANEL_W] == red &&
              s_panel_fb[0] == green &&
              s_panel_fb[(BOARD_PANEL_H - 1) * BOARD_PANEL_W + BOARD_PANEL_W - 1] == blue;
    memset(s_picture, 0, BOARD_LCD_H_RES * BOARD_LCD_V_RES * sizeof(uint16_t));
    rotate(0, BOARD_LCD_V_RES);
    return ok;
}

uint16_t *lcd_init(void)
{
    esp_lcd_panel_handle_t panel;
    esp_lcd_panel_io_handle_t io;
    void *fb = NULL;
    esp_err_t err = bsp_display_new(NULL, &panel, &io);
    if (err == ESP_OK) {
        err = esp_lcd_panel_disp_on_off(panel, true);
    }
    if (err == ESP_OK) {
        err = esp_lcd_dpi_panel_get_frame_buffer(panel, 1, &fb);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "MIPI-DSI panel failed: %s", esp_err_to_name(err));
        return NULL;
    }
    s_panel_fb = fb;

    size_t bytes = BOARD_LCD_H_RES * BOARD_LCD_V_RES * sizeof(uint16_t);
    s_picture = heap_caps_aligned_calloc(128, 1, bytes, MALLOC_CAP_SPIRAM);
    s_lock = xSemaphoreCreateMutex();
    s_turned = xSemaphoreCreateCounting(LCD_STRIP_BUFFERS, 0);
    const ppa_client_config_t ppa = { .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1 };
    const ppa_client_config_t strips = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = LCD_STRIP_BUFFERS,
    };
    const ppa_event_callbacks_t done = { .on_trans_done = strip_turned };
    if (s_picture == NULL || s_lock == NULL || s_turned == NULL || ppa_register_client(&ppa, &s_ppa) != ESP_OK ||
        ppa_register_client(&strips, &s_strips) != ESP_OK ||
        ppa_client_register_event_callbacks(s_strips, &done) != ESP_OK) {
        ESP_LOGE(TAG, "no picture buffer or PPA");
        return NULL;
    }
    if (!rotation_works()) {
        ESP_LOGW(TAG, "PPA rotation is not the expected one: the picture will be turned");
    }

    esp_err_t light = bsp_display_brightness_set(BOARD_LCD_BRIGHTNESS);
    if (light != ESP_OK) {
        ESP_LOGW(TAG, "backlight: %s", esp_err_to_name(light));
    }
    ESP_LOGI(TAG, "MIPI-DSI panel %dx%d ready, shown as %dx%d", BOARD_PANEL_W, BOARD_PANEL_H,
             BOARD_LCD_H_RES, BOARD_LCD_V_RES);
    return s_picture;
}

uint32_t lcd_resyncs(void)
{
    /* Legacy RGB bounce-buffer metric: not applicable to DSI.
     * Zero does not certify that the display is fault-free.
     */
    return 0;
}
