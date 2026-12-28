#include "http.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <ctype.h>
#include <strings.h>
#include <time.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_flash.h"
#include "esp_rom_md5.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cJSON.h"

#include "config.h"
#include "net.h"
#include "display.h"
#include "brightness.h"
#include "mqtt_pub.h"
#include "evlog.h"
#include "telemetry.h"
#include "clockrtc.h"

static const char *TAG = "http";

// IMPORTANT, and the reason this file was rewritten once already: every key
// and unit below is dictated by ../../../app/lib/services/clock_api.dart, which
// is already shipped to phones and published. That file is the specification;
// this one conforms to it. Renaming anything here to read more nicely breaks a
// released app silently -- the app falls back to defaults for keys it can't
// find, and hard-throws on a type it doesn't expect. Check clock_api.dart
// before touching any string literal in this file.

static const char *k_unauthorized = "{\"error\":\"unauthorized\"}";

static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------------------
// Auth: X-Auth-Token against config's api_token. Empty token means the device
// is deliberately open (no PIN set yet) -- same rule as the ESP8266 build.
// ---------------------------------------------------------------------------
static bool auth_ok(httpd_req_t *req)
{
    clock_config_t cfg;
    config_get(&cfg);
    if (cfg.api_token[0] == '\0') return true;

    char hdr[32] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Auth-Token", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    // No early exit on first mismatch, per the README security checklist.
    size_t la = strlen(hdr), lb = strlen(cfg.api_token);
    if (la != lb) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < la; i++) diff |= (uint8_t)(hdr[i] ^ cfg.api_token[i]);
    return diff == 0;
}

static esp_err_t send_unauthorized(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, k_unauthorized);
}

static esp_err_t send_json(httpd_req_t *req, cJSON *doc)
{
    char *out = cJSON_PrintUnformatted(doc);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out ? out : "{}");
    cJSON_free(out);
    cJSON_Delete(doc);
    return err;
}

static esp_err_t send_bad_request(httpd_req_t *req, const char *msg)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    char buf[96];
    snprintf(buf, sizeof(buf), "{\"error\":\"%s\"}", msg);
    return httpd_resp_sendstr(req, buf);
}

// ---------------------------------------------------------------------------
// Fixed-buffer JSON writer -- used for /api/state, the app's highest-
// frequency poll (~4s while Home is foregrounded). cJSON allocates one heap
// block per key/value node and frees the whole tree on send; on an ~114KB
// free-heap board that churn is a real, measured fragmentation source (see
// c3-port-state memory). This writer does zero heap allocation: one stack
// buffer, snprintf appends. Only used where the request rate justifies it --
// low-frequency endpoints stay on cJSON, which is clearer to read and edit.
// ---------------------------------------------------------------------------
struct json_writer {
    char *buf;
    size_t cap;
    size_t len;
    bool first;
};

static void jw_init(json_writer *w, char *buf, size_t cap)
{
    w->buf = buf; w->cap = cap; w->len = 0; w->first = true;
    w->buf[0] = '{'; w->len = 1;
}

static void jw_comma(json_writer *w)
{
    if (!w->first && w->len < w->cap - 1) w->buf[w->len++] = ',';
    w->first = false;
}

// Minimal JSON string escaping -- sufficient for the printable ASCII this
// firmware ever puts in these fields (task names, ISO timestamps, partition
// labels). Not a general-purpose escaper.
static void jw_escaped(json_writer *w, const char *s)
{
    while (*s && w->len < w->cap - 2) {
        char c = *s++;
        if (c == '"' || c == '\\') {
            if (w->len >= w->cap - 3) break;
            w->buf[w->len++] = '\\';
        }
        w->buf[w->len++] = c;
    }
}

static void jw_str(json_writer *w, const char *key, const char *val)
{
    jw_comma(w);
    w->len += snprintf(w->buf + w->len, w->cap - w->len, "\"%s\":\"", key);
    jw_escaped(w, val);
    if (w->len < w->cap - 1) w->buf[w->len++] = '"';
}

static void jw_num(json_writer *w, const char *key, double val)
{
    jw_comma(w);
    w->len += snprintf(w->buf + w->len, w->cap - w->len, "\"%s\":%g", key, val);
}

static void jw_int(json_writer *w, const char *key, long long val)
{
    jw_comma(w);
    w->len += snprintf(w->buf + w->len, w->cap - w->len, "\"%s\":%lld", key, val);
}

static void jw_bool(json_writer *w, const char *key, bool val)
{
    jw_comma(w);
    w->len += snprintf(w->buf + w->len, w->cap - w->len, "\"%s\":%s", key, val ? "true" : "false");
}

static esp_err_t jw_send(httpd_req_t *req, json_writer *w)
{
    if (w->len < w->cap - 1) w->buf[w->len++] = '}';
    w->buf[w->len < w->cap ? w->len : w->cap - 1] = '\0';
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, w->buf, w->len);
}

// Returns an object (empty for a zero-length body, which several endpoints
// accept), or NULL if the body was oversized or malformed.
#define MAX_BODY_LEN 4096
static cJSON *read_json_body(httpd_req_t *req)
{
    if (req->content_len == 0) return cJSON_CreateObject();
    if (req->content_len > MAX_BODY_LEN) return nullptr;

    char *buf = (char *)malloc(req->content_len + 1);
    if (!buf) return nullptr;

    size_t received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) { free(buf); return nullptr; }
        received += r;
    }
    buf[received] = '\0';
    cJSON *doc = cJSON_Parse(buf);
    free(buf);
    return doc;
}

// ---------------------------------------------------------------------------
// GET /api/info -- unauthenticated, so the app can probe whether a host is a
// Clockwise clock at all and learn whether it needs a PIN.
// ---------------------------------------------------------------------------

