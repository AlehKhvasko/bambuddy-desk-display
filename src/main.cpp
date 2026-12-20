// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 BenjaminCs - https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display

// Bambuddy touch display – entry point.
//
// Core 1 (Arduino loop): LovyanGFX + LVGL rendering, touch, OTA, backlight dimming.
// Core 0 (net task):     Wi-Fi + Bambuddy API polling, see net.cpp.

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <WiFi.h>
#include <lvgl.h>

#include "secrets.h"  // first, so it may override DISPLAY_ROTATION
#include "board.h"
#include "net.h"
#include "ui.h"

static const uint32_t DIM_AFTER_MS = 60000;   // dim after 1 minute without touch
static const uint32_t OFF_AFTER_MS = 120000;  // backlight off after 2 minutes
static const uint8_t BRIGHT = 200;            // backlight PWM 0-255
static const uint8_t DIM = 12;
static const int BUF_LINES = 40;              // LVGL partial buffer height (2 x 25.6 kB)

static LGFX tft;
static uint32_t last_touch = 0;
enum Power { POWER_ON, POWER_DIM, POWER_OFF };
static Power power = POWER_ON;
static bool swallow_touch = false;  // the touch that wakes the screen must not press a button
static bool ota_started = false;

// LVGL renders RGB565 little-endian; lgfx::rgb565_t is the same layout, so LovyanGFX
// does the byte swap for the SPI panel itself.
#ifdef PERF_LOG
static uint32_t s_flush_us, s_flush_px;
void net_perf_report(char *out, size_t n);
#endif

static void flush_cb(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
    uint32_t w = lv_area_get_width(a), h = lv_area_get_height(a);
#ifdef PERF_LOG
    uint32_t t0 = micros();
    s_flush_px += w * h;
#endif
    tft.startWrite();
    tft.pushImage(a->x1, a->y1, w, h, (lgfx::rgb565_t *)px);
    tft.endWrite();
#ifdef PERF_LOG
    s_flush_us += micros() - t0;
#endif
    lv_display_flush_ready(disp);
}

