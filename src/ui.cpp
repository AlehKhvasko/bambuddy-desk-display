// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 BenjaminCs - https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display

// LVGL user interface.
//
// Layout (320x240, landscape):
//   +----------------------------------------------+
//   | [A1 Mini] [X2D]                         wifi |  36 px header: printer selector
//   | Status | Queue (10) | Filament              |  30 px tab bar
//   |                                              |
//   |  state / job / progress / temps              |  "Status" tab
//   |  [ primary action ]   [ secondary ]          |
//   +----------------------------------------------+
//
// Threading rule: everything in this file runs on the Arduino loop task (LVGL is
// not thread-safe). Data comes in only through net_snapshot() / net_poll_result(),
// and commands go out only through net_send().

#include "ui.h"

#include "model.h"
#include "net.h"
#include "ui_strings.h"

#define UI_W 320
#define UI_H 240

// FontAwesome glyphs baked into the custom fonts that LVGL has no LV_SYMBOL_ for.
#define SYM_CLOCK "\xEF\x80\x97"  // U+F017
#define SYM_FIRE  "\xEF\x81\xAD"  // U+F06D

static AppState S;  // last copy of the network task's state
static uint32_t s_version = UINT32_MAX;
static int s_sel = 0;  // index of the selected printer
static uint32_t s_queue_sig = 0;
static uint32_t s_fil_sig = 0;

static lv_obj_t *printer_bar, *net_icon, *tabview, *tab_status, *tab_queue, *queue_list;
static lv_obj_t *tab_fil, *lbl_ams, *fil_list, *lbl_next, *lbl_title;
static lv_obj_t *lbl_state, *lbl_job, *bar_progress, *lbl_pct, *lbl_info, *lbl_temp, *lbl_fil;
static lv_obj_t *btn_a, *btn_b, *lbl_a, *lbl_b, *toast;
static lv_timer_t *toast_timer;

// lv_buttonmatrix keeps a pointer to the map, so it must stay alive.
static char printer_names[MAX_PRINTERS][28];
static const char *printer_map[MAX_PRINTERS + 1];
static int printer_map_count = -1;

struct Action {
    bool visible;
    Command cmd;
    const char *confirm;  // nullptr = no confirmation dialog
};
static Action action_a, action_b;
static Command s_pending;  // sent by the confirmation dialog's OK button

// ---------------------------------------------------------------- helpers

// LVGL redraws a label or object on every set call, even with the same value. The
// status is set again on every poll, so only real changes may reach LVGL: a full
// redraw takes ~120 ms at 10 MHz SPI and blocks touch meanwhile.
static void set_text(lv_obj_t *l, const char *t) {
    const char *old = lv_label_get_text(l);
    if (old && strcmp(old, t) == 0) return;
    lv_label_set_text(l, t);
}

static void set_color(lv_obj_t *o, lv_color_t c) {
    if (lv_color_eq(lv_obj_get_style_text_color(o, LV_PART_MAIN), c)) return;
    lv_obj_set_style_text_color(o, c, 0);
}

static void set_bg(lv_obj_t *o, lv_color_t c) {
    if (lv_color_eq(lv_obj_get_style_bg_color(o, LV_PART_MAIN), c)) return;
    lv_obj_set_style_bg_color(o, c, 0);
}

static void set_width(lv_obj_t *o, int32_t w) {
    if (lv_obj_get_style_width(o, LV_PART_MAIN) == w) return;
    lv_obj_set_width(o, w);
}

static void set_hidden(lv_obj_t *o, bool hidden) {
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) == hidden) return;
    if (hidden)
        lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else
        lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static const char *display_name(const PrinterInfo &p) {
    // Auto-discovered printers are named "Printer at <IP>"; the model is nicer.
    if (strncmp(p.name, "Printer at ", 11) == 0 && p.model[0]) return p.model;
    return p.name;
}

static void fmt_duration(char *out, size_t n, int minutes) {
    if (minutes <= 0)
        snprintf(out, n, STR_DUR_UNDER_1);
    else if (minutes < 60)
        snprintf(out, n, STR_FMT_DUR_MIN, minutes);
    else
        snprintf(out, n, STR_FMT_DUR_H_MIN, minutes / 60, minutes % 60);
}

// "220/220°" while heating, just "64°" once the heater is off (target 0).
static void fmt_temp(char *out, size_t n, float current, float target) {
    if (target > 0)
        snprintf(out, n, "%.0f/%.0f°", current, target);
    else
        snprintf(out, n, "%.0f°", current);
}

// Bambu gcode_state values as reported by Bambuddy.
static const char *state_text(const char *s) {
    if (!strcmp(s, "IDLE")) return STR_STATE_IDLE;
    if (!strcmp(s, "PREPARE")) return STR_STATE_PREPARE;
    if (!strcmp(s, "SLICING")) return STR_STATE_SLICING;
    if (!strcmp(s, "RUNNING")) return STR_STATE_RUNNING;
    if (!strcmp(s, "PAUSE")) return STR_STATE_PAUSE;
    if (!strcmp(s, "FINISH")) return STR_STATE_FINISH;
    if (!strcmp(s, "FAILED")) return STR_STATE_FAILED;
    return s;
}

static bool is_busy(const PrinterInfo &p) {
    return !strcmp(p.state, "RUNNING") || !strcmp(p.state, "PREPARE") || !strcmp(p.state, "SLICING") ||
           !strcmp(p.state, "PAUSE");
}

static void toast_hide_cb(lv_timer_t *t) {
    lv_obj_add_flag(toast, LV_OBJ_FLAG_HIDDEN);
    lv_timer_pause(t);
}