// The app types lastResetReason as String?, matching ESP.getResetReason().
// Sending the raw enum as a number makes the app's `as String?` cast throw and
// breaks the whole info parse -- so this maps to comparable wording.
static const char *reset_reason_str(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Power on";
    case ESP_RST_EXT:      return "External reset";
    case ESP_RST_SW:       return "Software reset";
    case ESP_RST_PANIC:    return "Exception";
    case ESP_RST_INT_WDT:  return "Hardware Watchdog";
    case ESP_RST_TASK_WDT: return "Software Watchdog";
    case ESP_RST_WDT:      return "Watchdog";
    case ESP_RST_BROWNOUT: return "Brownout";
    case ESP_RST_DEEPSLEEP:return "Deep sleep wake";
    case ESP_RST_SDIO:     return "SDIO reset";
    // Added in newer IDF. Without these the common development case -- a reset
    // over USB-Serial-JTAG -- reported as "Unknown", which reads like a fault.
    // Two of them are real diagnostics worth naming rather than swallowing:
    // a power glitch is exactly the kind of supply problem behind the random-segment fault,
    // and a CPU lockup is a double exception, not an ordinary crash.
    case ESP_RST_USB:        return "USB reset";
    case ESP_RST_JTAG:       return "JTAG reset";
    case ESP_RST_EFUSE:      return "eFuse error";
    case ESP_RST_PWR_GLITCH: return "Power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default:                 return "Unknown";
    }
}

static void chip_id_hex(char *out, size_t cap)
{
    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    // The ESP8266 reported a 24-bit chip id; the low three MAC bytes are the
    // closest equivalent and keep the app's device key a short hex string.
    snprintf(out, cap, "%02x%02x%02x", mac[3], mac[4], mac[5]);
}

static esp_err_t h_info(httpd_req_t *req)
{
    clock_config_t cfg;
    config_get(&cfg);
    const esp_app_desc_t *desc = esp_app_get_description();
    net_status_t net;
    net_get_status(&net);

    char chip_id[16];
    chip_id_hex(chip_id, sizeof(chip_id));

    const esp_partition_t *running = esp_ota_get_running_partition();
    uint32_t flash_size = 0;
    esp_flash_get_size(NULL, &flash_size);

    cJSON *doc = cJSON_CreateObject();
    cJSON_AddStringToObject(doc, "name", cfg.device_name);
    cJSON_AddStringToObject(doc, "fw", desc->version);
    cJSON_AddStringToObject(doc, "ip", net.ip);
    cJSON_AddStringToObject(doc, "chipId", chip_id);
    cJSON_AddBoolToObject(doc, "authRequired", cfg.api_token[0] != '\0');
    cJSON_AddStringToObject(doc, "lastResetReason", reset_reason_str());
    cJSON_AddNumberToObject(doc, "cpuFreqMHz", CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    cJSON_AddNumberToObject(doc, "sketchSize", running ? running->size : 0);
    cJSON_AddNumberToObject(doc, "freeSketchSpace",
                            esp_ota_get_next_update_partition(nullptr)
                                ? esp_ota_get_next_update_partition(nullptr)->size : 0);
    cJSON_AddNumberToObject(doc, "flashChipSize", flash_size);
    return send_json(req, doc);
}

// ---------------------------------------------------------------------------
// GET /api/state -- the app's ~4s poll while Home is foregrounded.
// ---------------------------------------------------------------------------

// The clock's own UTC offset with DST already resolved, so the app can judge
// drift without keeping its own copy of the zone.
static double tz_offset_hours(void)
{
    time_t now = time(nullptr);
    struct tm lt, gt;
    localtime_r(&now, &lt);
    gmtime_r(&now, &gt);
    double diff = difftime(mktime(&lt), mktime(&gt));
    return diff / 3600.0;
}

static esp_err_t h_state(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);

    net_status_t net;
    net_get_status(&net);
    multi_heap_info_t heap;
    heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    char buf[768];
    json_writer w;
    jw_init(&w, buf, sizeof(buf));

    // Read straight off the SD3078, same as the ESP8266 -- so this is the
    // clock's own idea of the time, not the phone's and not the network's,
    // which is what makes drift or a failed sync actually visible.
    if (clockrtc_present() || net.time_valid) {
        time_t now = time(nullptr);
        struct tm tmv;
        localtime_r(&now, &tmv);
        // strftime rather than snprintf: same output, and the compiler can't
        // prove an int-typed tm field fits a fixed buffer, so the printf form
        // trips -Werror=format-truncation.
        char t[16], d[16];
        strftime(t, sizeof(t), "%H:%M:%S", &tmv);
        strftime(d, sizeof(d), "%Y-%m-%d", &tmv);
        jw_str(&w, "time", t);
        jw_str(&w, "date", d);
        jw_int(&w, "dow", tmv.tm_wday);   // 0=Sun..6=Sat
        // rtcOk answers "is the time this clock reports trustworthy", which is
        // how the app uses it -- it hides the clock face when this is false.
        //
        // On the ESP8266 that is the same question as "did the RTC chip
        // answer", because the RTC is its only time source. The C3 has two, so
        // the questions came apart, and reporting the chip's state here meant a
        // clock with no RTC fitted sent a valid NTP-synced time and flagged it
        // as untrustworthy in the same breath. The app duly hid the clock face.
        jw_bool(&w, "rtcOk", true);
    } else {
        jw_bool(&w, "rtcOk", false);
    }
    // The chip's own state, separately, because "no RTC fitted or it has
    // failed" is worth knowing on its own: such a clock keeps perfect time
    // until the power goes out, then comes back blank until WiFi returns.
    jw_bool(&w, "rtcPresent", clockrtc_present());
    jw_int(&w, "brightness", brightness_get_pct());
    float sun_elev; int sun_pct;
    if (brightness_sun_elevation(&sun_elev)) jw_num(&w, "sunElev", sun_elev);
    if (brightness_sun_pct(&sun_pct)) jw_int(&w, "sunPct", sun_pct);
    // Whether the brightness floor is being driven from outside right now, and
    // whether whoever was driving it has gone quiet. The app needs both: with
    // only minEnabled to go on, "on but nothing steering it" -- the state every
    // clock is in after a reboot -- looks identical to "working".
    jw_bool(&w, "minFollowing", brightness_floor_following());
    jw_bool(&w, "minStale", brightness_floor_stale());
    jw_str(&w, "lastSync", net.last_sync);
    jw_int(&w, "rssi", net.rssi);
    // How many times the link has dropped since boot. Tracked since the net
    // component was written, but only ever printed to the serial log -- which
    // is exactly where a diagnostic is least useful, since the whole point of
    // it is answering "why did the clock go quiet last night" after the fact.
    // RSSI is a snapshot; this is the history, and it takes both to tell "too
    // far from the router" apart from "the router keeps restarting".
    jw_int(&w, "disconnects", net.disconnects);
    // MINUTES. The ESP8266 sends millis()/60000 and the app names the field
    // uptimeMinutes -- seconds here would read 60x high.
    jw_int(&w, "uptime", (long long)(esp_timer_get_time() / 60000000ULL));
    jw_bool(&w, "mqttConnected", mqtt_is_connected());
    jw_bool(&w, "manualMode", display_manual_active());

    jw_int(&w, "freeHeap", heap.total_free_bytes);
    jw_int(&w, "maxFreeBlock", heap.largest_free_block);
    // Derived the same way the ESP8266 SDK derives it: how much of the free
    // heap is unusable because it isn't contiguous.
    int frag = 0;
    if (heap.total_free_bytes > 0) {
        frag = 100 - (int)((heap.largest_free_block * 100) / heap.total_free_bytes);
        if (frag < 0) frag = 0;
    }
    jw_int(&w, "heapFragPct", frag);
    // loopHz is deliberately absent: there is no loop() on this port, and
    // inventing a number for a metric that measures something which no longer
    // exists would be worse than the app showing nothing.

    // Board health beyond what the ESP8266 could report. These are additions
    // to the contract, not changes to it -- the app ignores keys it doesn't
    // know, so an older app is unaffected and a newer one can show them.
    telemetry_t tel;
    telemetry_get(&tel);
    if (tel.temp_valid) jw_num(&w, "cpuTempC", tel.temp_c);
    if (tel.cpu_valid)  jw_num(&w, "cpuPct", tel.cpu_pct);
    jw_int(&w, "minFreeHeap", tel.min_free_heap);
    jw_int(&w, "taskCount", tel.task_count);
    if (tel.tightest_task[0]) {
        jw_str(&w, "tightestStackTask", tel.tightest_task);
        jw_int(&w, "tightestStackFree", tel.tightest_stack_free);
    }
    jw_str(&w, "otaSlot", tel.running_partition);
    jw_bool(&w, "otaPendingVerify", tel.pending_verify);

    jw_num(&w, "tzOff", tz_offset_hours());
    return jw_send(req, &w);
}

