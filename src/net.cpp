// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 BenjaminCs - https://github.com/BenjaminCs/bambuddy-esp32s3-es3c28p-display

// Wi-Fi + Bambuddy REST client, running in its own FreeRTOS task on core 0.
//
// Polling schedule (all GET, all with the X-API-Key header):
//   every 60 s  GET /api/v1/printers/                         -> printer list
//   every  3 s  GET /api/v1/printers/{id}/status              -> live state per printer
//   every  6 s  GET /api/v1/queue/?status=pending&printer_id= -> pending jobs per printer
//   every 30 s  GET /api/v1/printers/{id}/inventory-remain    -> grams left per AMS slot
//   once per file GET /api/v1/archives/{id}/filament-requirements (or library/files/{id}/...)
//                -> grams per filament of the current print and of the next queued job
// Commands from the UI are executed immediately and trigger a forced refresh.
//
// The full status response is ~2.5 kB and the queue list ~1.6 kB per item, so every
// response is parsed through an ArduinoJson filter that keeps only the fields we show.

#include "net.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <algorithm>
#include <vector>

#include "certs.h"
#include "lwip/dns.h"
#include "secrets.h"
#include "ui_strings.h"

static const uint32_t PRINTERS_EVERY_MS = 60000;
static const uint32_t STATUS_EVERY_MS = 3000;
static const uint32_t QUEUE_EVERY_MS = 6000;
static const uint32_t INVENTORY_EVERY_MS = 30000;

static AppState g_state;          // written by the net task, guarded by g_lock
static SemaphoreHandle_t g_lock;
static QueueHandle_t g_cmds;      // UI -> net task
static QueueHandle_t g_results;   // net task -> UI

// One TLS client + one HTTPClient, reused with keep-alive. A fresh TLS handshake
// costs ~1 s on the ESP32-S3, so reuse matters at a 3 s poll interval.
#ifdef BAMBUDDY_HTTP_PORT
// Plain HTTP to a Bambuddy on the home LAN (opt-in in secrets.h). The API key is sent
// unencrypted, so use this only on a trusted home network.
static WiFiClient g_tls;
#else
static WiFiClientSecure g_tls;
#endif
static HTTPClient g_http;
static volatile uint32_t g_net_alive;  // millis() of the net task's last sign of life

static void set_error(const char *msg) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    if (strcmp(g_state.error, msg) != 0) {
        strlcpy(g_state.error, msg, sizeof(g_state.error));
        g_state.version++;
    }
    xSemaphoreGive(g_lock);
}

// Optional DNS override (DNS_SERVER_IP in secrets.h). Needed when the Bambuddy
// hostname only resolves to the LAN address on a local DNS (e.g. Pi-hole) and the
// router's DNS would return the public IP, which is unreachable from inside the
// LAN without NAT hairpinning. Both DNS slots are overwritten so lwIP never falls
// back to the DHCP-provided router DNS.
static void apply_dns_override() {
#ifdef DNS_SERVER_IP
    static const uint8_t ip[] = {DNS_SERVER_IP};
    ip_addr_t dns;
    // IP_ADDR4 is a macro that counts its arguments before DNS_SERVER_IP expands,
    // so the octets must go through an array.
    IP_ADDR4(&dns, ip[0], ip[1], ip[2], ip[3]);
    dns_setserver(0, &dns);
    dns_setserver(1, &dns);
#endif
}

// One API request. Returns the HTTP status, 0 on network/TLS failure, or -100 when a
// 2xx body could not be parsed. If `out` is given, the body is parsed into it
// (through `filter` if given); `raw_body` receives the unparsed body (used for
// error details).
#ifdef PERF_LOG
// Response times per request type, read and reset by net_perf_report().
static uint32_t s_api_n, s_api_sum, s_api_max, s_api_err;
TaskHandle_t g_net_task;
#endif

static int api_impl(const char *method, const String &path, JsonDocument *out, const JsonDocument *filter,
                    String *raw_body);

