#pragma once

#include <stdint.h>
#include "sdkconfig.h"

/* Bring up the panel and backlight. Returns the RGB565 picture
 * (BOARD_LCD_H_RES x BOARD_LCD_V_RES, PSRAM) or NULL on failure.
 * Waveshare: a landscape picture that lcd_flush() rotates into
 * the portrait DSI framebuffer.
 */
uint16_t *lcd_init(void);

/* Rows y0 .. y1 - 1 of the picture changed */
#if CONFIG_IDF_TARGET_ESP32P4
void lcd_flush(int y0, int y1);
#else
static inline void lcd_flush(int y0, int y1)
{
}
#endif

/* Rows straight onto the DSI panel, past the landscape copy (the
 * presenter's: a row written there, read back and turned cost about four
 * times the PSRAM traffic). n rows of w pixels, w apart, in internal RAM, at
 * (x, y) of the picture; x and w multiples of LCD_STRIP_COLS, y and n of
 * LCD_STRIP_ROWS (the PPA's tail, DIG-734). The copy keeps what it had: an
 * lcd_flush() of those rows puts that back.
 *
 * The PPA turns a strip after lcd_put_strip() returns, while the caller
 * makes the next one: its memory must stay as it is until
 * lcd_strips_wait() says the PPA is done with it. lcd_strips_wait(n)
 * returns once at most n strips are still queued or being turned; they're
 * turned in the order given, so with LCD_STRIP_BUFFERS strips taken in
 * turn, lcd_strips_wait(LCD_STRIP_BUFFERS - 1) frees the next.
 */
#if CONFIG_IDF_TARGET_ESP32P4
#define LCD_STRIPS          1
#define LCD_STRIP_ROWS      8
#define LCD_STRIP_COLS      32
#define LCD_STRIP_BUFFERS   2
void lcd_put_strip(const uint16_t *pixels, int x, int w, int y, int n);
void lcd_strips_wait(int n);
#else
#define LCD_STRIPS          0
#define LCD_STRIP_ROWS      8
#define LCD_STRIP_COLS      32
#define LCD_STRIP_BUFFERS   1
static inline void lcd_put_strip(const uint16_t *pixels, int x, int w, int y, int n)
{
}
static inline void lcd_strips_wait(int n)
{
}
#endif

/* Rows y .. y + n - 1 of what the panel shows, BOARD_LCD_H_RES pixels each,
 * landscape (the console's `lcd`)
 */
void lcd_read(int y, int n, uint16_t *dst);

/* Legacy RGB bounce-buffer resynchronization metric.
 * Not applicable to the Waveshare DSI backend: returns zero.
 * This is not a general display error counter.
 */
uint32_t lcd_resyncs(void);
