// SPDX-License-Identifier: AGPL-3.0-or-later
// Board definition for a separate 2.8" ILI9341 SPI module with XPT2046 resistive touch
// (sold as TPM40-2.8 / "2.8 inch SPI TFT 240x320 V1.2"), wired to an ESP32-S3-DevKitC-1 N16R8.
// Included from board.h when BOARD_TPM40 is defined (platformio env `tpm40`).

#pragma once

// Pin choice on the N16R8 DevKitC: GPIO 26-32 are flash, 35-37 are the octal PSRAM,
// 19/20 are USB, 0/3/45/46 are strapping pins. All pins below avoid them.

// Display: hardware SPI. The module's SDO (MISO) pin stays unconnected: it does not release
// the line, and the display is never read.
#define PIN_LCD_SCLK 12  // module SCK
#define PIN_LCD_MOSI 11  // module SDI (MOSI)
#define PIN_LCD_CS   10  // module CS
#define PIN_LCD_DC    9  // module DC (RS)
#define PIN_LCD_RST   8  // module RESET
#define PIN_LCD_BL    7  // module LED (backlight, PWM dimming)

// Touch: own wires, read by bit-banging. On the shared SPI bus with jumper wires the
// XPT2046 reads failed (y = 0, missing samples); slow bit-banged reads were clean.
#define PIN_TOUCH_CLK   4  // module T_CLK
#define PIN_TOUCH_DIN   5  // module T_DIN
#define PIN_TOUCH_DOUT  6  // module T_DO
#define PIN_TOUCH_CS   14  // module T_CS
#define PIN_TOUCH_INT  21  // module T_IRQ (low while pressed)

#define SCREEN_W 320  // landscape
#define SCREEN_H 240

#ifndef DISPLAY_ROTATION
#define DISPLAY_ROTATION 1
#endif

// Touch calibration: raw XPT2046 values at the screen edges. The on-screen calibration
// (env `tpm40-cal`) measures them and saves them in NVS (Preferences namespace "touch2").
#include <Preferences.h>
#include <algorithm>
// z1 below this is noise. Light finger taps measured 100-250 (2026-12-19), so the
// limit is low; broken readings are rejected by their edge values instead (see below).
#define TOUCH_MIN_PRESSURE 100

// Screen X follows one raw axis and screen Y the other. On this panel they are swapped
// (measured 2026-12-19 with the on-screen calibration: raw Y grows left to right, raw X grows
// top to bottom). Defaults are those measured values, extrapolated to the screen edges.
static bool s_touch_swap = true;
static float s_raw_left = 365, s_raw_right = 3698;  // raw value along screen X
static float s_raw_top = 430, s_raw_bottom = 3568;  // raw value along screen Y

static inline int touch_clamp(float v, int hi) { return v < 0 ? 0 : (v > hi ? hi : (int)(v + 0.5f)); }

static inline void touch_raw_to_screen(int raw_x, int raw_y, int &x, int &y) {
    float a = s_touch_swap ? raw_y : raw_x;  // along screen X
    float b = s_touch_swap ? raw_x : raw_y;  // along screen Y
    float fx = (a - s_raw_left) * (SCREEN_W - 1) / (s_raw_right - s_raw_left);
    float fy = (b - s_raw_top) * (SCREEN_H - 1) / (s_raw_bottom - s_raw_top);
    x = touch_clamp(fx, SCREEN_W - 1);
    y = touch_clamp(fy, SCREEN_H - 1);
}

static uint16_t tpm40_xpt_read(uint8_t cmd) {
    for (int i = 7; i >= 0; i--) {
        digitalWrite(PIN_TOUCH_DIN, (cmd >> i) & 1);
        digitalWrite(PIN_TOUCH_CLK, HIGH);
        delayMicroseconds(2);
        digitalWrite(PIN_TOUCH_CLK, LOW);
        delayMicroseconds(2);
    }
    uint16_t v = 0;
    for (int i = 0; i < 16; i++) {
        digitalWrite(PIN_TOUCH_CLK, HIGH);
        delayMicroseconds(2);
        v = (v << 1) | digitalRead(PIN_TOUCH_DOUT);
        digitalWrite(PIN_TOUCH_CLK, LOW);
        delayMicroseconds(2);
    }
    return (v >> 3) & 0x0FFF;
}

// One raw sample. False when not pressed, too light, or a broken read (all zeros: seen on
// loose jumper wires at the start of a press).
// T_IRQ goes low on a press only after the chip got a command with the power-down
// bits 00. After a power-on or a glitch it may not have one, and then touch stays dead
// until something sends a command. So re-arm it at start and every second while idle.
static void tpm40_arm_irq() {
    digitalWrite(PIN_TOUCH_CS, LOW);
    tpm40_xpt_read(0x80);  // power down between conversions, T_IRQ enabled
    digitalWrite(PIN_TOUCH_CS, HIGH);
}

