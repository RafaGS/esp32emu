/*
 * Waveshare GT911 touch panel, initialized by the board BSP.
 * Portrait panel coordinates are rotated into the runtime's
 * landscape picture (BOARD_LCD_H_RES x BOARD_LCD_V_RES).
 */
#include "sdkconfig.h"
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

#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
#include "touch_gt911_trial.h"
#include "bsp/display.h"
#include "esp_lcd_touch_gt911.h"
#include "driver/i2c_master.h"
/* The audited board has no touch RESET/INT GPIO. Do not silently use this
 * board-specific initialization on hardware with reset/address sequencing. */
_Static_assert(BSP_LCD_TOUCH_RST==GPIO_NUM_NC && BSP_LCD_TOUCH_INT==GPIO_NUM_NC,
               "strict GT911 trial requires no reset/interrupt GPIO");
static bool s_trial_init_attempted;
_Static_assert(BOARD_PANEL_W>0 && BOARD_PANEL_W<=UINT16_MAX &&
               BOARD_PANEL_H>0 && BOARD_PANEL_H<=UINT16_MAX,"raw panel dimensions");
_Static_assert(BOARD_LCD_H_RES==BOARD_PANEL_H && BOARD_LCD_V_RES==BOARD_PANEL_W,
               "Waveshare rotation geometry");
/* Finite timeout for each panel I/O transaction. It is not a hard aggregate
 * execution deadline; driver recovery and multiple waits can exceed it. */
static bool trial_touch_new(void)
{
    if(s_trial_init_attempted)return false;
    s_trial_init_attempted=true;
    if(bsp_i2c_init()!=ESP_OK)return false;
    i2c_master_bus_handle_t bus=bsp_i2c_get_handle();
    if(!bus)return false;
    esp_lcd_panel_io_i2c_config_t io_cfg=ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    if(i2c_master_probe(bus,ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS,
                       TOUCH_GT911_TRIAL_TRANSACTION_MS)!=ESP_OK){
        if(i2c_master_probe(bus,ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP,
                           TOUCH_GT911_TRIAL_TRANSACTION_MS)!=ESP_OK)return false;
        io_cfg.dev_addr=ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
    }
    io_cfg.scl_speed_hz=CONFIG_BSP_I2C_CLK_SPEED_HZ;
    io_cfg.transaction_timeout_ms=TOUCH_GT911_TRIAL_TRANSACTION_MS;
    esp_lcd_panel_io_handle_t io=NULL;
    if(esp_lcd_new_panel_io_i2c_v2(bus,&io_cfg,&io)!=ESP_OK||!io)return false;
    const esp_lcd_touch_config_t cfg={
        .x_max=BSP_LCD_H_RES,.y_max=BSP_LCD_V_RES,
        .rst_gpio_num=BSP_LCD_TOUCH_RST,.int_gpio_num=BSP_LCD_TOUCH_INT,
        .levels={.reset=0,.interrupt=0}
    };
    if(esp_lcd_touch_new_i2c_gt911(io,&cfg,&s_tp)!=ESP_OK||!s_tp){
        /* Vendor constructor frees its own touch object on error.
         * Panel IO deletion can take the shared bus lock without a timeout.
         * Retain this one unpublished IO until reboot; never retry or use it.
         * Keep unrelated USB startup available even if touch init failed. */
        s_tp=NULL;
        ESP_LOGW(TAG,"strict GT911 init failed; panel IO retained until reboot");
        return false;
    }
    return true;
}
static touch_gt911_strict_t s_trial;
static bool s_trial_prepared;
static bool trial_read(void *ctx,uint16_t reg,uint8_t *p,size_t n)
{
    return esp_lcd_panel_io_rx_param((esp_lcd_panel_io_handle_t)ctx,reg,p,n)==ESP_OK;
}
static bool trial_write(void *ctx,uint16_t reg,const uint8_t *p,size_t n)
{
    return esp_lcd_panel_io_tx_param((esp_lcd_panel_io_handle_t)ctx,reg,p,n)==ESP_OK;
}
bool touch_gt911_trial_prepare(void)
{
    if(s_trial_prepared)return false;
    if(!s_tp||!s_tp->io||s_tp->config.flags.swap_xy||
       s_tp->config.flags.mirror_x||s_tp->config.flags.mirror_y)return false;
    s_trial=(touch_gt911_strict_t){.ctx=s_tp->io,.read=trial_read,.write=trial_write,
        .width=BOARD_PANEL_W,.height=BOARD_PANEL_H};
    s_trial_prepared=true;
    return true;
}
touch_sample_t touch_gt911_trial_poll(void)
{
    if(!s_trial_prepared)return (touch_sample_t){.kind=TOUCH_SAMPLE_FAULT};
    touch_sample_t s=touch_gt911_strict_poll(&s_trial);
    if(s.kind==TOUCH_SAMPLE_DOWN){
        uint16_t x=s.x;
        s.x=(uint16_t)(BOARD_LCD_H_RES-1-s.y);
        s.y=x;
    }
    return s;
}
#endif

bool touch_init(void)
{
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
    return trial_touch_new();
#else
    const bsp_display_cfg_t cfg = { 0 };
    if (bsp_touch_new(&cfg, &s_tp) != ESP_OK) {
        ESP_LOGW(TAG, "no touch panel");
        s_tp = NULL;
        return false;
    }
    return true;
#endif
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
#if CONFIG_EMU_HID_GUEST_TOUCH_TRIAL
    /* Strict supervisor has exclusive report ownership. No legacy cache
     * or console injection can supply samples to this trial. */
    *pressed=false;
    return false;
#endif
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