// Civil day number (days since 1970-01-01), Howard Hinnant's algorithm --
// TZ-independent integer day math, no libc date functions involved. Used
// only to anchor the auto-reboot schedule.
static int32_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int32_t)(era * 146097 + (int64_t)doe - 719468);
}

// Inverse of days_from_civil -- so the app can be told the actual calendar
// date the auto-reboot schedule will next fire on, instead of just "every
// N days" with no visible anchor.
static void civil_from_days(int32_t z, int *y, int *m, int *d)
{
    int64_t zz = (int64_t)z + 719468;
    int64_t era = (zz >= 0 ? zz : zz - 146096) / 146097;
    unsigned doe = (unsigned)(zz - era * 146097);
    unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    int64_t yr = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
    unsigned mp = (5*doy + 2)/153;
    *d = (int)(doy - (153*mp+2)/5 + 1);
    *m = (int)(mp + (mp < 10 ? 3 : -9));
    *y = (int)(yr + (*m <= 2));
}

// ---------------------------------------------------------------------------
// GET/POST /api/config
//
// Key names mirror the ESP8266's apiConfigGet()/applyConfigJson() exactly.
// Note what is NOT here: apiToken. That build never exposes the PIN over the
// API nor accepts it here (it is set through the setup portal), and neither
// does this one.
// ---------------------------------------------------------------------------
static esp_err_t h_config_get(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    clock_config_t cfg;
    config_get(&cfg);

    char buf[768];
    json_writer w;
    jw_init(&w, buf, sizeof(buf));
    jw_str(&w, "name", cfg.device_name);
    jw_str(&w, "mqttHost", cfg.mqtt_host);
    jw_int(&w, "mqttPort", cfg.mqtt_port);
    jw_str(&w, "mqttUser", cfg.mqtt_user);
    jw_int(&w, "full", cfg.full_pct);
    jw_int(&w, "dim", cfg.dim_pct);
    jw_int(&w, "night", cfg.night_pct);
    jw_num(&w, "nightStart", cfg.night_start);
    jw_num(&w, "nightEnd", cfg.night_end);
    jw_int(&w, "fade", cfg.fade_ms);
    jw_bool(&w, "sched", cfg.sched_enabled);
    jw_bool(&w, "autoSync", cfg.auto_sync);
    jw_bool(&w, "wifiPowerSave", cfg.wifi_power_save);
    jw_int(&w, "oeFreq", cfg.oe_freq_hz);
    jw_bool(&w, "logo", cfg.logo_on);
    jw_bool(&w, "zeroPad", cfg.zero_pad_min);
    jw_int(&w, "transition", cfg.transition_min);
    jw_int(&w, "gamma", cfg.gamma_x100);
    // dutyFloor existed only to work around the ESP8266's software PWM losing
    // the bottom of its range. Hardware PWM has no such floor, so 0 is not a
    // placeholder here -- it is the correct value.
    jw_int(&w, "dutyFloor", 0);
    jw_int(&w, "mode", cfg.mode);
    jw_num(&w, "lat", cfg.lat);
    jw_num(&w, "lon", cfg.lon);
    jw_num(&w, "sunDawn", cfg.sun_dawn_deg);
    jw_num(&w, "sunDusk", cfg.sun_dusk_deg);
    jw_num(&w, "sunLow", cfg.sun_dusk_deg);   // legacy alias
    jw_num(&w, "sunHigh", cfg.sun_high_deg);
    jw_int(&w, "sunFull", cfg.sun_full_pct);
    jw_int(&w, "sunNight", cfg.sun_night_pct);
    jw_bool(&w, "minEnabled", cfg.min_enabled);
    jw_int(&w, "minPct", cfg.min_pct);
    // Reported as the effective value, not the raw byte: 0 in the blob means
    // "unset" and behaves as 30, so echoing the 0 back would tell the app the
    // check is off when it isn't. See config.h.
    jw_int(&w, "minStaleMin", cfg.min_stale_min ? cfg.min_stale_min : 30);
    jw_int(&w, "manual", cfg.manual_pct);
    jw_str(&w, "tz", cfg.tz_posix);
    jw_int(&w, "wifiAlertOn", cfg.wifi_alert_on_s);
    jw_int(&w, "wifiAlertOff", cfg.wifi_alert_off_s);
    // Always false: the console is on native USB, entirely separate from any
    // UART a peripheral might use.
    jw_bool(&w, "serialDebug", false);
    jw_bool(&w, "autoReboot", cfg.auto_reboot_enabled);
    jw_int(&w, "autoRebootDays", cfg.auto_reboot_interval_days);
    jw_int(&w, "autoRebootHour", cfg.auto_reboot_hour);
    jw_int(&w, "autoRebootAnchor", cfg.auto_reboot_anchor_day);
    // So the app can actually tell you what day the schedule will fire,
    // instead of just "every N days" with no visible anchor.
    if (cfg.auto_reboot_enabled) {
        int ny, nm, nd;
        civil_from_days(cfg.auto_reboot_anchor_day + cfg.auto_reboot_interval_days, &ny, &nm, &nd);
        char nb[12];
        snprintf(nb, sizeof(nb), "%04d-%02d-%02d", ny, nm, nd);
        jw_str(&w, "autoRebootNext", nb);
    }
    return jw_send(req, &w);
}