static int api(const char *method, const String &path, JsonDocument *out, const JsonDocument *filter,
               String *raw_body = nullptr) {
    g_net_alive = millis();  // a request takes at most ~15 s (connect 5 s + read 10 s)
#ifdef PERF_LOG
    uint32_t t = millis();
    int code = api_impl(method, path, out, filter, raw_body);
    uint32_t d = millis() - t;
    s_api_n++;
    s_api_sum += d;
    if (d > s_api_max) s_api_max = d;
    if (code < 200 || code >= 300) s_api_err++;
    return code;
#else
    return api_impl(method, path, out, filter, raw_body);
#endif
}

#ifdef PERF_LOG
static uint32_t s_wifi_drops;
void net_perf_report(char *out, size_t n) {
    snprintf(out, n, "rssi %d drops %lu | api %lu req avg %lu ms max %lu ms err %lu | net stack free %u",
             WiFi.status() == WL_CONNECTED ? (int)WiFi.RSSI() : 0, (unsigned long)s_wifi_drops, (unsigned long)s_api_n,
             (unsigned long)(s_api_n ? s_api_sum / s_api_n : 0), (unsigned long)s_api_max, (unsigned long)s_api_err,
             g_net_task ? (unsigned)uxTaskGetStackHighWaterMark(g_net_task) : 0);
    s_api_n = s_api_sum = s_api_max = s_api_err = 0;
}
#endif

static int api_impl(const char *method, const String &path, JsonDocument *out, const JsonDocument *filter,
                    String *raw_body) {
#ifdef BAMBUDDY_HTTP_PORT
    if (!g_http.begin(g_tls, BAMBUDDY_HOST, BAMBUDDY_HTTP_PORT, path, false)) return 0;
#else
    if (!g_http.begin(g_tls, BAMBUDDY_HOST, 443, path, true)) return 0;
#endif
    g_http.addHeader("X-API-Key", BAMBUDDY_API_KEY);
    g_http.addHeader("Accept", "application/json");
    // POSTs here have no body; Bambuddy's endpoints take parameters in the path/query.
    int code = g_http.sendRequest(method, (uint8_t *)nullptr, 0);
    if (code <= 0) {
        g_http.end();  // do not reuse a broken connection
        return 0;
    }
    // getString() handles chunked transfer encoding, which stream parsing would not.
    String body = g_http.getString();
    if (out) {
        DeserializationError err = filter ? deserializeJson(*out, body, DeserializationOption::Filter(*filter))
                                          : deserializeJson(*out, body);
        if (err && code < 300) code = -100;
    }
    if (raw_body) *raw_body = body;
    g_http.end();
    return code;
}

static void copy_str(char *dst, size_t n, JsonVariantConst v, const char *fallback = "") {
    strlcpy(dst, v.is<const char *>() ? v.as<const char *>() : fallback, n);
}

// Failures in a row before the screen shows an error instead of the last data.
// One slow or lost request (seen on this Wi-Fi) must not blank the screen.
static const int FAILS_BEFORE_ERROR = 3;

static bool fetch_printers(int *last_code) {
    JsonDocument filter;
    filter[0]["id"] = true;
    filter[0]["name"] = true;
    filter[0]["model"] = true;
    filter[0]["is_active"] = true;
    JsonDocument doc;
    int code = api("GET", "/api/v1/printers/", &doc, &filter);
    *last_code = code;
    if (code != 200) return false;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    int n = 0;
    for (JsonObjectConst p : doc.as<JsonArrayConst>()) {
        if (n >= MAX_PRINTERS) break;
        if (p["is_active"].is<bool>() && !p["is_active"].as<bool>()) continue;  // disabled in Bambuddy
        PrinterInfo &pi = g_state.printers[n];
        int id = p["id"] | 0;
        if (pi.id != id) {  // slot now holds a different printer: drop stale data
            memset(&pi, 0, sizeof(pi));
            g_state.queue_count[n] = 0;
        }
        pi.id = id;
        copy_str(pi.name, sizeof(pi.name), p["name"], STR_PRINTER);
        copy_str(pi.model, sizeof(pi.model), p["model"]);
        n++;
    }
    g_state.printer_count = n;
    g_state.api_ok = true;
    g_state.error[0] = 0;
    g_state.version++;
    xSemaphoreGive(g_lock);
    return true;
}