static void show_toast(const char *text, bool error = false) {
    set_text(toast, text);
    lv_obj_set_style_bg_color(toast, error ? lv_palette_darken(LV_PALETTE_RED, 2) : lv_color_hex(0x303030), 0);
    lv_obj_remove_flag(toast, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(toast);
    lv_timer_reset(toast_timer);
    lv_timer_resume(toast_timer);
}

static void send(const Command &cmd) {
    net_send(cmd);
    show_toast(LV_SYMBOL_UPLOAD " " STR_SENDING);
}

// ---------------------------------------------------------------- confirmation dialog

static void msgbox_close_cb(lv_event_t *e) { lv_msgbox_close_async((lv_obj_t *)lv_event_get_user_data(e)); }

static void msgbox_ok_cb(lv_event_t *e) {
    send(s_pending);
    lv_msgbox_close_async((lv_obj_t *)lv_event_get_user_data(e));
}

static void confirm(const char *title, const char *text, const char *ok_label, const Command &cmd, bool danger) {
    s_pending = cmd;
    lv_obj_t *mb = lv_msgbox_create(NULL);  // NULL = modal on the top layer
    lv_obj_set_width(mb, 290);
    lv_msgbox_add_title(mb, title);
    lv_msgbox_add_text(mb, text);
    lv_obj_t *no = lv_msgbox_add_footer_button(mb, STR_BTN_CANCEL);
    lv_obj_add_event_cb(no, msgbox_close_cb, LV_EVENT_CLICKED, mb);
    lv_obj_t *ok = lv_msgbox_add_footer_button(mb, ok_label);
    lv_obj_add_event_cb(ok, msgbox_ok_cb, LV_EVENT_CLICKED, mb);
    lv_obj_set_style_bg_color(ok, lv_palette_main(danger ? LV_PALETTE_RED : LV_PALETTE_GREEN), 0);
    lv_obj_set_style_bg_color(no, lv_color_hex(0x404040), 0);
}

// ---------------------------------------------------------------- events

static void printer_bar_cb(lv_event_t *e) {
    uint32_t idx = lv_buttonmatrix_get_selected_button(printer_bar);
    if (idx == LV_BUTTONMATRIX_BUTTON_NONE || (int)idx >= S.printer_count) return;
    s_sel = idx;
    s_version = UINT32_MAX;  // force a full redraw on the next tick
    s_queue_sig = 0;
    s_fil_sig = 0;
}

static void action_cb(lv_event_t *e) {
    Action *a = (Action *)lv_event_get_user_data(e);
    if (!a->visible) return;
    if (a->confirm) {
        bool danger = a->cmd.type == CMD_STOP;
        confirm(danger ? STR_TITLE_STOP : STR_TITLE_CONFIRM, a->confirm, danger ? STR_BTN_STOP : STR_BTN_GO, a->cmd,
                danger);
    } else {
        send(a->cmd);
    }
}

static void queue_item_cb(lv_event_t *e) {
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_sel >= S.printer_count || i >= S.queue_count[s_sel]) return;
    const PrinterInfo &p = S.printers[s_sel];
    const QueueItem &q = S.queue[s_sel][i];

    static char text[256];
    char dur[24];
    fmt_duration(dur, sizeof(dur), q.print_s / 60);
    int len = snprintf(text, sizeof(text), "%s · %.0f g %s", dur, q.grams, q.filament);
    if (q.filament_short)
        len += snprintf(text + len, sizeof(text) - len, "\n" LV_SYMBOL_WARNING " " STR_FILAMENT_MAY_RUN_OUT);
    if (q.waiting[0]) len += snprintf(text + len, sizeof(text) - len, "\n%s", q.waiting);
    if (is_busy(p))
        snprintf(text + len, sizeof(text) - len, "\n" STR_STARTS_AFTER_CURRENT);
    else if (p.awaiting_plate_clear)
        snprintf(text + len, sizeof(text) - len, "\n" STR_MARKS_PLATE_CLEAR);

    Command cmd = {p.awaiting_plate_clear ? CMD_CLEAR_AND_START : CMD_START_ITEM, p.id, q.id, false};
    confirm(q.name, text, LV_SYMBOL_PLAY " " STR_BTN_START, cmd, false);
}

// ---------------------------------------------------------------- refresh

// Tabs switch when the finger goes down, not when it lifts (LVGL's default): this
// feels much quicker on a resistive panel, where a release is detected late.
static void tab_pressed_cb(lv_event_t *e) {
    lv_obj_t *btn = (lv_obj_t *)lv_event_get_current_target(e);
    lv_tabview_set_active(tabview, lv_obj_get_index_by_type(btn, &lv_button_class), LV_ANIM_OFF);
}