static void touch_cb(lv_indev_t *, lv_indev_data_t *data) {
    // The FT6336G sometimes reports a single "released" sample while the finger is still
    // down; bridge such gaps briefly, otherwise LVGL sees the click as aborted.
    static const uint32_t RELEASE_HOLD_MS = 60;
    static uint32_t last_pressed_ms = 0;
    static int last_x = 0, last_y = 0;

    int32_t rx, ry;
    int x = 0, y = 0;
#ifdef BOARD_TPM40
    bool pressed = tpm40_touch_raw(&rx, &ry);  // bit-banged XPT2046, own wires
#else
    bool pressed = tft.getTouchRaw(&rx, &ry) > 0;  // raw FT6336G coordinates
#endif
    if (pressed) {
        touch_raw_to_screen(rx, ry, x, y);
#ifdef TOUCH_DEBUG
        static uint32_t s_last_touch_log = 0;
        if (millis() - s_last_touch_log > 200) {
            s_last_touch_log = millis();
            Serial.printf("touch: raw %ld,%ld -> screen %d,%d (power %d)\n", (long)rx, (long)ry, x, y, (int)power);
        }
#endif
        last_pressed_ms = millis();
        last_x = x;
        last_y = y;
    } else if (last_pressed_ms && millis() - last_pressed_ms < RELEASE_HOLD_MS) {
        pressed = true;
        x = last_x;
        y = last_y;
    }
    if (pressed) {
        last_touch = millis();
        if (power != POWER_ON) {
            power = POWER_ON;
            swallow_touch = true;
            tft.setBrightness(BRIGHT);
        }
    } else {
        swallow_touch = false;
    }
    if (pressed && !swallow_touch) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = x;
        data->point.y = y;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static uint32_t tick_cb() { return millis(); }

// Wakes the screen without a touch (print finished, failed, paused, new printer error).
// No touch is swallowed in this case: the screen is already lit when the user reaches it.
static void wake_for_event(const char *why) {
    Serial.printf("Wake: %s\n", why);
    power = POWER_ON;
    last_touch = millis();
    tft.setBrightness(BRIGHT);
}

static bool state_busy(const char *s) {
    return !strcmp(s, "RUNNING") || !strcmp(s, "PREPARE") || !strcmp(s, "SLICING") || !strcmp(s, "PAUSE");
}

// Compares each printer's state with the previous poll and wakes the screen on events
// worth looking at. Uses its own snapshot, so it does not interfere with the UI's.
static void check_wake_events() {
    static AppState snap;
    static uint32_t snap_version = 0;
    static int prev_id[MAX_PRINTERS];
    static char prev_state[MAX_PRINTERS][16];
    static int prev_hms[MAX_PRINTERS];

    if (!net_snapshot(snap, snap_version)) return;
    snap_version = snap.version;

    for (int i = 0; i < snap.printer_count && i < MAX_PRINTERS; i++) {
        const PrinterInfo &p = snap.printers[i];
        bool known = prev_id[i] == p.id && prev_state[i][0] && p.state[0] && p.status_ok;
        if (known && strcmp(prev_state[i], p.state) != 0) {
            if (!strcmp(p.state, "FINISH")) wake_for_event("print finished");
            else if (!strcmp(p.state, "FAILED")) wake_for_event("print failed");
            else if (!strcmp(p.state, "PAUSE")) wake_for_event("print paused");
            else if (state_busy(prev_state[i]) && !state_busy(p.state)) wake_for_event("print ended");
        }
        if (known && p.hms_count > prev_hms[i]) wake_for_event("printer error");
        if (p.status_ok && p.state[0]) {
            prev_id[i] = p.id;
            strlcpy(prev_state[i], p.state, sizeof(prev_state[i]));
            prev_hms[i] = p.hms_count;
        }
    }
}

// The FT6336G reset line is a GPIO on this board; pulse it before LovyanGFX
// probes the controller, otherwise touch can come up dead after a soft reset.
static void reset_touch_controller() {
#ifndef PIN_TOUCH_RST
    return;  // XPT2046 boards have no touch reset line
#else
    pinMode(PIN_TOUCH_RST, OUTPUT);
    digitalWrite(PIN_TOUCH_RST, LOW);
    delay(10);
    digitalWrite(PIN_TOUCH_RST, HIGH);
    delay(300);
#endif
}

static void start_ota() {
    ArduinoOTA.setHostname(DEVICE_HOSTNAME);
    ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([] {
        disableLoopWDT();  // the upload blocks loop() for many seconds
        // LVGL stops being serviced during the upload; draw a plain message instead.
        tft.setBrightness(BRIGHT);
        tft.fillScreen(TFT_BLACK);
        tft.setTextColor(TFT_WHITE);
        tft.drawCenterString("Updating...", SCREEN_W / 2, SCREEN_H / 2 - 8, &fonts::Font2);
    });
    ArduinoOTA.onError([](ota_error_t e) {
        Serial.printf("OTA: error %d\n", (int)e);
        enableLoopWDT();  // the update failed; the normal loop runs again
    });
    ArduinoOTA.begin();
    ota_started = true;
    Serial.printf("OTA ready: %s (%s)\n", DEVICE_HOSTNAME, WiFi.localIP().toString().c_str());
}

// Calibration builds print start-up steps, so a silent board shows where it stops.
#ifdef TOUCH_CALIBRATE
#define CAL_LOG(...) Serial.printf(__VA_ARGS__)
#else
#define CAL_LOG(...) do {} while (0)
#endif

#ifdef BOARD_TPM40
// On-screen touch calibration for the resistive panel: the user presses a cross near each
// corner, at their own pace. The edge values are extrapolated from the four points and saved
// in NVS, so this runs once (or on every start in the `tpm40-cal` build).
static bool tpm40_wait_press(int32_t &rx, int32_t &ry) {
    // A press counts after 15 good samples in a row; their average is the point.
    int good = 0;
    int64_t sx = 0, sy = 0;
    while (good < 15) {
        int32_t x, y;
        if (tpm40_sample(&x, &y)) {
            good++;
            sx += x;
            sy += y;
        } else if (good > 0 && digitalRead(PIN_TOUCH_INT)) {
            good = 0;  // released too early: start again
            sx = sy = 0;
        }
        delay(20);
    }
    rx = sx / good;
    ry = sy / good;
    uint32_t released = millis();
    while (millis() - released < 300) {  // wait until the finger is off for 300 ms
        if (!digitalRead(PIN_TOUCH_INT)) released = millis();
        delay(10);
    }
    return true;
}

static void tpm40_calibrate() {
    const int M = 20;  // cross distance from the edges, in pixels
    const int tx[4] = {M, SCREEN_W - 1 - M, SCREEN_W - 1 - M, M};
    const int ty[4] = {M, M, SCREEN_H - 1 - M, SCREEN_H - 1 - M};
    int32_t rx[4], ry[4];
    tft.setBrightness(BRIGHT);
    for (int i = 0; i < 4; i++) {
        tft.fillScreen(TFT_BLACK);
        tft.setTextColor(TFT_WHITE);
        tft.drawCenterString("Touch calibration", SCREEN_W / 2, 80, &fonts::Font4);
        char line[40];
        snprintf(line, sizeof(line), "Press and hold the cross  (%d/4)", i + 1);
        tft.drawCenterString(line, SCREEN_W / 2, 120, &fonts::Font2);
        tft.drawFastHLine(tx[i] - 12, ty[i], 25, TFT_YELLOW);
        tft.drawFastVLine(tx[i], ty[i] - 12, 25, TFT_YELLOW);
        tft.drawCircle(tx[i], ty[i], 6, TFT_YELLOW);
        tpm40_wait_press(rx[i], ry[i]);
        Serial.printf("cal point %d: screen %d,%d raw %ld,%ld\n", i + 1, tx[i], ty[i], (long)rx[i], (long)ry[i]);
    }
    // Which raw axis moves with screen X? Compare the change from left to right crosses.
    float dx_raw_x = fabsf((rx[1] + rx[2]) - (rx[0] + rx[3]));
    float dx_raw_y = fabsf((ry[1] + ry[2]) - (ry[0] + ry[3]));
    s_touch_swap = dx_raw_y > dx_raw_x;
    int32_t *ax = s_touch_swap ? ry : rx;  // raw values along screen X
    int32_t *ay = s_touch_swap ? rx : ry;  // raw values along screen Y
    // Average the two crosses on each side, then extrapolate from the crosses (at M) to
    // the screen edges (0 and W-1 / H-1).
    float raw_l = (ax[0] + ax[3]) / 2.0f, raw_r = (ax[1] + ax[2]) / 2.0f;
    float raw_t = (ay[0] + ay[1]) / 2.0f, raw_b = (ay[2] + ay[3]) / 2.0f;
    float per_px_x = (raw_r - raw_l) / float(SCREEN_W - 1 - 2 * M);
    float per_px_y = (raw_b - raw_t) / float(SCREEN_H - 1 - 2 * M);
    s_raw_left = raw_l - M * per_px_x;
    s_raw_right = raw_r + M * per_px_x;
    s_raw_top = raw_t - M * per_px_y;
    s_raw_bottom = raw_b + M * per_px_y;
    Preferences p;
    p.begin("touch2", false);
    p.putBool("swap", s_touch_swap);
    p.putFloat("l", s_raw_left);
    p.putFloat("r", s_raw_right);
    p.putFloat("t", s_raw_top);
    p.putFloat("b", s_raw_bottom);
    p.end();
    Serial.printf("cal saved: swap=%d left=%.0f right=%.0f top=%.0f bottom=%.0f\n", (int)s_touch_swap, s_raw_left,
                  s_raw_right, s_raw_top, s_raw_bottom);
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_GREEN);
    tft.drawCenterString("Calibration saved", SCREEN_W / 2, SCREEN_H / 2 - 12, &fonts::Font4);
    delay(1200);
    tft.fillScreen(TFT_BLACK);
}
#endif