static void mark_api_down(int code) {
    set_error(code == 401 || code == 403 ? STR_ERR_API_KEY : STR_ERR_UNREACHABLE);
    xSemaphoreTake(g_lock, portMAX_DELAY);
    g_state.api_ok = false;
    g_state.version++;
    xSemaphoreGive(g_lock);
}

// Bambu ams_mapping: entry i = global tray id for slicer filament i+1, -1 = not used.
static int parse_map(JsonVariantConst v, int *out) {
    int n = 0;
    for (JsonVariantConst e : v.as<JsonArrayConst>()) {
        if (n >= MAX_NEEDS) break;
        out[n++] = e | -1;
    }
    return n;
}

// AMS slots from the status. The grams left (from the inventory) stay with the slot.
static void parse_ams(PrinterInfo &p, const JsonDocument &doc) {
    JsonVariantConst tn = doc["tray_now"];  // number or numeric string; 255 = none
    int now = tn.is<const char *>() ? atoi(tn.as<const char *>()) : (tn | -1);
    p.tray_now = (now >= 0 && now < 254) ? now : -1;

    SpoolSlot old[MAX_SLOTS];
    int old_n = p.slot_count;
    memcpy(old, p.slots, sizeof(old));
    p.slot_count = 0;
    p.ams_count = 0;
    p.ams_humidity = -1;
    for (JsonObjectConst a : doc["ams"].as<JsonArrayConst>()) {
        int ams_id = a["id"] | 0;
        if (p.ams_count++ == 0) {
            p.ams_humidity = a["humidity"] | -1;
            p.ams_temp = a["temp"] | 0.0f;
        }
        for (JsonObjectConst t : a["tray"].as<JsonArrayConst>()) {
            if (p.slot_count >= MAX_SLOTS) break;
            SpoolSlot &sl = p.slots[p.slot_count++];
            memset(&sl, 0, sizeof(sl));
            sl.gid = ams_id * 4 + (t["id"] | 0);
            sl.exists = t["exists"] | false;
            copy_str(sl.material, sizeof(sl.material), t["tray_type"]);
            sl.rgb = strtoul(t["tray_color"] | "000000FF", nullptr, 16) >> 8;  // RRGGBBAA
            sl.remain_g = -1;
            for (int i = 0; i < old_n; i++)
                if (old[i].gid == sl.gid) {
                    sl.remain_g = old[i].remain_g;
                    strlcpy(sl.color_name, old[i].color_name, sizeof(sl.color_name));
                }
        }
    }
}

