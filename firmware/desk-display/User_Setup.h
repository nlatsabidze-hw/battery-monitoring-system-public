// =====================================================================
//  TFT_eSPI  User_Setup.h
//  Board: Hosyond / LCDWIKI E32R40T — ESP32-WROOM-32E + 4.0" ST7796S 480x320
//
//  HOW TO USE:
//   Replace the file  Arduino/libraries/TFT_eSPI/User_Setup.h  with this one
//   (back up the original first). Then compile your sketch normally.
//   (Pins verified from the LCDWIKI E32R40T hardware docs.)
// =====================================================================

#define USER_SETUP_INFO "Hosyond_4in_ESP32_ST7796"

#define ST7796_DRIVER

#define TFT_WIDTH  320
#define TFT_HEIGHT 480

// ---- ESP32 pins (display + touch share the SPI bus) ----
#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST  -1     // RST is tied to the board EN/reset line
#define TFT_BL   27     // backlight control
#define TFT_BACKLIGHT_ON HIGH

#define TOUCH_CS 33     // XPT2046 resistive touch (unused by the app, but harmless)

// ---- fonts (built-ins + GFX free-font support for our custom fonts) ----
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

// ---- SPI speeds ----
#define SPI_FREQUENCY       40000000
#define SPI_READ_FREQUENCY  20000000
#define SPI_TOUCH_FREQUENCY  2000000   // lowered from 2.5MHz: steadier XPT2046 reads, fewer misses