void setup() {
    Serial.begin(115200);  // native USB CDC (ARDUINO_USB_CDC_ON_BOOT=1)
    delay(200);
    // Why did the board start? 1 power-on, 3 software restart, 4 crash, 5/6 watchdog,
    // 9 brownout (supply dip). Helps to tell power trouble from software trouble.
    Serial.printf("boot: reset reason %d\n", (int)esp_reset_reason());
#ifdef BOARD_TPM40
    tpm40_touch_begin();
#endif
    CAL_LOG("setup: start, display init\n");

    reset_touch_controller();
#ifdef BOARD_TPM40
    // After power-on, give the panel's supply time to settle before its init sequence.
    if (esp_reset_reason() == ESP_RST_POWERON) delay(500);
#endif
    tft.init();
    tft.setRotation(DISPLAY_ROTATION);
    tft.setBrightness(BRIGHT);
    tft.fillScreen(TFT_BLACK);
    CAL_LOG("setup: display ok\n");
#ifdef TOUCH_CALIBRATE
    // Wiring test: full-screen colours and a label. If these show, the display path works.
    const uint32_t test_colors[] = {TFT_RED, TFT_GREEN, TFT_BLUE};
    for (uint32_t c : test_colors) {
        tft.fillScreen(c);
        delay(700);
    }
    tft.fillScreen(TFT_BLACK);
    tft.setTextColor(TFT_WHITE);
    tft.drawCenterString("TEST", SCREEN_W / 2, SCREEN_H / 2 - 16, &fonts::Font4);
    delay(1500);
    CAL_LOG("setup: colour test drawn\n");
#endif
#ifdef BOARD_TPM40
    // Calibrate when nothing is saved yet; the calibration build always asks again.
#ifdef TOUCH_CALIBRATE
    tpm40_calibrate();
#else
    tpm40_load_calibration();  // keeps the measured defaults when nothing is saved
#endif
#endif

    lv_init();
    lv_tick_set_cb(tick_cb);

    // Two partial buffers in internal DMA-capable RAM (PSRAM is too slow for this).
    lv_display_t *disp = lv_display_create(SCREEN_W, SCREEN_H);
    size_t buf_size = SCREEN_W * BUF_LINES * sizeof(uint16_t);
    void *buf1 = heap_caps_malloc(buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    void *buf2 = heap_caps_malloc(buf_size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    lv_display_set_buffers(disp, buf1, buf2, buf_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);

    lv_indev_t *touch = lv_indev_create();
    lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch, touch_cb);
    lv_indev_set_scroll_limit(touch, 30);  // finger jitter must not turn a tap into a scroll
    lv_indev_set_long_press_time(touch, 600);
    lv_timer_set_period(lv_indev_get_read_timer(touch), 15);  // quicker response than the 30 ms default

    ui_begin(disp);
    net_begin();
    last_touch = millis();
    // If the UI loop hangs for 5 s, the task watchdog prints a backtrace on the serial log.
    enableLoopWDT();
    CAL_LOG("setup: done, Wi-Fi connecting\n");
}

void loop() {
#ifdef PERF_LOG
    static uint32_t s_loops, s_loop_max, s_ui_us, s_ui_max, s_last_report;
    uint32_t loop_t0 = micros();
#endif
#ifdef PERF_LOG
    uint32_t ui_t0 = micros();
#endif
    ui_tick();
    lv_timer_handler();
#ifdef PERF_LOG
    uint32_t ui_d = micros() - ui_t0;
    s_ui_us += ui_d;
    if (ui_d > s_ui_max) s_ui_max = ui_d;
#endif

    if (!ota_started && WiFi.status() == WL_CONNECTED) start_ota();
#ifdef TOUCH_CALIBRATE
    static uint32_t s_last_wifi_log = 0;
    if (!ota_started && millis() - s_last_wifi_log > 5000) {
        s_last_wifi_log = millis();
        Serial.printf("wifi: status %d (3 = connected, 1 = network not found, 4 = failed)\n", (int)WiFi.status());
    }
#endif
    if (ota_started) ArduinoOTA.handle();

    check_wake_events();
    // The network task hangs (no loop pass for 2 min): restart, so the screen never
    // shows old data as if it were current.
    if (net_alive_age_ms() > 120000) {
        Serial.println("net: task hangs for 2 min, restarting");
        ESP.restart();
    }

    uint32_t idle = millis() - last_touch;
    if (power == POWER_ON && idle > DIM_AFTER_MS) {
        power = POWER_DIM;
        tft.setBrightness(DIM);
    }
    if (power == POWER_DIM && idle > OFF_AFTER_MS) {
        power = POWER_OFF;
        tft.setBrightness(0);
    }
#ifdef PERF_LOG
    uint32_t loop_d = micros() - loop_t0;
    s_loops++;
    if (loop_d > s_loop_max) s_loop_max = loop_d;
    if (millis() - s_last_report > 10000) {
        s_last_report = millis();
        char net[128];
        net_perf_report(net, sizeof(net));
        Serial.printf("perf: up %lu s | loop %lu/s max %lu ms | ui+lvgl avg %lu us max %lu ms | flush %lu ms for %lu px "
                      "(%.1f Mpx/s) | heap int %u (min %u, big %u) psram %u | loop stack free %u | %s\n",
                      (unsigned long)(millis() / 1000), (unsigned long)(s_loops / 10), (unsigned long)(s_loop_max / 1000),
                      (unsigned long)(s_loops ? s_ui_us / s_loops : 0), (unsigned long)(s_ui_max / 1000),
                      (unsigned long)(s_flush_us / 1000), (unsigned long)s_flush_px,
                      s_flush_us ? s_flush_px / (float)s_flush_us : 0.0f,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned)uxTaskGetStackHighWaterMark(NULL),
                      net);
        s_loops = s_loop_max = s_ui_us = s_ui_max = s_flush_us = s_flush_px = 0;
    }
#endif
    delay(5);
}