static void fetch_status(int idx, int printer_id) {
    JsonDocument filter;
    for (const char *k : {"connected", "state", "subtask_name", "gcode_file", "progress", "remaining_time", "layer_num",
                          "total_layers", "temperatures", "awaiting_plate_clear"})
        filter[k] = true;
    filter["hms_errors"][0]["code"] = true;  // only the count is shown
    filter["tray_now"] = true;
    filter["current_archive_id"] = true;
    filter["current_plate_id"] = true;
    filter["ams_mapping"] = true;
    for (const char *k : {"id", "humidity", "temp"}) filter["ams"][0][k] = true;
    for (const char *k : {"id", "tray_color", "tray_type", "exists"}) filter["ams"][0]["tray"][0][k] = true;
    JsonDocument doc;
    int code = api("GET", "/api/v1/printers/" + String(printer_id) + "/status", &doc, &filter);

    static int fails[MAX_PRINTERS];
    static int fails_for[MAX_PRINTERS];  // printer id the counter belongs to
    if (fails_for[idx] != printer_id) fails_for[idx] = printer_id, fails[idx] = 0;
    fails[idx] = code == 200 ? 0 : fails[idx] + 1;
    xSemaphoreTake(g_lock, portMAX_DELAY);
    PrinterInfo &p = g_state.printers[idx];
    if (p.id == printer_id) {
        // Keep the last status through a few failed polls; report it only when it lasts.
        if (code == 200 || fails[idx] >= FAILS_BEFORE_ERROR) p.status_ok = code == 200;
        if (code == 200) {
            p.connected = doc["connected"] | false;
            copy_str(p.state, sizeof(p.state), doc["state"], "?");
            const char *job = doc["subtask_name"].is<const char *>() ? doc["subtask_name"].as<const char *>()
                                                                     : (doc["gcode_file"] | "");
            strlcpy(p.job, job, sizeof(p.job));
            p.progress = doc["progress"] | 0.0f;            // 0-100
            p.remaining_min = doc["remaining_time"] | 0;    // minutes (Bambu mc_remaining_time)
            p.layer = doc["layer_num"] | 0;
            p.total_layers = doc["total_layers"] | 0;
            JsonObjectConst t = doc["temperatures"];
            p.nozzle = t["nozzle"] | 0.0f;
            p.nozzle_target = t["nozzle_target"] | 0.0f;
            p.bed = t["bed"] | 0.0f;
            p.bed_target = t["bed_target"] | 0.0f;
            // True after a finished/failed print until someone confirms the plate is
            // empty; Bambuddy's scheduler will not start the next job before that.
            p.awaiting_plate_clear = doc["awaiting_plate_clear"] | false;
            p.hms_count = doc["hms_errors"].size();
            parse_ams(p, doc);
            p.archive_id = doc["current_archive_id"] | 0;
            p.plate_id = doc["current_plate_id"] | 0;
            p.ams_map_count = parse_map(doc["ams_mapping"], p.ams_map);
        }
        g_state.version++;
    }
    xSemaphoreGive(g_lock);
}

static void fetch_queue(int idx, int printer_id) {
    JsonDocument filter;
    for (const char *k : {"id", "position", "manual_start", "filament_short", "waiting_reason", "archive_name",
                          "library_file_name", "print_time_seconds", "filament_used_grams", "filament_type", "status",
                          "archive_id", "library_file_id", "plate_id", "ams_mapping"})
        filter[0][k] = true;
    JsonDocument doc;
    int code = api("GET", "/api/v1/queue/?status=pending&printer_id=" + String(printer_id), &doc, &filter);
    if (code != 200) return;

    std::vector<QueueItem> items;
    for (JsonObjectConst q : doc.as<JsonArrayConst>()) {
        if (strcmp(q["status"] | "", "pending") != 0) continue;
        QueueItem it = {};
        it.id = q["id"] | 0;
        it.position = q["position"] | 0;
        // Items come either from the archive or from the file library.
        const char *name = q["archive_name"].is<const char *>() ? q["archive_name"].as<const char *>()
                                                                : (q["library_file_name"] | STR_UNNAMED);
        strlcpy(it.name, name, sizeof(it.name));
        it.print_s = q["print_time_seconds"] | 0;
        it.grams = q["filament_used_grams"] | 0.0f;
        copy_str(it.filament, sizeof(it.filament), q["filament_type"]);
        it.manual_start = q["manual_start"] | false;
        it.filament_short = q["filament_short"] | false;
        copy_str(it.waiting, sizeof(it.waiting), q["waiting_reason"]);
        it.archive_id = q["archive_id"] | 0;
        it.library_id = q["library_file_id"] | 0;
        it.plate_id = q["plate_id"] | 0;
        it.ams_map_count = parse_map(q["ams_mapping"], it.ams_map);
        items.push_back(it);
    }
    // The API does not promise an order; show the queue in Bambuddy's position order.
    std::sort(items.begin(), items.end(),
              [](const QueueItem &a, const QueueItem &b) { return a.position < b.position; });
    int n = min((int)items.size(), MAX_QUEUE);

    xSemaphoreTake(g_lock, portMAX_DELAY);
    if (g_state.printers[idx].id == printer_id) {
        memcpy(g_state.queue[idx], items.data(), sizeof(QueueItem) * n);
        g_state.queue_count[idx] = n;
        g_state.version++;
    }
    xSemaphoreGive(g_lock);
}