// One printer: a small title instead of the selector bar, and more room for the tabs.
static void apply_header(bool single) {
    static int last = -1;
    if ((int)single == last) return;
    last = single;
    int h = single ? 26 : 36;
    if (single) {
        lv_obj_add_flag(printer_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(lbl_title, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(printer_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(lbl_title, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_align(net_icon, LV_ALIGN_TOP_RIGHT, -8, single ? 3 : 8);
    lv_obj_set_pos(tabview, 0, h);
    lv_obj_set_size(tabview, UI_W, UI_H - h);
    // The space the selector bar frees goes to bigger tabs (taller, larger text).
    lv_tabview_set_tab_bar_size(tabview, single ? 35 : 30);
    lv_obj_set_style_text_font(lv_tabview_get_tab_bar(tabview), single ? &font_hu_18 : &font_hu_14, 0);
}

static void update_printer_bar() {
    static bool last_api_ok = false;
    bool changed = printer_map_count != S.printer_count || last_api_ok != S.api_ok;
    last_api_ok = S.api_ok;
    for (int i = 0; i < S.printer_count; i++) {
        const char *n = display_name(S.printers[i]);
        if (strncmp(printer_names[i], n, sizeof(printer_names[i]) - 1) != 0) changed = true;
        strlcpy(printer_names[i], n, sizeof(printer_names[i]));
        printer_map[i] = printer_names[i];
    }
    if (!changed) return;
    printer_map[S.printer_count] = "";  // map terminator
    printer_map_count = S.printer_count;
    if (S.printer_count == 0) {
        // Before the first successful API call there is no list yet, not "no printer".
        static const char *loading[] = {STR_LOADING, ""};
        static const char *empty[] = {STR_NO_PRINTER, ""};
        lv_buttonmatrix_set_map(printer_bar, S.api_ok ? empty : loading);
        return;
    }
    if (s_sel >= S.printer_count) s_sel = 0;
    apply_header(S.printer_count == 1);
    set_text(lbl_title, printer_names[0]);
    lv_buttonmatrix_set_map(printer_bar, printer_map);
    lv_buttonmatrix_set_button_ctrl_all(printer_bar, LV_BUTTONMATRIX_CTRL_CHECKABLE);
    lv_buttonmatrix_set_button_ctrl(printer_bar, s_sel, LV_BUTTONMATRIX_CTRL_CHECKED);
}

static void set_action(lv_obj_t *btn, lv_obj_t *lbl, Action &a, bool visible, const char *text = "",
                       Command cmd = {}, const char *confirm_text = nullptr, bool danger = false) {
    a.visible = visible;
    a.cmd = cmd;
    a.confirm = confirm_text;
    set_hidden(btn, !visible);
    if (!visible) return;
    set_text(lbl, text);
    set_bg(btn, danger ? lv_palette_main(LV_PALETTE_RED) : lv_palette_main(LV_PALETTE_GREEN));
}

// ---------------------------------------------------------------- filament tab

#define FIL_FULL_G 1000.0f  // bar scale: a full 1 kg spool
#define FIL_LOW_G  250.0f   // orange below this
#define FIL_EMPTY_G 100.0f  // red below this

static lv_color_t fil_level_color(float g) {
    if (g < FIL_EMPTY_G) return lv_palette_main(LV_PALETTE_RED);
    if (g < FIL_LOW_G) return lv_palette_main(LV_PALETTE_ORANGE);
    return lv_palette_main(LV_PALETTE_GREEN);
}

// Material names in Bambu (tray_type) and in the queue (filament_type) can differ in case.
static bool same_material(const char *a, const char *b) { return strcasecmp(a, b) == 0; }

// The AMS slot that feeds a filament of a print: the job's own mapping when it has one,
// else a loaded spool of the same material with the nearest colour.
static const SpoolSlot *slot_for(const PrinterInfo &p, const FilNeed &n) {
    const SpoolSlot *best = nullptr;
    uint32_t best_d = UINT32_MAX;
    for (int i = 0; i < p.slot_count; i++) {
        const SpoolSlot &sl = p.slots[i];
        if (!sl.exists) continue;
        if (n.gid >= 0) {
            if (sl.gid == n.gid) return &sl;
            continue;
        }
        if (!same_material(sl.material, n.type)) continue;
        int dr = (int)(sl.rgb >> 16 & 0xFF) - (int)(n.rgb >> 16 & 0xFF);
        int dg = (int)(sl.rgb >> 8 & 0xFF) - (int)(n.rgb >> 8 & 0xFF);
        int db = (int)(sl.rgb & 0xFF) - (int)(n.rgb & 0xFF);
        uint32_t d = dr * dr + dg * dg + db * db;
        if (d < best_d) best_d = d, best = &sl;
    }
    return best;
}

static int slot_number(const PrinterInfo &p, const SpoolSlot *sl) { return (int)(sl - p.slots) + 1; }


// Result of checking a print's filaments against the AMS. Bambuddy subtracts the
// grams only when a print ends, so "remain_g" is still the amount from the start.
struct FilCheck {
    bool any;              // at least one filament with a known amount
    const FilNeed *missing;  // a filament with no loaded spool
    const SpoolSlot *short_slot;  // the slot that runs out first
    const FilNeed *short_need;
    const SpoolSlot *min_slot;    // the slot with the least left at the end
    float min_left;
    float total_g;
};

static FilCheck check_needs(const PrinterInfo &p, const FilNeed *needs, int n) {
    FilCheck c = {};
    c.min_left = 1e9f;
    float worst_ratio = 1e9f;
    for (int i = 0; i < n; i++) {
        const FilNeed &f = needs[i];
        c.total_g += f.grams;
        const SpoolSlot *sl = slot_for(p, f);
        if (!sl) {
            if (!c.missing) c.missing = &f;
            continue;
        }
        if (sl->remain_g < 0) continue;
        c.any = true;
        float left = sl->remain_g - f.grams;
        if (left < c.min_left) c.min_left = left, c.min_slot = sl;
        float ratio = sl->remain_g / f.grams;
        if (left < 0 && ratio < worst_ratio) worst_ratio = ratio, c.short_slot = sl, c.short_need = &f;
    }
    return c;
}

static int show_next_job_check(const PrinterInfo &p, lv_obj_t *lbl);

// Status tab: will the print that runs now finish with the filament in the AMS?
static void update_print_filament_line(const PrinterInfo &p, bool busy) {
    if (!busy) {  // idle: can the next job print?
        show_next_job_check(p, lbl_fil);
        return;
    }
    static char line[96];
    lv_color_t col = lv_color_hex(0xA0A0A0);
    line[0] = 0;
    if (busy && p.cur_need_count > 0) {
        FilCheck c = check_needs(p, p.cur_need, p.cur_need_count);
        if (c.missing) {
            snprintf(line, sizeof(line), LV_SYMBOL_WARNING " " STR_FMT_FIL_MISSING, c.missing->type);
            col = lv_palette_main(LV_PALETTE_RED);
        } else if (c.short_slot) {
            int pct = (int)(100.0f * c.short_slot->remain_g / c.short_need->grams);
            snprintf(line, sizeof(line), LV_SYMBOL_WARNING " " STR_FMT_FIL_RUNS_OUT, slot_number(p, c.short_slot), pct);
            col = lv_palette_main(LV_PALETTE_ORANGE);
        } else if (c.any) {
            snprintf(line, sizeof(line), LV_SYMBOL_OK " " STR_FMT_FIL_OK_END, slot_number(p, c.min_slot), c.min_left);
            col = lv_palette_main(LV_PALETTE_GREEN);
        }
    } else if (busy && p.tray_now >= 0) {
        // No file in Bambuddy (e.g. "Print" from Bambu Studio): show the spool only.
        for (int i = 0; i < p.slot_count; i++)
            if (p.slots[i].gid == p.tray_now && p.slots[i].remain_g >= 0) {
                snprintf(line, sizeof(line), STR_FMT_FIL_NO_FILE, i + 1, p.slots[i].remain_g);
                if (p.slots[i].remain_g < FIL_LOW_G) col = fil_level_color(p.slots[i].remain_g);
            }
    }
    set_text(lbl_fil, line);
    set_color(lbl_fil, col);
}

// The next queued job: the one "Start next" would start.
static const QueueItem *next_queue_item() {
    int qn = S.queue_count[s_sel];
    for (int i = 0; i < qn; i++)
        if (S.queue[s_sel][i].manual_start) return &S.queue[s_sel][i];
    return qn ? &S.queue[s_sel][0] : nullptr;
}

enum { CHECK_NONE, CHECK_OK, CHECK_WARN, CHECK_BAD };

// Can the next job print with what is loaded? Exact per filament when Bambuddy has the
// sliced file; else a rough check with the job's total grams and main material.
static int next_job_check(const PrinterInfo &p, char *line, size_t n, lv_color_t *col) {
    const QueueItem *q = next_queue_item();
    if (!q) return CHECK_NONE;
    if (p.next_need_item == q->id && p.next_need_count > 0) {
        FilCheck k = check_needs(p, p.next_need, p.next_need_count);
        if (k.missing) {
            snprintf(line, n, STR_FMT_NEXT_MISSING, k.missing->grams, k.missing->type);
            *col = lv_palette_main(LV_PALETTE_RED);
            return CHECK_BAD;
        }
        if (k.short_slot) {
            snprintf(line, n, STR_FMT_NEXT_SLOT_SHORT, slot_number(p, k.short_slot), k.short_need->grams,
                     k.short_slot->remain_g);
            *col = lv_palette_main(LV_PALETTE_ORANGE);
            return CHECK_WARN;
        }
        if (!k.any) return CHECK_NONE;
        if (p.next_need_count == 1)
            snprintf(line, n, STR_FMT_NEXT_OK, k.total_g, p.next_need[0].type, slot_number(p, k.min_slot));
        else
            snprintf(line, n, STR_FMT_NEXT_ALL_OK, k.total_g, p.next_need_count);
        *col = lv_palette_main(LV_PALETTE_GREEN);
        return CHECK_OK;
    }
    if (q->grams <= 0 || !q->filament[0]) return CHECK_NONE;
    const SpoolSlot *best = nullptr;
    for (int i = 0; i < p.slot_count; i++) {
        const SpoolSlot &sl = p.slots[i];
        if (!sl.exists || sl.remain_g < 0 || !same_material(sl.material, q->filament)) continue;
        if (!best || sl.remain_g > best->remain_g) best = &sl;
    }
    if (best && best->remain_g >= q->grams) {
        snprintf(line, n, STR_FMT_NEXT_OK, q->grams, q->filament, slot_number(p, best));
        *col = lv_palette_main(LV_PALETTE_GREEN);
        return CHECK_OK;
    }
    if (best) {
        snprintf(line, n, STR_FMT_NEXT_SHORT, q->grams, q->filament, best->remain_g);
        *col = lv_palette_main(LV_PALETTE_ORANGE);
        return CHECK_WARN;
    }
    snprintf(line, n, STR_FMT_NEXT_MISSING, q->grams, q->filament);
    *col = lv_palette_main(LV_PALETTE_RED);
    return CHECK_BAD;
}

// Shows the next job check in a label; returns the check result.
static int show_next_job_check(const PrinterInfo &p, lv_obj_t *lbl) {
    static char line[96];
    lv_color_t col = lv_color_hex(0xA0A0A0);
    int r = next_job_check(p, line, sizeof(line), &col);
    if (r == CHECK_NONE) {
        set_text(lbl, "");
        return r;
    }
    set_text(lbl, line);
    set_color(lbl, col);
    return r;
}

static void add_slot_row(const SpoolSlot &sl, int number, bool active) {
    lv_obj_t *row = lv_obj_create(fil_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 304, 28);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

    // Colour swatch with the slot number
    lv_obj_t *sw = lv_obj_create(row);
    lv_obj_remove_style_all(sw);
    lv_obj_set_size(sw, 24, 24);
    lv_obj_set_pos(sw, 3, 2);
    lv_obj_set_style_radius(sw, 5, 0);
    lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(sw, lv_color_hex(sl.exists ? sl.rgb : 0x303030), 0);
    lv_obj_set_style_border_width(sw, 1, 0);
    lv_obj_set_style_border_color(sw, lv_color_hex(0x808080), 0);
    if (active) {  // green ring outside, so the spool colour stays visible
        lv_obj_set_style_outline_width(sw, 2, 0);
        lv_obj_set_style_outline_pad(sw, 1, 0);
        lv_obj_set_style_outline_color(sw, lv_palette_main(LV_PALETTE_GREEN), 0);
    }
    lv_obj_t *num = lv_label_create(sw);
    lv_label_set_text_fmt(num, "%d", number);
    lv_obj_center(num);
    // Readable number on light and dark spools
    uint32_t r = sl.rgb >> 16 & 0xFF, g = sl.rgb >> 8 & 0xFF, b = sl.rgb & 0xFF;
    bool light = sl.exists && (r * 299 + g * 587 + b * 114) / 1000 > 140;
    set_color(num, light ? lv_color_black() : lv_color_white());

    char text[48];
    if (!sl.exists)
        snprintf(text, sizeof(text), "%s", STR_EMPTY_SLOT);
    else
        snprintf(text, sizeof(text), "%s%s %s", active ? LV_SYMBOL_PLAY " " : "", sl.material, sl.color_name);
    lv_obj_t *name = lv_label_create(row);
    lv_obj_set_pos(name, 32, 5);
    lv_obj_set_width(name, 148);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    set_text(name, text);
    if (active) set_color(name, lv_palette_main(LV_PALETTE_GREEN));
    if (!sl.exists) set_color(name, lv_color_hex(0x808080));

    if (!sl.exists) return;
    lv_obj_t *bar = lv_bar_create(row);
    lv_obj_set_pos(bar, 186, 9);
    lv_obj_set_size(bar, 64, 10);
    lv_bar_set_range(bar, 0, (int32_t)FIL_FULL_G);
    lv_obj_t *grams = lv_label_create(row);
    lv_obj_set_width(grams, 50);
    lv_obj_set_pos(grams, 254, 5);
    lv_obj_set_style_text_align(grams, LV_TEXT_ALIGN_RIGHT, 0);
    if (sl.remain_g < 0) {
        lv_bar_set_value(bar, 0, LV_ANIM_OFF);
        set_text(grams, "?");
    } else {
        lv_bar_set_value(bar, (int32_t)(sl.remain_g < FIL_FULL_G ? sl.remain_g : FIL_FULL_G), LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar, fil_level_color(sl.remain_g), LV_PART_INDICATOR);
        lv_label_set_text_fmt(grams, "%d g", (int)(sl.remain_g + 0.5f));
        if (sl.remain_g < FIL_LOW_G) set_color(grams, fil_level_color(sl.remain_g));
    }
}

static void update_filament() {
    if (!S.printer_count) return;
    const PrinterInfo &p = S.printers[s_sel];
    bool printing = strcmp(p.state, "RUNNING") == 0 || strcmp(p.state, "PREPARE") == 0 || strcmp(p.state, "PAUSE") == 0;

    if (p.ams_humidity >= 0) {
        static char env[64];
        snprintf(env, sizeof(env), STR_FMT_AMS_ENV, p.ams_humidity, p.ams_temp);
        set_text(lbl_ams, env);
    } else {
        set_text(lbl_ams, STR_NO_AMS);
    }
    int next = show_next_job_check(p, lbl_next);

    // The tab warns only when action is needed: a spool is almost empty (red), or the
    // next job does not fit. Orange spools alone do not light it, so it stays meaningful.
    bool alarm = next == CHECK_WARN || next == CHECK_BAD;
    for (int i = 0; i < p.slot_count; i++) {
        const SpoolSlot &sl = p.slots[i];
        if (sl.exists && sl.remain_g >= 0 && sl.remain_g < FIL_EMPTY_G) alarm = true;
    }
    static int last_alarm = -1;
    if (alarm != last_alarm) {
        last_alarm = alarm;
        lv_tabview_rename_tab(tabview, 2, alarm ? STR_TAB_FILAMENT " " LV_SYMBOL_WARNING : STR_TAB_FILAMENT);
    }

    // Rebuild the rows only when something on them changed.
    uint32_t sig = 2166136261u ^ (uint32_t)(s_sel + 1) ^ ((uint32_t)p.slot_count << 24);
    for (int i = 0; i < p.slot_count; i++) {
        const SpoolSlot &sl = p.slots[i];
        sig = (sig ^ (uint32_t)sl.gid ^ sl.rgb ^ ((uint32_t)sl.exists << 30)) * 16777619u;
        sig = (sig ^ (uint32_t)(int)sl.remain_g ^ (uint32_t)(uint8_t)sl.color_name[0]) * 16777619u;
        sig = (sig ^ (uint32_t)(uint8_t)sl.material[0]) * 16777619u;
    }
    sig = (sig ^ (uint32_t)(printing ? p.tray_now + 1 : 0)) * 16777619u;
    if (sig == s_fil_sig) return;
    s_fil_sig = sig;
    lv_obj_clean(fil_list);
    for (int i = 0; i < p.slot_count; i++)
        add_slot_row(p.slots[i], i + 1, printing && p.slots[i].gid == p.tray_now);
}

static void clear_status_details() {
    set_hidden(bar_progress, true);
    set_text(lbl_pct, "");
    set_text(lbl_info, "");
    set_text(lbl_temp, "");
    set_text(lbl_fil, "");
    set_action(btn_a, lbl_a, action_a, false);
    set_action(btn_b, lbl_b, action_b, false);
}

static void update_status() {
    char buf[128], dur[24];

    if (!S.wifi || !S.api_ok || S.printer_count == 0) {
        set_text(lbl_state, !S.wifi ? STR_WIFI_CONNECTING : STR_CONNECTING_API);
        set_text(lbl_job, S.error[0] ? S.error : (S.wifi && S.api_ok ? STR_NO_ACTIVE_PRINTER : ""));
        clear_status_details();
        return;
    }

    const PrinterInfo &p = S.printers[s_sel];
    int qn = S.queue_count[s_sel];

    if (!p.status_ok || !p.connected) {
        set_text(lbl_state, LV_SYMBOL_CLOSE " " STR_OFFLINE);
        set_text(lbl_job, p.status_ok ? STR_PRINTER_UNREACHABLE : STR_STATUS_UNAVAILABLE);
        clear_status_details();
        return;
    }

    bool busy = is_busy(p);
    if (p.awaiting_plate_clear && !busy)
        snprintf(buf, sizeof(buf), "%s " LV_SYMBOL_RIGHT " " STR_CLEAR_PLATE_HINT, state_text(p.state));
    else
        snprintf(buf, sizeof(buf), "%s%s", p.hms_count ? LV_SYMBOL_WARNING " " : "", state_text(p.state));
    set_text(lbl_state, buf);
    set_text(lbl_job, p.job[0] ? p.job : (qn ? "" : STR_QUEUE_EMPTY));

    if (busy) {
        set_hidden(bar_progress, false);
        lv_bar_set_value(bar_progress, (int)p.progress, LV_ANIM_ON);
        snprintf(buf, sizeof(buf), "%d%%", (int)p.progress);
        set_text(lbl_pct, buf);
        fmt_duration(dur, sizeof(dur), p.remaining_min);
        if (p.total_layers > 0)
            snprintf(buf, sizeof(buf), SYM_CLOCK " " STR_FMT_REMAINING_LAYER, dur, p.layer, p.total_layers);
        else
            snprintf(buf, sizeof(buf), SYM_CLOCK " " STR_FMT_REMAINING, dur);
        set_text(lbl_info, buf);
    } else {
        set_hidden(bar_progress, true);
        set_text(lbl_pct, "");
        const QueueItem *next = next_queue_item();
        if (next)
            snprintf(buf, sizeof(buf), LV_SYMBOL_LIST " " STR_FMT_NEXT_NAME, next->name, qn);
        else
            buf[0] = 0;
        set_text(lbl_info, buf);
    }
    char nozzle[16], bed[16];
    fmt_temp(nozzle, sizeof(nozzle), p.nozzle, p.nozzle_target);
    fmt_temp(bed, sizeof(bed), p.bed, p.bed_target);
    snprintf(buf, sizeof(buf), SYM_FIRE " " STR_NOZZLE " %s   " STR_BED " %s", nozzle, bed);
    set_text(lbl_temp, buf);
    update_print_filament_line(p, busy);

    // Buttons depend on the printer state.
    set_width(btn_a, 180);
    if (!strcmp(p.state, "PAUSE")) {
        set_action(btn_a, lbl_a, action_a, true, LV_SYMBOL_PLAY " " STR_BTN_RESUME, {CMD_RESUME, p.id});
        set_action(btn_b, lbl_b, action_b, true, LV_SYMBOL_STOP " " STR_BTN_STOP, {CMD_STOP, p.id},
                   STR_STOP_QUESTION, true);
    } else if (busy) {
        set_action(btn_a, lbl_a, action_a, true, LV_SYMBOL_PAUSE " " STR_BTN_PAUSE, {CMD_PAUSE, p.id});
        set_action(btn_b, lbl_b, action_b, true, LV_SYMBOL_STOP " " STR_BTN_STOP, {CMD_STOP, p.id},
                   STR_STOP_QUESTION, true);
    } else {
        // Idle / finished / failed: offer the next queued job. "Next" is the first
        // item (by queue position) that waits for a manual start; items without
        // manual_start are started by Bambuddy's scheduler on its own anyway.
        set_action(btn_b, lbl_b, action_b, false);
        set_width(btn_a, 304);
        const QueueItem *next = nullptr;
        for (int i = 0; i < qn && !next; i++)
            if (S.queue[s_sel][i].manual_start) next = &S.queue[s_sel][i];
        if (!next && qn) next = &S.queue[s_sel][0];

        if (next) {
            static char confirm_text[128];
            snprintf(confirm_text, sizeof(confirm_text),
                     p.awaiting_plate_clear ? STR_FMT_PLATE_START_QUESTION : STR_FMT_START_QUESTION, next->name);
            Command cmd = {p.awaiting_plate_clear ? CMD_CLEAR_AND_START : CMD_START_ITEM, p.id, next->id, false};
            set_action(btn_a, lbl_a, action_a, true,
                       p.awaiting_plate_clear ? LV_SYMBOL_PLAY " " STR_BTN_PLATE_NEXT
                                              : LV_SYMBOL_PLAY " " STR_BTN_START_NEXT,
                       cmd, confirm_text);
        } else if (p.awaiting_plate_clear) {
            set_action(btn_a, lbl_a, action_a, true, LV_SYMBOL_OK " " STR_BTN_PLATE_CLEARED, {CMD_CLEAR_PLATE, p.id});
        } else {
            set_action(btn_a, lbl_a, action_a, false);
        }
    }
}

static void update_queue() {
    int qn = S.printer_count ? S.queue_count[s_sel] : 0;

    // Rebuild the list only when its content really changed; rebuilding on every
    // poll would make the list jump back to the top while the user scrolls.
    uint32_t sig = 2166136261u ^ (uint32_t)(s_sel + 1) ^ ((uint32_t)qn << 24);  // FNV-1a style
    for (int i = 0; i < qn; i++) {
        const QueueItem &q = S.queue[s_sel][i];
        sig = (sig ^ (uint32_t)q.id) * 16777619u;
        sig = (sig ^ (q.manual_start | q.filament_short << 1)) * 16777619u;
    }
    if (sig == s_queue_sig) return;
    s_queue_sig = sig;

    static char tab_name[24];
    if (qn)
        snprintf(tab_name, sizeof(tab_name), STR_FMT_TAB_QUEUE_N, qn);
    else
        strlcpy(tab_name, STR_TAB_QUEUE, sizeof(tab_name));
    lv_tabview_rename_tab(tabview, 1, tab_name);

    lv_obj_clean(queue_list);
    if (!qn) {
        lv_list_add_text(queue_list, STR_QUEUE_LIST_EMPTY);
        return;
    }
    for (int i = 0; i < qn; i++) {
        const QueueItem &q = S.queue[s_sel][i];
        char dur[24], line[160];
        fmt_duration(dur, sizeof(dur), q.print_s / 60);
        snprintf(line, sizeof(line), "%s\n%s · %.0f g %s%s", q.name, dur, q.grams, q.filament,
                 q.manual_start ? "" : " · " STR_AUTO);
        lv_obj_t *b = lv_list_add_button(queue_list, q.filament_short ? LV_SYMBOL_WARNING : LV_SYMBOL_FILE, line);
        lv_obj_add_event_cb(b, queue_item_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    }
}

static void handle_result(const CommandResult &r) {
    static char msg[160];
    if (r.http_code >= 200 && r.http_code < 300) {
        const char *ok = STR_DONE;
        switch (r.cmd.type) {
            case CMD_PAUSE: ok = LV_SYMBOL_PAUSE " " STR_PAUSED; break;
            case CMD_RESUME: ok = LV_SYMBOL_PLAY " " STR_RESUMED; break;
            case CMD_STOP: ok = LV_SYMBOL_STOP " " STR_STOPPED; break;
            case CMD_CLEAR_PLATE: ok = LV_SYMBOL_OK " " STR_PLATE_ACKED; break;
            case CMD_START_ITEM:
            case CMD_CLEAR_AND_START: ok = LV_SYMBOL_OK " " STR_STARTED; break;
        }
        show_toast(ok);
        return;
    }
    // 409 from /queue/{id}/start = Bambuddy's filament-deficit check. Ask, then
    // retry with skip_filament_check=true.
    if (r.http_code == 409 && (r.cmd.type == CMD_START_ITEM || r.cmd.type == CMD_CLEAR_AND_START)) {
        Command retry = r.cmd;
        retry.skip_filament_check = true;
        retry.type = CMD_START_ITEM;  // the plate was already acknowledged by the first request
        confirm(LV_SYMBOL_WARNING " " STR_TITLE_LOW_FILAMENT, STR_LOW_FILAMENT_QUESTION, STR_BTN_START_ANYWAY, retry,
                false);
        return;
    }
    int len;
    if (r.http_code == 0)
        len = snprintf(msg, sizeof(msg), LV_SYMBOL_WARNING " %s", STR_ERR_NETWORK);
    else
        len = snprintf(msg, sizeof(msg), LV_SYMBOL_WARNING " " STR_FMT_ERROR, r.http_code);
    if (r.message[0]) snprintf(msg + len, sizeof(msg) - len, ": %s", r.message);
    show_toast(msg, true);
}

void ui_tick() {
    CommandResult r;
    while (net_poll_result(r)) handle_result(r);

    if (!net_snapshot(S, s_version)) return;
    s_version = S.version;

    if (s_sel >= S.printer_count) s_sel = 0;
    update_printer_bar();
    // Header icon: green = OK, orange = Wi-Fi OK but Bambuddy failing, red = no Wi-Fi.
    set_color(net_icon, !S.wifi      ? lv_palette_main(LV_PALETTE_RED)
                        : !S.api_ok ? lv_palette_main(LV_PALETTE_ORANGE)
                                    : lv_palette_main(LV_PALETTE_GREEN));
    update_status();
    update_queue();
    update_filament();
}

// ---------------------------------------------------------------- construction

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, int x, int y, int w) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_pos(l, x, y);
    if (w > 0) {
        lv_obj_set_width(l, w);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *make_button(lv_obj_t *parent, int x, int w, Action *a, lv_obj_t **lbl) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_pos(b, x, 118);
    lv_obj_set_size(b, w, 40);  // big enough to hit reliably with a finger
    lv_obj_add_event_cb(b, action_cb, LV_EVENT_CLICKED, a);
    *lbl = lv_label_create(b);
    lv_obj_center(*lbl);
    lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
    return b;
}

void ui_begin(lv_display_t *disp) {
    // Dark theme, Bambu-ish green as the primary colour.
    lv_theme_t *th = lv_theme_default_init(disp, lv_palette_main(LV_PALETTE_GREEN), lv_palette_main(LV_PALETTE_RED),
                                           true, &font_hu_14);
    lv_display_set_theme(disp, th);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    // Header: printer selector + network indicator
    printer_bar = lv_buttonmatrix_create(scr);
    lv_obj_set_pos(printer_bar, 0, 0);
    lv_obj_set_size(printer_bar, 284, 36);
    lv_obj_set_style_pad_all(printer_bar, 3, 0);
    lv_obj_set_style_pad_gap(printer_bar, 4, 0);
    lv_obj_set_style_border_width(printer_bar, 0, 0);
    lv_obj_set_style_radius(printer_bar, 0, 0);
    lv_buttonmatrix_set_one_checked(printer_bar, true);
    lv_obj_add_event_cb(printer_bar, printer_bar_cb, LV_EVENT_VALUE_CHANGED, nullptr);
    static const char *loading[] = {STR_LOADING, ""};
    lv_buttonmatrix_set_map(printer_bar, loading);

    net_icon = lv_label_create(scr);
    lv_label_set_text(net_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_font(net_icon, &font_hu_18, 0);
    lv_obj_set_style_text_color(net_icon, lv_palette_main(LV_PALETTE_RED), 0);
    lv_obj_align(net_icon, LV_ALIGN_TOP_RIGHT, -8, 8);

    lbl_title = lv_label_create(scr);
    lv_obj_set_style_text_font(lbl_title, &font_hu_18, 0);
    lv_obj_set_style_text_color(lbl_title, lv_palette_main(LV_PALETTE_GREEN), 0);
    lv_obj_set_pos(lbl_title, 10, 4);
    lv_label_set_text(lbl_title, "");
    lv_obj_add_flag(lbl_title, LV_OBJ_FLAG_HIDDEN);

    tabview = lv_tabview_create(scr);
    lv_obj_set_pos(tabview, 0, 36);
    lv_obj_set_size(tabview, UI_W, UI_H - 36);
    lv_tabview_set_tab_bar_size(tabview, 30);
    tab_status = lv_tabview_add_tab(tabview, STR_TAB_STATUS);
    tab_queue = lv_tabview_add_tab(tabview, STR_TAB_QUEUE);
    lv_obj_set_style_pad_all(tab_status, 8, 0);
    lv_obj_remove_flag(tab_status, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_pad_all(tab_queue, 0, 0);
    tab_fil = lv_tabview_add_tab(tabview, STR_TAB_FILAMENT);
    lv_obj_set_style_pad_all(tab_fil, 8, 0);
    lv_obj_set_style_pad_top(tab_fil, 4, 0);
    lv_obj_remove_flag(tab_fil, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *bar = lv_tabview_get_tab_bar(tabview);
    for (uint32_t i = 0; i < lv_obj_get_child_count(bar); i++)
        lv_obj_add_event_cb(lv_obj_get_child(bar, i), tab_pressed_cb, LV_EVENT_PRESSED, nullptr);

    // Status tab: absolute positions inside a 304x160 content area.
    lbl_state = make_label(tab_status, &font_hu_18, 0, 0, 304);
    lbl_job = make_label(tab_status, &font_hu_14, 0, 22, 304);
    bar_progress = lv_bar_create(tab_status);
    lv_obj_set_pos(bar_progress, 0, 44);
    lv_obj_set_size(bar_progress, 236, 14);
    lv_bar_set_range(bar_progress, 0, 100);
    lv_obj_add_flag(bar_progress, LV_OBJ_FLAG_HIDDEN);
    lbl_pct = make_label(tab_status, &font_hu_18, 246, 40, 0);
    lbl_info = make_label(tab_status, &font_hu_14, 0, 62, 304);
    lbl_temp = make_label(tab_status, &font_hu_14, 0, 80, 304);
    lbl_fil = make_label(tab_status, &font_hu_14, 0, 98, 304);
    lv_obj_set_height(lbl_fil, 18);
    lv_obj_set_style_text_color(lbl_temp, lv_color_hex(0xA0A0A0), 0);

    btn_a = make_button(tab_status, 0, 180, &action_a, &lbl_a);
    btn_b = make_button(tab_status, 188, 116, &action_b, &lbl_b);

    queue_list = lv_list_create(tab_queue);
    lv_obj_set_size(queue_list, lv_pct(100), lv_pct(100));
    lv_obj_set_style_border_width(queue_list, 0, 0);
    lv_obj_set_style_radius(queue_list, 0, 0);
    lv_list_add_text(queue_list, STR_LOADING);

    // Filament tab: AMS line, one row per slot, next-job check at the bottom.
    lbl_ams = make_label(tab_fil, &font_hu_14, 0, 0, 304);
    lv_obj_set_style_text_color(lbl_ams, lv_color_hex(0xA0A0A0), 0);
    lv_label_set_text(lbl_ams, STR_LOADING);
    fil_list = lv_obj_create(tab_fil);
    lv_obj_remove_style_all(fil_list);
    lv_obj_set_pos(fil_list, 0, 20);
    lv_obj_set_size(fil_list, 304, 118);
    lv_obj_set_flex_flow(fil_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(fil_list, 2, 0);
    lv_obj_set_scroll_dir(fil_list, LV_DIR_VER);
    lbl_next = make_label(tab_fil, &font_hu_14, 0, 142, 304);
    lv_obj_set_height(lbl_next, 18);  // one line; long names end with "..."

    // Toast: short feedback line on the top layer, auto-hides.
    toast = lv_label_create(lv_layer_top());
    lv_obj_set_width(toast, 300);
    lv_label_set_long_mode(toast, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_bg_opa(toast, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(toast, 10, 0);
    lv_obj_set_style_radius(toast, 8, 0);
    lv_obj_align(toast, LV_ALIGN_TOP_MID, 0, 4);  // over the header, never over the buttons
    lv_obj_add_flag(toast, LV_OBJ_FLAG_HIDDEN);
    toast_timer = lv_timer_create(toast_hide_cb, 3500, nullptr);
    lv_timer_pause(toast_timer);
}
