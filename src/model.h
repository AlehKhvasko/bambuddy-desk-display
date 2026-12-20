// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 BenjaminCs - https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display

#pragma once

// Data shared between the network task and the UI. Plain structs with fixed-size
// strings, so the whole state can be copied under a mutex without heap allocation.

#include <Arduino.h>

#define MAX_PRINTERS 4   // header buttons get too narrow beyond this on 320 px
#define MAX_QUEUE    12  // pending jobs kept per printer
#define MAX_SLOTS    8   // AMS slots kept per printer (2 AMS units)

// One AMS slot. Colour and material come from the printer status; the grams left
// come from Bambuddy's spool inventory (GET /printers/{id}/inventory-remain).
struct SpoolSlot {
    int gid;             // Bambu global tray id: ams_id * 4 + tray_id
    bool exists;         // a spool is in the slot
    char material[12];   // PLA, PETG...
    char color_name[24]; // from the inventory; empty when no spool is assigned
    uint32_t rgb;        // 0xRRGGBB
    float remain_g;      // grams left; < 0 = not known
};

#define MAX_NEEDS 8  // filaments of one print that the display checks

// One filament a print needs, from Bambuddy's filament-requirements (the sliced 3MF).
struct FilNeed {
    int slot_id;     // filament number in the slicer (1-based)
    char type[12];   // PLA, PETG...
    uint32_t rgb;    // colour in the slicer, 0xRRGGBB
    float grams;     // grams for the whole print
    int gid;         // AMS global tray id from the job's ams_mapping; < 0 = match by type and colour
};

struct PrinterInfo {
    int id;  // Bambuddy printer id
    char name[40];
    char model[24];
    bool status_ok;  // last /status request succeeded
    bool connected;  // Bambuddy is connected to the printer (MQTT)
    char state[16];  // Bambu gcode_state: IDLE, PREPARE, RUNNING, PAUSE, FINISH, FAILED…
    char job[64];
    float progress;  // 0-100
    int remaining_min;
    int layer;
    int total_layers;
    float nozzle, nozzle_target;
    float bed, bed_target;
    bool awaiting_plate_clear;
    int hms_count;  // active HMS (printer health) errors
    int ams_count;
    int ams_humidity;  // % of the first AMS; < 0 = no AMS
    float ams_temp;
    int tray_now;      // global tray id that feeds the nozzle now; < 0 = none
    int slot_count;
    SpoolSlot slots[MAX_SLOTS];
    // The print that runs now. Bambuddy knows its filaments only when it has the
    // file (archive), e.g. after "Send > External" or a print from Bambuddy's queue.
    int archive_id;  // 0 = Bambuddy has no file for this print
    int plate_id;
    int ams_map[MAX_NEEDS];  // slicer filament i+1 -> global tray id; -1 = not used
    int ams_map_count;
    int cur_need_archive;  // the archive cur_need belongs to
    int cur_need_count;
    FilNeed cur_need[MAX_NEEDS];
    // The next queued job (the one "Start next" would start).
    int next_need_item;  // queue item id that next_need belongs to; 0 = none
    int next_need_count; // -1 = Bambuddy had no data
    FilNeed next_need[MAX_NEEDS];
};

struct QueueItem {
    int id;  // Bambuddy queue item id
    int position;
    char name[64];
    int print_s;  // estimated print time, seconds
    float grams;
    char filament[12];
    bool manual_start;    // waits for someone to press Start
    bool filament_short;  // Bambuddy thinks the assigned spool is too short
    char waiting[64];     // Bambuddy's reason why it has not started yet
    int archive_id;       // file source: archive or library file (one of them is set)
    int library_id;
    int plate_id;
    int ams_map[MAX_NEEDS];
    int ams_map_count;
};

struct AppState {
    bool wifi;
    bool api_ok;
    char error[96];
    int printer_count;
    PrinterInfo printers[MAX_PRINTERS];
    int queue_count[MAX_PRINTERS];
    QueueItem queue[MAX_PRINTERS][MAX_QUEUE];
    uint32_t version;  // incremented on every change; the UI redraws when it moves
};

enum CmdType {
    CMD_PAUSE,
    CMD_RESUME,
    CMD_STOP,
    CMD_CLEAR_PLATE,
    CMD_START_ITEM,
    CMD_CLEAR_AND_START,  // acknowledge an empty plate, then start a queue item
};

struct Command {
    CmdType type;
    int printer_id;
    int item_id;               // queue item id (start commands only)
    bool skip_filament_check;  // set when the user confirmed "start anyway" after a 409
};

struct CommandResult {
    Command cmd;
    int http_code;  // 0 = network/TLS failure
    char message[128];  // Bambuddy's error detail, if any
};