static void fetch_inventory(int idx, int printer_id) {
    JsonDocument filter;
    filter["slot_materials"][0]["global_tray_id"] = true;
    filter["slot_materials"][0]["remaining_g"] = true;
    filter["slot_materials"][0]["spool"]["color_name"] = true;
    JsonDocument doc;
    int code = api("GET", "/api/v1/printers/" + String(printer_id) + "/inventory-remain", &doc, &filter);
    if (code != 200) return;

    xSemaphoreTake(g_lock, portMAX_DELAY);
    PrinterInfo &p = g_state.printers[idx];
    if (p.id == printer_id) {
        for (int i = 0; i < p.slot_count; i++) {
            SpoolSlot &sl = p.slots[i];
            sl.remain_g = -1;
            sl.color_name[0] = 0;
            for (JsonObjectConst m : doc["slot_materials"].as<JsonArrayConst>()) {
                if ((m["global_tray_id"] | -1) != sl.gid) continue;
                sl.remain_g = m["remaining_g"] | -1.0f;
                copy_str(sl.color_name, sizeof(sl.color_name), m["spool"]["color_name"]);
            }
        }
        g_state.version++;
    }
    xSemaphoreGive(g_lock);
}

// Filaments of a sliced file. Returns the count, -1 when Bambuddy has no data for the
// file, or -2 when the request failed (network, server error).
static int fetch_needs(bool library, int file_id, int plate_id, const int *map, int map_n, FilNeed *out) {
    JsonDocument filter;
    for (const char *k : {"slot_id", "type", "color", "used_grams"}) filter["filaments"][0][k] = true;
    JsonDocument doc;
    String path = String(library ? "/api/v1/library/files/" : "/api/v1/archives/") + file_id + "/filament-requirements";
    if (plate_id > 0) path += "?plate_id=" + String(plate_id);
    int code = api("GET", path, &doc, &filter);
    if (code <= 0 || code >= 500) return -2;  // network or server trouble: worth a retry
    if (code != 200) return -1;               // e.g. 404: the file has no filament data
    int n = 0;
    for (JsonObjectConst f : doc["filaments"].as<JsonArrayConst>()) {
        if (n >= MAX_NEEDS) break;
        FilNeed &fn = out[n];
        memset(&fn, 0, sizeof(fn));
        fn.slot_id = f["slot_id"] | 0;
        copy_str(fn.type, sizeof(fn.type), f["type"]);
        const char *c = f["color"] | "#000000";
        if (*c == '#') c++;
        char hex[7] = {0};
        strncpy(hex, c, 6);
        fn.rgb = strtoul(hex, nullptr, 16);
        fn.grams = f["used_grams"] | 0.0f;
        fn.gid = (fn.slot_id >= 1 && fn.slot_id <= map_n) ? map[fn.slot_id - 1] : -1;
        if (fn.gid >= 254) fn.gid = -1;  // external spool holder: not in the AMS
        if (fn.grams > 0) n++;
    }
    return n;
}

// The next job, like the UI picks it: the first item that waits for a manual start,
// else the first item.
static const QueueItem *next_item(int idx) {
    int qn = g_state.queue_count[idx];
    for (int i = 0; i < qn; i++)
        if (g_state.queue[idx][i].manual_start) return &g_state.queue[idx][i];
    return qn ? &g_state.queue[idx][0] : nullptr;
}

// Loads the filament needs of the current print and of the next job, once per file.
static void fetch_print_needs(int idx) {
    PrinterInfo &p = g_state.printers[idx];  // only this task writes the printer data
    FilNeed tmp[MAX_NEEDS];

    int archive = p.archive_id;
    if (archive != p.cur_need_archive) {
        int n = archive ? fetch_needs(false, archive, p.plate_id, p.ams_map, p.ams_map_count, tmp) : 0;
        if (n == -2) return;  // request failed: try again on the next round
        xSemaphoreTake(g_lock, portMAX_DELAY);
        p.cur_need_archive = archive;
        p.cur_need_count = n > 0 ? n : 0;
        memcpy(p.cur_need, tmp, sizeof(FilNeed) * p.cur_need_count);
        g_state.version++;
        xSemaphoreGive(g_lock);
    }

    const QueueItem *q = next_item(idx);
    int item = q ? q->id : 0;
    if (item != p.next_need_item) {
        int n = -1;
        if (q && (q->archive_id || q->library_id)) {
            n = fetch_needs(!q->archive_id, q->archive_id ? q->archive_id : q->library_id, q->plate_id, q->ams_map,
                            q->ams_map_count, tmp);
            if (n == -2) return;  // request failed: try again on the next round
        }
        xSemaphoreTake(g_lock, portMAX_DELAY);
        p.next_need_item = item;
        p.next_need_count = n;
        if (n > 0) memcpy(p.next_need, tmp, sizeof(FilNeed) * n);
        g_state.version++;
        xSemaphoreGive(g_lock);
    }
}

