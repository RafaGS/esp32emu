/*
 * Waveshare ESP32-P4-WIFI6-DEV-KIT with the 10.1-DSI-TOUCH-A panel.
 * The Waveshare ESP32-P4 platform BSP owns the board-specific pin mapping.
 */
#pragma once

#define BOARD_NAME              "Waveshare ESP32-P4-WIFI6-DEV-KIT"
#define BOARD_SHORT_NAME        "Waveshare"
#define BOARD_HAS_BATTERY       0

/* The panel is 800x1280 portrait. The runtime presents a 1280x800
 * landscape image and the PPA rotates it to the panel.
 */
#define BOARD_LCD_H_RES         1280
#define BOARD_LCD_V_RES         800
#define BOARD_PANEL_W           800
#define BOARD_PANEL_H           1280
#define BOARD_LCD_BRIGHTNESS    80      /* % */

#define BOARD_SPEAKER_TAKES_USB 0