static esp_err_t h_config_post(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    cJSON *doc = read_json_body(req);
    if (!doc) return send_bad_request(req, "bad json");

    // Re-arm the auto-reboot anchor to "today" whenever the schedule itself
    // is touched -- matches the ESP8266's cfg.autoRebootAnchorDay behavior:
    // without it, an uptime-based stand-in silently resets on every
    // incidental reboot (OTA, crash, power blip). Captured before
    // config_apply_json so the check isn't looking at values it just wrote.
    bool touches_reboot_schedule =
        cJSON_GetObjectItem(doc, "autoReboot") ||
        cJSON_GetObjectItem(doc, "autoRebootDays") ||
        cJSON_GetObjectItem(doc, "autoRebootHour");

    // Every other settings write (name, brightness curve, OTA...) already
    // gets an event-log entry through its own handler; ordinary /api/config
    // patches -- brightness targets, timezone, sun angles, appearance
    // toggles, OE frequency -- silently didn't, which read as "the change
    // didn't happen at all" even though it was persisting correctly.
    char changed[160];
    size_t off = 0;
    changed[0] = '\0';
    for (cJSON *item = doc->child; item; item = item->next) {
        if (!item->string) continue;
        int n = snprintf(changed + off, sizeof(changed) - off, "%s%s",
                          off ? "," : "", item->string);
        if (n <= 0 || (size_t)n >= sizeof(changed) - off) break;
        off += (size_t)n;
    }

    config_apply_json(doc);
    cJSON_Delete(doc);

    if (touches_reboot_schedule) {
        struct tm t;
        if (clockrtc_read(&t)) {
            clock_config_t cfg;
            config_get(&cfg);
            cfg.auto_reboot_anchor_day = days_from_civil(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
            config_set(&cfg);
        }
    }

    if (changed[0]) evlog_add("Settings changed: %s", changed);

    // A committed value supersedes whatever the slider was previewing; the
    // brightness task picks the new config up on its next tick.
    brightness_cancel_preview();
    // Applied live rather than on next boot -- the point of the setting is to
    // A/B it against cpuTempC without power-cycling between readings.
    net_apply_power_save();

    // OE frequency likewise applies immediately -- otherwise the app's
    // display-tuning field would need a reboot to actually take effect,
    // same class of bug as it not persisting at all before this fix.
    clock_config_t cfg;
    config_get(&cfg);
    display_set_oe_freq(cfg.oe_freq_hz);

    return h_config_get(req);
}

// ---------------------------------------------------------------------------
// POST /api/name, /api/brightness, /api/cmd
// ---------------------------------------------------------------------------
static esp_err_t send_ok(httpd_req_t *req)
{
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddBoolToObject(doc, "ok", true);
    return send_json(req, doc);
}

static esp_err_t h_name_post(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    cJSON *doc = read_json_body(req);
    if (!doc) return send_bad_request(req, "bad json");
    cJSON *v = cJSON_GetObjectItem(doc, "name");
    if (v && cJSON_IsString(v)) {
        clock_config_t cfg;
        config_get(&cfg);
        strlcpy(cfg.device_name, v->valuestring, sizeof(cfg.device_name));
        config_set(&cfg);
        evlog_add_stamped("renamed to %s", cfg.device_name);
    }
    cJSON_Delete(doc);
    return send_ok(req);
}

// Live preview while a slider is dragged: applied immediately, deliberately
// NOT persisted. The app persists the final value via POST /api/config.
static esp_err_t h_brightness_post(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    cJSON *doc = read_json_body(req);
    if (!doc) return send_bad_request(req, "bad json");
    cJSON *v = cJSON_GetObjectItem(doc, "v");
    if (v && cJSON_IsNumber(v)) {
        brightness_preview(clamp_i((int)v->valuedouble, 0, 100));
    }
    cJSON_Delete(doc);
    return send_ok(req);
}

static esp_err_t h_cmd_post(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    cJSON *doc = read_json_body(req);
    if (!doc) return send_bad_request(req, "bad json");
    cJSON *v = cJSON_GetObjectItem(doc, "cmd");
    bool reboot = v && cJSON_IsString(v) && strcmp(v->valuestring, "reboot") == 0;
    if (v && cJSON_IsString(v) && strcmp(v->valuestring, "sync") == 0) net_force_time_sync();
    cJSON_Delete(doc);

    esp_err_t err = send_ok(req);
    if (reboot) {
        evlog_add_stamped("reboot requested via API");
        config_flush();
        vTaskDelay(pdMS_TO_TICKS(200));   // let the response actually go out
        esp_restart();
    }
    return err;
}

// ---------------------------------------------------------------------------
// GET /api/log, POST /api/debugcmd
// ---------------------------------------------------------------------------
static esp_err_t h_log_get(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    static char lines[EVLOG_LINES][EVLOG_LINE_LEN];
    size_t n = evlog_get(lines, EVLOG_LINES);

    cJSON *doc = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(arr, cJSON_CreateString(lines[i]));
    cJSON_AddItemToObject(doc, "log", arr);
    return send_json(req, doc);
}

static esp_err_t h_debugcmd_post(httpd_req_t *req)
{
    if (!auth_ok(req)) return send_unauthorized(req);
    cJSON *doc = read_json_body(req);
    if (!doc) return send_bad_request(req, "bad json");
    cJSON *v = cJSON_GetObjectItem(doc, "cmd");
    const char *cmd = (v && cJSON_IsString(v)) ? v->valuestring : "";

    // A small, genuinely useful set rather than a stub. The ESP8266's console
    // command set was tied to that build's globals; these are the ones that
    // mean something on this port -- plus the manual/bring-up commands below,
    // ported from the ESP8266 build's runDebugCmd() for the same reason they
    // existed there: walking the physical shift-register chain output by
    // output, for someone building a segment map from scratch rather than
    // trusting one that's already been transcribed. Single-char/bare-number
    // syntax matches that build's console exactly, so it's the same muscle
    // memory either way -- checked before the word-command set below so
    // "n"/"p"/"c3" etc. don't need to be distinguished from "net"/"radar" by
    // anything smarter than length and exact match.
    // Bare '-' is the brightness-down command below, not a manual-pixel
    // attempt -- only a '-' actually followed by digits (a real negative
    // number) belongs here. The ESP8266's own parser doesn't make this
    // distinction, which makes its '-' case in the switch below dead code
    // (every "-" is consumed here first, parses as a negative int, and
    // returns "out of range" before the switch ever runs) -- not
    // reproducing that quirk.
    size_t len = strlen(cmd);
    char out[512];
    if (len > 0 && (isdigit((unsigned char)cmd[0]) ||
                    (cmd[0] == '-' && len > 1 && isdigit((unsigned char)cmd[1])))) {
        int idx = atoi(cmd);
        if (idx >= 0 && idx < DISPLAY_OUTPUTS) {
            display_manual_set_output(idx);
            snprintf(out, sizeof(out), "MANUAL out %d (chip %d, o %d)", idx, idx / 16, idx % 16);
        } else {
            snprintf(out, sizeof(out), "out of range (0-%d)", DISPLAY_OUTPUTS - 1);
        }
    } else if (len > 1 && cmd[0] == 'c' && isdigit((unsigned char)cmd[1])) {
        int chip = atoi(cmd + 1);
        if (chip >= 0 && chip < DISPLAY_CHIPS) {
            display_manual_add_chip(chip);
            snprintf(out, sizeof(out), "MANUAL chip %d ADDED (even outs on, %d-%d)",
                     chip, chip * 16, chip * 16 + 15);
        } else {
            snprintf(out, sizeof(out), "chip must be 0-%d", DISPLAY_CHIPS - 1);
        }
    } else if (strcmp(cmd, "n") == 0) {
        display_manual_step(1);
        snprintf(out, sizeof(out), "stepped forward");
    } else if (strcmp(cmd, "p") == 0) {
        display_manual_step(-1);
        snprintf(out, sizeof(out), "stepped back");
    } else if (strcmp(cmd, "x") == 0) {
        display_manual_clear();
        snprintf(out, sizeof(out), "manual display cleared");
    } else if (strcmp(cmd, "r") == 0) {
        display_manual_resume();
        snprintf(out, sizeof(out), "resumed normal display");
    } else if (strcmp(cmd, "g") == 0) {
        clock_config_t cfg;
        config_get(&cfg);
        cfg.logo_on = !cfg.logo_on;
        config_set(&cfg);
        config_flush();
        snprintf(out, sizeof(out), "logo LED -> %s", cfg.logo_on ? "ON" : "OFF");
    } else if (cmd[0] == 'a' && (len == 1 || cmd[1] == ' ')) {
        int on = -1, off = -1;
        sscanf(cmd, "a %d %d", &on, &off);
        if (on < 0 || on > 300 || off < 0 || off > 300) {
            snprintf(out, sizeof(out), "usage: a <on 0-300> <off 0-300>");
        } else {
            clock_config_t cfg;
            config_get(&cfg);
            cfg.wifi_alert_on_s = (uint16_t)on;
            cfg.wifi_alert_off_s = (uint16_t)off;
            config_set(&cfg);
            config_flush();
            snprintf(out, sizeof(out), "no-Con notice -> %ds/%ds (saved)", on, off);
        }
    } else if (cmd[0] == 'f' && len > 1 && isdigit((unsigned char)cmd[1])) {
        int hz = atoi(cmd + 1);
        if (display_set_oe_freq((uint32_t)hz)) {
            clock_config_t cfg;
            config_get(&cfg);
            cfg.oe_freq_hz = (uint32_t)hz;
            config_set(&cfg);
            config_flush();
            snprintf(out, sizeof(out), "OE freq -> %d Hz (saved)", hz);
        } else {
            snprintf(out, sizeof(out), "freq must be 100-40000");
        }
    } else if (strcmp(cmd, "w") == 0) {
        // Fixed reference value, same as the ESP8266's rtcSetKnown(): a
        // write/read round trip you can eyeball without needing to know
        // the real time -- 2026-12-25 22:09:30, Friday.
        struct tm t = {};
        t.tm_year = 126; t.tm_mon = 11; t.tm_mday = 25;
        t.tm_hour = 22; t.tm_min = 9; t.tm_sec = 30;
        t.tm_wday = 5;
        bool ok = clockrtc_write(&t);
        snprintf(out, sizeof(out), ok ? "RTC set to known value" : "RTC write failed");
    } else if (cmd[0] == 'u' && (len == 1 || cmd[1] == ' ')) {
        int yr = 0, mo = 0, dd = 0, h24 = 0, mn = 0, se = 0;
        int n = sscanf(cmd, "u %d %d %d %d %d %d", &yr, &mo, &dd, &h24, &mn, &se);
        if (n == 6 && yr >= 2000 && yr <= 2099 && mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31 &&
            h24 >= 0 && h24 <= 23 && mn >= 0 && mn <= 59 && se >= 0 && se <= 59) {
            struct tm t = {};
            t.tm_year = yr - 1900; t.tm_mon = mo - 1; t.tm_mday = dd;
            t.tm_hour = h24; t.tm_min = mn; t.tm_sec = se;
            // Sakamoto's method, same as clockrtc_read()'s own derivation --
            // clockrtc_write() takes tm_wday as given rather than computing
            // it, so a caller has to get this right.
            static const int tt[] = {0,3,2,5,0,3,5,1,4,6,2,4};
            int y = yr; if (mo < 3) y -= 1;
            t.tm_wday = (y + y/4 - y/100 + y/400 + tt[mo - 1] + dd) % 7;
            bool ok = clockrtc_write(&t);
            snprintf(out, sizeof(out), ok ? "RTC set to %04d-%02d-%02d %02d:%02d:%02d" : "RTC write failed",
                     yr, mo, dd, h24, mn, se);
        } else {
            snprintf(out, sizeof(out), "usage: u <year> <month> <day> <hour24> <min> <sec>");
        }
    } else if (strcmp(cmd, "s") == 0) {
        net_force_time_sync();
        snprintf(out, sizeof(out), "NTP sync requested (see log for result)");
    } else if (strcmp(cmd, "t") == 0) {
        struct tm t;
        if (clockrtc_read(&t)) {
            snprintf(out, sizeof(out), "%04d-%02d-%02d %02d:%02d:%02d (dow=%d)",
                     t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, t.tm_wday);
        } else {
            snprintf(out, sizeof(out), "RTC read fail");
        }
    } else if (strcmp(cmd, "v") == 0) {
        uint8_t r[7];
        if (clockrtc_read_raw(r)) {
            static const char *names[7] = {"sec", "min", "hour", "dow", "date", "mon", "yr"};
            int off = snprintf(out, sizeof(out), "RTC raw 00H-06H:");
            for (int i = 0; i < 7 && off < (int)sizeof(out); i++) {
                off += snprintf(out + off, sizeof(out) - off, " %s=%02Xh", names[i], r[i]);
            }
        } else {
            snprintf(out, sizeof(out), "RTC raw read fail");
        }
    } else if (strcmp(cmd, "l") == 0) {
        static bool s_verbose = false;
        s_verbose = !s_verbose;
        esp_log_level_set("*", s_verbose ? ESP_LOG_VERBOSE : ESP_LOG_INFO);
        snprintf(out, sizeof(out), "verbose log -> %s", s_verbose ? "ON" : "OFF");
    } else if (strcmp(cmd, "+") == 0 || strcmp(cmd, "-") == 0) {
        // Live-only, same as the ESP8266's: not persisted, resets on reboot
        // or the next real config change. brightness_preview() is what the
        // app's own live-drag slider uses too.
        int pct = (int)brightness_get_pct() + (strcmp(cmd, "+") == 0 ? 5 : -5);
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        brightness_preview(pct);
        snprintf(out, sizeof(out), "bright %d%% (live, not saved)", pct);
    } else if (strcmp(cmd, "help") == 0) {
        snprintf(out, sizeof(out),
                 "help, heap, tasks, net, version -- manual/bring-up: "
                 "<number>, c<chip 0-%d>, n/p, x, r -- other: g, a <on> <off>, "
                 "f <hz>, w, u <y m d h m s>, s, t, v, l, +/-",
                 DISPLAY_CHIPS - 1);
    } else if (strcmp(cmd, "heap") == 0) {
        multi_heap_info_t h;
        heap_caps_get_info(&h, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        snprintf(out, sizeof(out), "free=%u largest=%u min_ever=%u",
                 (unsigned)h.total_free_bytes, (unsigned)h.largest_free_block,
                 (unsigned)h.minimum_free_bytes);
    } else if (strcmp(cmd, "tasks") == 0) {
        snprintf(out, sizeof(out), "%u tasks running", (unsigned)uxTaskGetNumberOfTasks());
    } else if (strcmp(cmd, "net") == 0) {
        net_status_t n;
        net_get_status(&n);
        snprintf(out, sizeof(out), "connected=%d ip=%s rssi=%d drops=%u time_valid=%d",
                 n.connected, n.ip, n.rssi, (unsigned)n.disconnects, n.time_valid);
    } else if (strcmp(cmd, "version") == 0) {
        snprintf(out, sizeof(out), "%s", esp_app_get_description()->version);
    } else {
        snprintf(out, sizeof(out), "unknown command '%s' -- try 'help'", cmd);
    }
    cJSON_Delete(doc);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddStringToObject(res, "output", out);
    return send_json(req, res);
}

// ---------------------------------------------------------------------------
// POST /update -- OTA. HTTP Basic auth (admin:<api_token>), matching the
// ESP8266 build's httpUpdater so the same command keeps working:
//   curl -u "admin:<PIN>" -F "image=@firmware.bin" http://<ip>/update
// ---------------------------------------------------------------------------
static int b64_encode(const char *in, char *out, size_t out_cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(in), oi = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t n = (uint8_t)in[i] << 16;
        if (i + 1 < len) n |= (uint8_t)in[i + 1] << 8;
        if (i + 2 < len) n |= (uint8_t)in[i + 2];
        if (oi + 4 >= out_cap) break;
        out[oi++] = tbl[(n >> 18) & 0x3F];
        out[oi++] = tbl[(n >> 12) & 0x3F];
        out[oi++] = (i + 1 < len) ? tbl[(n >> 6) & 0x3F] : '=';
        out[oi++] = (i + 2 < len) ? tbl[n & 0x3F] : '=';
    }
    out[oi] = '\0';
    return (int)oi;
}

static bool basic_auth_ok(httpd_req_t *req)
{
    clock_config_t cfg;
    config_get(&cfg);
    if (cfg.api_token[0] == '\0') return true;

    char hdr[128];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) return false;
    // Both sides are known, so building the expected header and comparing is
    // simpler than decoding -- and avoids pulling in mbedtls for one string.
    char plain[48];
    snprintf(plain, sizeof(plain), "admin:%s", cfg.api_token);
    char b64[80];
    b64_encode(plain, b64, sizeof(b64));
    char expected[96];
    snprintf(expected, sizeof(expected), "Basic %s", b64);
    return strcmp(hdr, expected) == 0;
}