static bool tpm40_sample(int32_t *x, int32_t *y) {
    if (digitalRead(PIN_TOUCH_INT)) {
        static uint32_t s_armed = 0;
        if (millis() - s_armed > 1000) {
            s_armed = millis();
            tpm40_arm_irq();
        }
        return false;
    }
    digitalWrite(PIN_TOUCH_CS, LOW);
    uint16_t z1 = tpm40_xpt_read(0xB0);
    uint16_t z2 = tpm40_xpt_read(0xC0);
    // Median of 5: a resistive panel gives single wild readings, most at the edges.
    uint16_t xs[5], ys[5];
    for (int i = 0; i < 5; i++) {
        xs[i] = tpm40_xpt_read(0xD0);
        ys[i] = tpm40_xpt_read(0x90);
    }
    tpm40_xpt_read(0x80);  // power down, T_IRQ enabled again
    digitalWrite(PIN_TOUCH_CS, HIGH);
    std::sort(xs, xs + 5);
    std::sort(ys, ys + 5);
    // Readings taken while the finger lands or lifts sit at the ends of the range.
    if (z1 < TOUCH_MIN_PRESSURE || z2 > 4000) return false;
    if (xs[2] < 50 || xs[2] > 4050 || ys[2] < 50 || ys[2] > 4050) return false;
    *x = xs[2];
    *y = ys[2];
    return true;
}

// Raw touch point for the LVGL input callback. The first sample of a press comes
// while the pressure still builds and is often far off; LVGL then sees a finger that
// moves more than its scroll limit and drops the click. So that sample is skipped,
// and later samples are smoothed.
static inline bool tpm40_touch_raw(int32_t *x, int32_t *y) {
    static bool s_down = false;
    static int32_t s_x, s_y;
    int32_t nx, ny;
    if (!tpm40_sample(&nx, &ny)) {
        s_down = false;
        return false;
    }
    if (!s_down) {  // first sample of this press
        s_down = true;
        s_x = nx;
        s_y = ny;
        return false;
    }
    s_x = (s_x + nx) / 2;
    s_y = (s_y + ny) / 2;
    *x = s_x;
    *y = s_y;
    return true;
}

// Namespace "touch2": values from the first calibration code (no axis swap) are ignored.
static bool tpm40_load_calibration() {
    Preferences p;
    // Read-write: a read-only open of a namespace that does not exist yet logs an error.
    if (!p.begin("touch2", false)) return false;
    bool ok = p.isKey("l");
    if (ok) {
        s_touch_swap = p.getBool("swap");
        s_raw_left = p.getFloat("l");
        s_raw_right = p.getFloat("r");
        s_raw_top = p.getFloat("t");
        s_raw_bottom = p.getFloat("b");
    }
    p.end();
    return ok;
}

static inline void tpm40_touch_begin() {
    pinMode(PIN_TOUCH_CS, OUTPUT);
    digitalWrite(PIN_TOUCH_CS, HIGH);
    pinMode(PIN_TOUCH_CLK, OUTPUT);
    digitalWrite(PIN_TOUCH_CLK, LOW);
    pinMode(PIN_TOUCH_DIN, OUTPUT);
    pinMode(PIN_TOUCH_DOUT, INPUT_PULLUP);
    pinMode(PIN_TOUCH_INT, INPUT_PULLUP);
    tpm40_arm_irq();
}

class LGFX : public lgfx::LGFX_Device {
    lgfx::Panel_ILI9341 _panel;
    lgfx::Bus_SPI _bus;
    lgfx::Light_PWM _light;

public:
    LGFX() {
        {
            auto c = _bus.config();
            c.spi_host = SPI2_HOST;
            c.spi_mode = 0;
            // Jumper wires add capacitance: 10 MHz is proven on this wiring (20 and 27 MHz failed).
            c.freq_write = 10000000;
            c.freq_read = 16000000;
            c.spi_3wire = false;
            c.use_lock = true;
            c.dma_channel = SPI_DMA_CH_AUTO;
            c.pin_sclk = PIN_LCD_SCLK;
            c.pin_mosi = PIN_LCD_MOSI;
            c.pin_miso = -1;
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
            c.readable = false;
            // TN panel: no inversion. If all colours look negative, set invert = true.
            c.invert = false;
            c.rgb_order = false;  // BGR, the ILI9341 default; swap if red and blue are swapped
            c.dlen_16bit = false;
            c.bus_shared = false;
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
        setPanel(&_panel);
    }
};