// FastAPI errors look like {"detail": "..."}; 409 filament errors carry an object instead.
static void error_detail(const String &body, char *out, size_t n) {
    JsonDocument doc;
    if (!deserializeJson(doc, body) && doc["detail"].is<const char *>())
        strlcpy(out, doc["detail"].as<const char *>(), n);
}

static void run_command(const Command &cmd) {
    CommandResult res = {};
    res.cmd = cmd;
    String pid = String(cmd.printer_id);
    String body;
    int code = 0;

    switch (cmd.type) {
        case CMD_PAUSE:  // needs the "control printer" key permission
            code = api("POST", "/api/v1/printers/" + pid + "/print/pause", nullptr, nullptr, &body);
            break;
        case CMD_RESUME:
            code = api("POST", "/api/v1/printers/" + pid + "/print/resume", nullptr, nullptr, &body);
            break;
        case CMD_STOP:
            code = api("POST", "/api/v1/printers/" + pid + "/print/stop", nullptr, nullptr, &body);
            break;
        case CMD_CLEAR_PLATE:  // Bambuddy-side flag only, nothing is sent to the printer
            code = api("POST", "/api/v1/printers/" + pid + "/clear-plate", nullptr, nullptr, &body);
            break;
        case CMD_CLEAR_AND_START:
            code = api("POST", "/api/v1/printers/" + pid + "/clear-plate", nullptr, nullptr, &body);
            // 400 = the printer was no longer waiting for the acknowledgement; the job can still start.
            if (code != 200 && code != 400) break;
            // fallthrough
        case CMD_START_ITEM:
            // Clears the item's manual_start flag; Bambuddy's scheduler then sends it to
            // the printer as soon as the printer is idle (needs the "queue" permission).
            // Returns 409 when the assigned spool looks too short, unless skipped.
            code = api("POST",
                       "/api/v1/queue/" + String(cmd.item_id) +
                           "/start?skip_filament_check=" + (cmd.skip_filament_check ? "true" : "false"),
                       nullptr, nullptr, &body);
            break;
    }

    res.http_code = code;
    if (code >= 300) error_detail(body, res.message, sizeof(res.message));
    xQueueSend(g_results, &res, 0);
}