// Pulls the boundary token out of the Content-Type header. Everything about
// bounding the upload exactly depends on knowing it.
static bool multipart_boundary(httpd_req_t *req, char *out, size_t cap)
{
    char ctype[128];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ctype, sizeof(ctype)) != ESP_OK) return false;
    const char *b = strstr(ctype, "boundary=");
    if (!b) return false;
    b += 9;
    if (*b == '"') b++;
    size_t n = 0;
    while (b[n] && b[n] != '"' && b[n] != ';' && n + 1 < cap) { out[n] = b[n]; n++; }
    out[n] = '\0';
    return n > 0;
}

// Set for the duration of an upload -- see http_ota_in_progress()'s own doc
// for why the display task needs to know this. Not atomic: only ever
// written from this handler's own httpd worker thread, read from the
// display task, and a torn read of a bool has no consequence worse than
// "OtA" flickering one frame late.
static volatile bool s_ota_in_progress = false;
bool http_ota_in_progress(void) { return s_ota_in_progress; }

static esp_err_t h_update_post(httpd_req_t *req)
{
    if (!basic_auth_ok(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"clockwise\"");
        return httpd_resp_sendstr(req, "unauthorized");
    }

    char boundary[80];
    if (!multipart_boundary(req, boundary, sizeof(boundary))) {
        return send_bad_request(req, "not multipart");
    }

    const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
    if (!part) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "no OTA partition");
    }

    esp_ota_handle_t ota;
    if (esp_ota_begin(part, OTA_SIZE_UNKNOWN, &ota) != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "ota begin failed");
    }

    s_ota_in_progress = true;
    evlog_add_stamped("OTA upload started");

    // The body ends with "\r\n--<boundary>--\r\n". Knowing its exact length lets
    // the image be bounded precisely instead of letting the trailing boundary
    // spill into flash -- which an earlier revision did, on the grounds that
    // esp_ota_end() validates the image header anyway. That was true but sloppy,
    // and it makes an end-to-end checksum impossible, because the bytes written
    // would not be the bytes the uploader hashed.
    const int tail_len = (int)(strlen(boundary) + 8);   // \r\n-- + boundary + --\r\n
    int remaining = req->content_len;

    // The "md5" form field, if the uploader sent one. Same field name the
    // ESP8266's update server used, so the same curl command works unchanged.
    char expected_md5[40] = {0};

    md5_context_t md5;
    esp_rom_md5_init(&md5);

    static const char *hdr_end = "\r\n\r\n";
    char scan[1024];
    int scan_len = 0;
    bool past_headers = false;
    int image_written = 0;

    char buf[1024];
    while (remaining > 0) {
        int want = remaining < (int)sizeof(buf) ? remaining : (int)sizeof(buf);
        int r = httpd_req_recv(req, buf, want);
        if (r <= 0) {
            esp_ota_abort(ota);
            s_ota_in_progress = false;
            evlog_add_stamped("OTA rejected: connection lost");
            httpd_resp_set_status(req, "500 Internal Server Error");
            return httpd_resp_sendstr(req, "recv failed");
        }
        remaining -= r;

        char *data = buf;
        int len = r;

        if (!past_headers) {
            int copy = len < (int)(sizeof(scan) - scan_len) ? len : (int)(sizeof(scan) - scan_len);
            memcpy(scan + scan_len, data, copy);
            scan_len += copy;

            // If there's a separate "md5" field before the image field (the
            // documented -F "md5=..." -F "image=..." curl usage), its own
            // header block ends at the FIRST \r\n\r\n and the image field's
            // headers end at the SECOND -- everything between (the md5 hex
            // value, the next part's boundary line, and its own
            // Content-Disposition/Content-Type headers) belongs to neither
            // and must not be written into the image or hashed. An earlier
            // version of this loop treated the first \r\n\r\n as the start of
            // image data unconditionally, so with an md5 field present the
            // image partition -- and the hash -- always started with that
            // garbage prepended. Not a corrupted-transfer edge case: every
            // upload sent with the documented curl command failed exactly
            // this way, 100% of the time.
            char *m = (char *)memmem(scan, scan_len, "name=\"md5\"", 10);
            int need = m ? 2 : 1;
            char *found = nullptr;
            int seen = 0;
            for (int i = 0; i + 4 <= scan_len; i++) {
                if (memcmp(scan + i, hdr_end, 4) == 0) {
                    seen++;
                    if (seen == 1 && m) {
                        char *val = scan + i + 4;
                        int n = 0;
                        while (val + n < scan + scan_len && n < 32 &&
                               isxdigit((unsigned char)val[n])) n++;
                        if (n == 32) memcpy(expected_md5, val, 32);
                    }
                    if (seen == need) { found = scan + i; break; }
                }
            }
            if (!found) continue;

            past_headers = true;
            int consumed = (int)(found - scan) + 4;
            int leftover = scan_len - consumed;
            data = found + 4;
            len = leftover + (r - copy);
            if (r > copy) memmove(scan + scan_len, buf + copy, r - copy);   // keep contiguous
        }

        // Trim whatever of this chunk belongs to the trailing boundary.
        int writable = len;
        if (remaining < tail_len) {
            writable = len - (tail_len - remaining);
            if (writable < 0) writable = 0;
        }
        if (writable > 0) {
            esp_ota_write(ota, data, writable);
            esp_rom_md5_update(&md5, data, writable);
            image_written += writable;
        }
    }

    if (expected_md5[0]) {
        uint8_t digest[16];
        esp_rom_md5_final(digest, &md5);
        char got[33];
        for (int i = 0; i < 16; i++) snprintf(got + i * 2, 3, "%02x", digest[i]);
        // Case-insensitive: the field is hex either way.
        if (strcasecmp(got, expected_md5) != 0) {
            esp_ota_abort(ota);
            s_ota_in_progress = false;
            evlog_add_stamped("OTA rejected: md5 mismatch");
            httpd_resp_set_status(req, "400 Bad Request");
            return httpd_resp_sendstr(req, "md5 mismatch -- upload corrupted");
        }
    }

    esp_err_t err = esp_ota_end(ota);
    if (err != ESP_OK) {
        s_ota_in_progress = false;
        evlog_add_stamped("OTA rejected: invalid image");
        httpd_resp_set_status(req, err == ESP_ERR_OTA_VALIDATE_FAILED
                                   ? "400 Bad Request" : "500 Internal Server Error");
        return httpd_resp_sendstr(req, "ota end failed (image invalid)");
    }
    if (esp_ota_set_boot_partition(part) != ESP_OK) {
        s_ota_in_progress = false;
        evlog_add_stamped("OTA rejected: could not set boot partition");
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "set boot partition failed");
    }

    evlog_add_stamped("OTA applied (%d bytes), rebooting", image_written);
    s_ota_in_progress = false;
    httpd_resp_sendstr(req, "Update Success! Rebooting...");
    config_flush();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
    return ESP_OK;
}

