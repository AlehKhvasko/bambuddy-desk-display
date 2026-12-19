// SPDX-License-Identifier: AGPL-3.0-or-later
// Board definition for a separate 2.8" ILI9341 SPI module with XPT2046 resistive touch
// (sold as TPM40-2.8 / "2.8 inch SPI TFT 240x320"), wired to an ESP32-S3-DevKitC-1 N16R8.
// Included from board.h when BOARD_TPM40 is defined (platformio env `tpm40`).

#pragma once

// Pin choice on the N16R8 DevKitC: GPIO 26-32 are flash, 35-37 are the octal PSRAM,
// 19/20 are USB, 0/3/45/46 are strapping pins. All pins below avoid them.
// Display and touch share one SPI bus (SCK/MOSI/MISO); each has its own CS.
#define PIN_LCD_SCLK 12  // module SCK   + T_CLK
#define PIN_LCD_MOSI 11  // module SDI(MOSI) + T_DIN
#define PIN_LCD_MISO 13  // module SDO(MISO) + T_DO
#define PIN_LCD_CS   10  // module CS
#define PIN_LCD_DC    9  // module DC (RS)
#define PIN_LCD_RST   8  // module RESET (the ES3C28P ties it to EN; this module has a pin)
#define PIN_LCD_BL    7  // module LED (backlight, PWM dimming)
#define PIN_TOUCH_CS 14  // module T_CS
#define PIN_TOUCH_INT 21 // module T_IRQ (low while pressed)

#define SCREEN_W 320  // landscape
#define SCREEN_H 240

#ifndef DISPLAY_ROTATION
#define DISPLAY_ROTATION 1
#endif

// Touch calibration. Resistive panels differ from unit to unit, so these are starting values
// only. Build with -DTOUCH_CALIBRATE: every touch then prints its raw values on the serial
// monitor. Tap the four screen corners and put the lowest/highest values here.
// TOUCH_SWAP_XY: 1 when raw X moves the point up/down on the landscape screen.
#ifndef TOUCH_RAW_X_MIN
#define TOUCH_RAW_X_MIN 300
#define TOUCH_RAW_X_MAX 3800
#define TOUCH_RAW_Y_MIN 300
#define TOUCH_RAW_Y_MAX 3800
#define TOUCH_SWAP_XY   1
#define TOUCH_INVERT_X  0
#define TOUCH_INVERT_Y  1
#endif

static inline int touch_clamp(float v, int hi) { return v < 0 ? 0 : (v > hi ? hi : (int)(v + 0.5f)); }

static inline void touch_raw_to_screen(int raw_x, int raw_y, int &x, int &y) {
#ifdef TOUCH_CALIBRATE
    Serial.printf("touch raw x=%d y=%d\n", raw_x, raw_y);
#endif
#if TOUCH_SWAP_XY
    int a = raw_y, b = raw_x;  // a -> screen x, b -> screen y
    const float a_min = TOUCH_RAW_Y_MIN, a_max = TOUCH_RAW_Y_MAX;
    const float b_min = TOUCH_RAW_X_MIN, b_max = TOUCH_RAW_X_MAX;
#else
    int a = raw_x, b = raw_y;
    const float a_min = TOUCH_RAW_X_MIN, a_max = TOUCH_RAW_X_MAX;
    const float b_min = TOUCH_RAW_Y_MIN, b_max = TOUCH_RAW_Y_MAX;
#endif
    float fx = (a - a_min) * (SCREEN_W - 1) / (a_max - a_min);
    float fy = (b - b_min) * (SCREEN_H - 1) / (b_max - b_min);
    if (TOUCH_INVERT_X) fx = (SCREEN_W - 1) - fx;
    if (TOUCH_INVERT_Y) fy = (SCREEN_H - 1) - fy;
    x = touch_clamp(fx, SCREEN_W - 1);
    y = touch_clamp(fy, SCREEN_H - 1);
}

class LGFX : public lgfx::LGFX_Device {
    lgfx::Panel_ILI9341 _panel;
    lgfx::Bus_SPI _bus;
    lgfx::Light_PWM _light;
    lgfx::Touch_XPT2046 _touch;

public:
    LGFX() {
        {
            auto c = _bus.config();
            c.spi_host = SPI2_HOST;
            c.spi_mode = 0;
            // Jumper wires add capacitance: 27 MHz is safe on loose wiring. Raise to 40 MHz
            // only when the picture is clean.
            c.freq_write = 27000000;
            c.freq_read = 16000000;
            c.spi_3wire = false;
            c.use_lock = true;
            c.dma_channel = SPI_DMA_CH_AUTO;
            c.pin_sclk = PIN_LCD_SCLK;
            c.pin_mosi = PIN_LCD_MOSI;
            c.pin_miso = PIN_LCD_MISO;
            c.pin_dc = PIN_LCD_DC;
            _bus.config(c);
            _panel.setBus(&_bus);
        }
        {
            auto c = _panel.config();
            c.pin_cs = PIN_LCD_CS;
            c.pin_rst = PIN_LCD_RST;
            c.pin_busy = -1;
            c.panel_width = 240;
            c.panel_height = 320;
            c.offset_rotation = 0;
            c.readable = true;
            // Most of these modules are TN panels: no inversion. If all colours look
            // negative, set invert = true (IPS variant).
            c.invert = false;
            c.rgb_order = false;  // BGR, the ILI9341 default; swap if red and blue are swapped
            c.dlen_16bit = false;
            c.bus_shared = true;  // touch controller is on the same SPI bus
            _panel.config(c);
        }
        {
            auto c = _light.config();
            c.pin_bl = PIN_LCD_BL;
            c.invert = false;
            c.freq = 44100;
            c.pwm_channel = 7;
            _light.config(c);
            _panel.setLight(&_light);
        }
        {
            auto c = _touch.config();
            c.x_min = 0;  // raw values are mapped by touch_raw_to_screen()
            c.x_max = 4095;
            c.y_min = 0;
            c.y_max = 4095;
            c.pin_int = PIN_TOUCH_INT;
            c.bus_shared = true;
            c.offset_rotation = 0;
            c.spi_host = SPI2_HOST;
            c.freq = 1000000;  // XPT2046 is slow: max ~2.5 MHz
            c.pin_sclk = PIN_LCD_SCLK;
            c.pin_mosi = PIN_LCD_MOSI;
            c.pin_miso = PIN_LCD_MISO;
            c.pin_cs = PIN_TOUCH_CS;
            _touch.config(c);
            _panel.setTouch(&_touch);
        }
        setPanel(&_panel);
    }
};
