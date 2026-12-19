/*
 * Waveshare GT911 touch panel, initialized by the board BSP.
 * Portrait panel coordinates are rotated into the runtime's
 * landscape picture (BOARD_LCD_H_RES x BOARD_LCD_V_RES).
 */
#include "esp_log.h"
#include "esp_timer.h"
#include "emu/board.h"
#include "emu/touch.h"

static const char *TAG = "touch";

#include "bsp/esp32_p4_platform.h"
#include "bsp/touch.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_panel_io.h"

static esp_lcd_touch_handle_t s_tp;

bool touch_init(void)
{
    const bsp_display_cfg_t cfg = { 0 };
    if (bsp_touch_new(&cfg, &s_tp) != ESP_OK) {
        ESP_LOGW(TAG, "no touch panel");
        s_tp = NULL;
        return false;
    }
    return true;
}

bool touch_controller_id(char id[5])
{
    uint8_t b[4];

    if (id == NULL) {
        return false;
    }

    id[0] = '\0';

    if (s_tp == NULL || s_tp->io == NULL ||
        esp_lcd_panel_io_rx_param(
            s_tp->io, 0x8140, b, sizeof(b)) != ESP_OK) {
        return false;
    }

    /* Goodix product ID: up to four ASCII characters. */
    for (int i = 0; i < 4; i++) {
        if (b[i] == 0) {
            id[i] = '\0';
            return true;
        }

        id[i] = (b[i] >= 0x20 && b[i] < 0x7f)
              ? (char)b[i] : '?';
    }

    id[4] = '\0';
    return true;
}

static bool hw_read(int *x, int *y, bool *pressed)
{
    if (s_tp == NULL) {
        return false;
    }
    *pressed = false;
    if (esp_lcd_touch_read_data(s_tp) != ESP_OK) {
        return true;
    }
    esp_lcd_touch_point_data_t p[1];
    uint8_t n = 0;
    if (esp_lcd_touch_get_data(s_tp, p, &n, 1) == ESP_OK && n > 0) {
        /* Inverse of the LCD PPA rotation:
         * panel (px, py) -> picture (1279 - py, px).
         */
        int px = p[0].x, py = p[0].y;
        *x = BOARD_LCD_H_RES - 1 - (py < BOARD_PANEL_H ? py : BOARD_PANEL_H - 1);
        *y = px < BOARD_PANEL_W ? px : BOARD_PANEL_W - 1;
        *pressed = true;
    }
    return true;
}

static volatile int64_t s_inject_from, s_inject_until;
static volatile int s_inject_x, s_inject_y, s_inject_x2, s_inject_y2;

void touch_inject_drag(int x, int y, int x2, int y2, int ms)
{
    s_inject_x = x;
    s_inject_y = y;
    s_inject_x2 = x2;
    s_inject_y2 = y2;
    s_inject_from = esp_timer_get_time();
    s_inject_until = s_inject_from + ms * 1000LL;
}

void touch_inject(int x, int y, int ms)
{
    touch_inject_drag(x, y, x, y, ms);
}

bool touch_read(int *x, int *y, bool *pressed)
{
    int64_t now = esp_timer_get_time();
    if (now < s_inject_until) {
        int64_t moving = (s_inject_until - s_inject_from) * 3 / 4;
        int64_t done = now - s_inject_from;
        done = done < moving ? done : moving;
        *x = s_inject_x + (int)(moving > 0 ? (s_inject_x2 - s_inject_x) * done / moving : 0);
        *y = s_inject_y + (int)(moving > 0 ? (s_inject_y2 - s_inject_y) * done / moving : 0);
        *pressed = true;
        return true;
    }
    return hw_read(x, y, pressed);
}