// ---------------------------------------------------------------------------
esp_err_t http_init(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 20;
    // Threshold reads hold a worker for ~32 UART round-trips, and the app
    // allows 20s for them; the default 5s recv/send timeout would cut the
    // response off first.
    config.recv_wait_timeout = 30;
    config.send_wait_timeout = 30;
    config.stack_size = 8192;   // JSON build + OTA buffers live on this stack

    httpd_handle_t server = nullptr;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) return err;

    static const httpd_uri_t routes[] = {
        { "/api/info",                     HTTP_GET,  h_info,                        nullptr },
        { "/api/state",                    HTTP_GET,  h_state,                       nullptr },
        { "/api/config",                   HTTP_GET,  h_config_get,                  nullptr },
        { "/api/config",                   HTTP_POST, h_config_post,                 nullptr },
        { "/api/name",                     HTTP_POST, h_name_post,                   nullptr },
        { "/api/brightness",               HTTP_POST, h_brightness_post,             nullptr },
        { "/api/cmd",                      HTTP_POST, h_cmd_post,                    nullptr },
        { "/api/log",                      HTTP_GET,  h_log_get,                     nullptr },
        { "/api/debugcmd",                 HTTP_POST, h_debugcmd_post,               nullptr },
        { "/update",                       HTTP_POST, h_update_post,                 nullptr },
    };
    for (auto &r : routes) {
        err = httpd_register_uri_handler(server, &r);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s failed: %s", r.uri, esp_err_to_name(err));
            return err;
        }
    }

    evlog_add_stamped("boot: %s (%s)", esp_app_get_description()->version, reset_reason_str());
    ESP_LOGI(TAG, "listening on :80, %d routes", (int)(sizeof(routes) / sizeof(routes[0])));
    return ESP_OK;
}