static void net_task(void *) {
    uint32_t last_printers = 0, last_status = 0, last_queue = 0, last_inventory = 0;
    bool force = true;

    uint32_t wifi_lost_at = 0, last_rejoin = 0;
    int printer_fails = 0;

    for (;;) {
        g_net_alive = millis();
        bool connected = WiFi.status() == WL_CONNECTED;
        if (connected) {
            wifi_lost_at = 0;
        } else {
            uint32_t now = millis();
            if (!wifi_lost_at) wifi_lost_at = now ? now : 1;
            uint32_t down = now - wifi_lost_at;
            // The driver's auto-reconnect sometimes gives up (e.g. after the router
            // restarts). Rejoin actively; restart the board if that does not help.
            if (down > 30000 && now - last_rejoin > 30000) {
                last_rejoin = now;
                Serial.println("wifi: down for 30 s, rejoining");
                WiFi.disconnect();
                WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
            }
            if (down > 600000) {
                Serial.println("wifi: down for 10 min, restarting");
                ESP.restart();
            }
        }
        // Short drops (a few seconds) keep the last data on screen.
        bool wifi = connected || (g_state.wifi && millis() - wifi_lost_at < 10000);
        if (wifi != g_state.wifi) {
            xSemaphoreTake(g_lock, portMAX_DELAY);
            g_state.wifi = wifi;
            g_state.version++;
            xSemaphoreGive(g_lock);
            if (wifi) {
                apply_dns_override();
                force = true;
            }
        }
        if (!connected) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        // Waiting on the command queue doubles as the loop's idle delay.
        Command cmd;
        if (xQueueReceive(g_cmds, &cmd, pdMS_TO_TICKS(100)) == pdTRUE) {
            run_command(cmd);
            force = true;
            continue;
        }

        uint32_t now = millis();
        if (force || !g_state.api_ok || printer_fails || now - last_printers > PRINTERS_EVERY_MS) {
            int code = 0;
            bool ok = fetch_printers(&code);
            last_printers = now;
            printer_fails = ok ? 0 : printer_fails + 1;
            if (!ok) {
                if (printer_fails >= FAILS_BEFORE_ERROR) mark_api_down(code);
                vTaskDelay(pdMS_TO_TICKS(3000));  // back off while Bambuddy does not answer
                continue;
            }
        }

        // Only this task writes the printer list, so reading it without the lock is safe here.
        int count = g_state.printer_count;
        if (force || now - last_status > STATUS_EVERY_MS) {
            for (int i = 0; i < count; i++) fetch_status(i, g_state.printers[i].id);
            last_status = millis();
        }
        if (force || now - last_queue > QUEUE_EVERY_MS) {
            for (int i = 0; i < count; i++) {
                fetch_queue(i, g_state.printers[i].id);
                fetch_print_needs(i);
            }
            last_queue = millis();
        }
        if (force || now - last_inventory > INVENTORY_EVERY_MS) {
            for (int i = 0; i < count; i++) fetch_inventory(i, g_state.printers[i].id);
            last_inventory = millis();
        }
        force = false;
    }
}

void net_begin() {
    g_lock = xSemaphoreCreateMutex();
    g_cmds = xQueueCreate(4, sizeof(Command));
    g_results = xQueueCreate(4, sizeof(CommandResult));

    // Certificate validation against the bundled roots (src/certs.h). Do not replace
    // this with setInsecure(): the API key would then go to anyone who can spoof DNS.
#ifndef BAMBUDDY_HTTP_PORT
    g_tls.setCACert(ROOT_CA_PEM);
#endif
    g_http.setReuse(true);
    g_http.setTimeout(10000);
    g_http.setConnectTimeout(5000);

    WiFi.mode(WIFI_STA);  // the ESP32-S3 only supports 2.4 GHz networks
    WiFi.setHostname(DEVICE_HOSTNAME);
    WiFi.setAutoReconnect(true);
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t) { apply_dns_override(); }, ARDUINO_EVENT_WIFI_STA_GOT_IP);
#ifdef PERF_LOG
    WiFi.onEvent([](WiFiEvent_t, WiFiEventInfo_t info) {
        s_wifi_drops++;
        Serial.printf("wifi: disconnected, reason %d\n", info.wifi_sta_disconnected.reason);
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
#endif
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    // 16 kB stack: TLS + JSON parsing need more than the default 8 kB.
#ifdef PERF_LOG
    xTaskCreatePinnedToCore(net_task, "net", 16384, nullptr, 1, &g_net_task, 0);
#else
    xTaskCreatePinnedToCore(net_task, "net", 16384, nullptr, 1, nullptr, 0);
#endif
}

bool net_snapshot(AppState &out, uint32_t last_version) {
    xSemaphoreTake(g_lock, portMAX_DELAY);
    bool changed = g_state.version != last_version;
    if (changed) out = g_state;
    xSemaphoreGive(g_lock);
    return changed;
}

void net_send(const Command &cmd) { xQueueSend(g_cmds, &cmd, 0); }

bool net_poll_result(CommandResult &out) { return xQueueReceive(g_results, &out, 0) == pdTRUE; }

uint32_t net_alive_age_ms() { return g_net_alive ? millis() - g_net_alive : 0; }
