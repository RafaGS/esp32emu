#pragma once

#include <stdbool.h>

/* Initialize the Waveshare GT911 through the BSP.
 * Call after lcd_init().
 */
bool touch_init(void);

/* Read the Goodix product ID through the initialized controller.
 * id must point to a buffer of at least five bytes.
 * Returns false if the controller is unavailable or the read fails.
 */
bool touch_controller_id(char id[5]);

/* First touch point in picture pixels (BOARD_LCD_H_RES x BOARD_LCD_V_RES);
 * false if no touch panel
 */
bool touch_read(int *x, int *y, bool *pressed);

/* Pretend a finger is at (x, y) for `ms` (console 't': remote testing) */
void touch_inject(int x, int y, int ms);

/* ... or drags from (x, y) to (x2, y2): there in the first 3/4 of `ms`, still
 * for the rest (so it doesn't fling)
 */
void touch_inject_drag(int x, int y, int x2, int y2, int ms);
