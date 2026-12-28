#include "mqtt_pub.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_app_desc.h"
#include "mqtt_client.h"
#include "cJSON.h"

#include "brightness.h"
#include "config.h"
#include "net.h"
#include "clockrtc.h"
#include <time.h>

static const char *TAG = "mqtt";

static esp_mqtt_client_handle_t s_client = nullptr;
static bool s_connected = false;
static char s_base[32];          // "clockwise_<chipid>", built once
static bool s_discovery_sent = false;

// ---------------------------------------------------------------------------
// Small buffers built with snprintf, not cJSON/String -- the ESP8266 build
// learned the hard way that per-message heap allocation is
// what turns a broker reconnect burst into fragmentation. Discovery payloads
// especially: 18 of them can fire back-to-back right after connect.
// ---------------------------------------------------------------------------

// Namespaced under this device's own chip-id base -- a bare "clock/<suffix>"
// (the original scheme) collides the moment a second Clockwise board is on
// the same broker: both would publish/subscribe the identical topic, so
// each one's state overwrites the other's and a command lands on both at
// once. s_base is also reused as the MQTT client ID and discovery obj_id
// below, for the same reason -- see mqtt_init()/mqtt_task()/
// publish_discovery_entity()'s own comments.
static void topic(char *out, size_t cap, const char *suffix)
{
    snprintf(out, cap, "clock/%s/%s", s_base, suffix);
}

static void publish(const char *suffix, const char *payload, bool retain)
{
    if (!s_client) return;
    char t[48];
    topic(t, sizeof(t), suffix);
    esp_mqtt_client_publish(s_client, t, payload, 0, 0, retain ? 1 : 0);
}

// One discovery message: `component` is "binary_sensor"|"sensor"|"switch"|
// "button"|"number"|"select"; `obj` is the object_id suffix; `extra` is any
// component-specific JSON fields (device_class, unit_of_meas, cmd_t,
// options, ...) already comma-joined, no trailing comma.
static void publish_discovery_entity(const char *component, const char *obj,
                                      const char *name, const char *state_suffix,
                                      const char *extra, bool diagnostic)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    char cfg_topic[80];
    snprintf(cfg_topic, sizeof(cfg_topic), "homeassistant/%s/%s/%s/config", component, s_base, obj);

    char payload[512];
    int n = snprintf(payload, sizeof(payload),
        "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"obj_id\":\"%s_%s\","
        "\"avty_t\":\"clock/%s/status\",\"pl_avail\":\"online\",\"pl_not_avail\":\"offline\","
        "\"stat_t\":\"clock/%s/%s\"%s%s"
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mdl\":\"Clockwise C3\",\"mf\":\"gourav\",\"sw\":\"%s\"}}",
        name, s_base, obj, s_base, obj, s_base, s_base, state_suffix,
        extra[0] ? "," : "", extra,
        s_base, s_base, desc->version);
    if (n >= (int)sizeof(payload)) {
        ESP_LOGW(TAG, "discovery payload for %s truncated", obj);
    }
    if (diagnostic) {
        // Splice an entity_category field in -- cheap enough to do as a second
        // publish-free string edit rather than a second snprintf variant.
        char with_cat[560];
        // Insert before the closing "}" of the top-level object.
        size_t len = strlen(payload);
        snprintf(with_cat, sizeof(with_cat), "%.*s,\"ent_cat\":\"diagnostic\"}", (int)len - 1, payload);
        esp_mqtt_client_publish(s_client, cfg_topic, with_cat, 0, 0, 1);
        return;
    }
    esp_mqtt_client_publish(s_client, cfg_topic, payload, 0, 0, 1);
}

static void publish_discovery(void)
{
    char extra[128];

    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/set/brightness\",\"min\":0,\"max\":100,\"unit_of_meas\":\"%%\"", s_base);
    publish_discovery_entity("number", "brightness", "Brightness", "brightness", extra, false);
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/set/mode\",\"options\":[\"manual\",\"schedule\",\"sun\"]", s_base);
    publish_discovery_entity("select", "mode", "Mode", "mode", extra, false);
    // The minimum-brightness floor. Exposed as writable entities specifically
    // so an HA automation can steer it from a light reading taken by another
    // device -- this clock has no light sensor. See config.h.
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/set/minbright\",\"min\":0,\"max\":100,\"unit_of_meas\":\"%%\",\"ic\":\"mdi:brightness-4\"", s_base);
    publish_discovery_entity("number", "minbright", "Minimum brightness", "minbright", extra, false);
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/set/minenable\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"ic\":\"mdi:brightness-4\"", s_base);
    publish_discovery_entity("switch", "minenable", "Minimum brightness enabled", "minenable", extra, false);
    // Diagnostic, and a `problem` device class rather than a plain binary
    // sensor: a clock that has quietly stopped following the room looks
    // identical to one that never was, and this is the only thing that says
    // which. Home Assistant surfaces a `problem` on the device page without
    // being asked.
    publish_discovery_entity("binary_sensor", "minstale", "Brightness floor stale", "minstale",
                             "\"dev_cla\":\"problem\"", true);
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/set/logo\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\"", s_base);
    publish_discovery_entity("switch", "logo", "Logo", "logo", extra, false);
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/cmd\",\"payload_press\":\"sync\"", s_base);
    publish_discovery_entity("button", "sync", "Sync time", "status", extra, true);
    snprintf(extra, sizeof(extra), "\"cmd_t\":\"clock/%s/cmd\",\"payload_press\":\"reboot\",\"dev_cla\":\"restart\"", s_base);
    publish_discovery_entity("button", "reboot", "Reboot", "status", extra, true);
    publish_discovery_entity("binary_sensor", "online", "Online", "status",
                              "\"dev_cla\":\"connectivity\",\"pl_on\":\"online\",\"pl_off\":\"offline\"", true);
    publish_discovery_entity("sensor", "rssi", "RSSI", "rssi",
                              "\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\"", true);
    publish_discovery_entity("sensor", "uptime", "Uptime", "uptime",
                              "\"unit_of_meas\":\"s\"", true);
    publish_discovery_entity("sensor", "freeheap", "Free heap", "freeheap",
                              "\"unit_of_meas\":\"B\"", true);
    // Read by the custom clock-face card -- matches the ESP8266 build's
    // "clock/<id>/time" etc topic shape exactly so the same card works
    // against either board without modification.
    publish_discovery_entity("sensor", "time", "Displayed time", "time", "", true);
    publish_discovery_entity("sensor", "date", "Displayed date", "date", "", true);
    publish_discovery_entity("sensor", "dow", "Day of week", "dow", "", true);
    publish_discovery_entity("binary_sensor", "zeropad", "Leading zero on minutes", "zeropad", "", true);
    s_discovery_sent = true;
}

static void publish_state(void)
{
    net_status_t net;
    net_get_status(&net);
    multi_heap_info_t heap;
    heap_caps_get_info(&heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    clock_config_t cfg;
    config_get(&cfg);

    char buf[16];
    publish("status", "online", true);

    snprintf(buf, sizeof(buf), "%d", cfg.manual_pct);
    publish("brightness", buf, false);

    static const char *mode_names[] = {"manual", "schedule", "sun"};
    publish("mode", cfg.mode <= 2 ? mode_names[cfg.mode] : "manual", false);

    publish("logo", cfg.logo_on ? "ON" : "OFF", true);

    snprintf(buf, sizeof(buf), "%d", cfg.min_pct);
    publish("minbright", buf, true);
    publish("minenable", cfg.min_enabled ? "ON" : "OFF", true);
    publish("minstale", brightness_floor_stale() ? "ON" : "OFF", true);

    snprintf(buf, sizeof(buf), "%d", net.rssi);
    publish("rssi", buf, false);
    snprintf(buf, sizeof(buf), "%llu", esp_timer_get_time() / 1000000ULL);
    publish("uptime", buf, false);
    snprintf(buf, sizeof(buf), "%u", (unsigned)heap.total_free_bytes);
    publish("freeheap", buf, false);

    // The live time/date/day the physical display is showing -- what the HA
    // clock-face card renders, matching the ESP8266 build's format exactly:
    // time is 12-hour with no leading zero on the hour ("%d:%02d"), date is
    // YYYY-MM-DD, dow is 1=Mon..7=Sun. zeropad tells the card whether to
    // render minutes the same way the physical face currently does.
    struct tm t;
    if (clockrtc_read(&t)) {
        int h12 = t.tm_hour % 12;
        if (h12 == 0) h12 = 12;
        snprintf(buf, sizeof(buf), "%d:%02d", h12, t.tm_min);
        publish("time", buf, true);

        // Clamped (not just widened) so gcc's format-truncation analysis, which
        // otherwise assumes tm_year could be any 32-bit value, can actually see
        // this fits -- also cheap insurance against a garbage RTC read.
        int yr = t.tm_year + 1900; if (yr < 0) yr = 0; if (yr > 9999) yr = 9999;
        int mo = t.tm_mon + 1;     if (mo < 1) mo = 1; if (mo > 12) mo = 12;
        int dd = t.tm_mday;        if (dd < 1) dd = 1; if (dd > 31) dd = 31;
        char dbuf[16];
        snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d", yr, mo, dd);
        publish("date", dbuf, true);

        snprintf(buf, sizeof(buf), "%d", t.tm_wday == 0 ? 7 : t.tm_wday);
        publish("dow", buf, true);

        publish("ampm", t.tm_hour >= 12 ? "PM" : "AM", true);
        publish("zeropad", cfg.zero_pad_min ? "ON" : "OFF", true);
    }
}

// ---------------------------------------------------------------------------
// Command topics. Each payload is small enough that parsing it as a
// single-field JSON object through the same config_apply_json() path
// the REST API uses keeps this file from inventing a second config-apply
// implementation.
// ---------------------------------------------------------------------------
static void apply_single_field(const char *key, const char *value, bool numeric)
{
    cJSON *doc = cJSON_CreateObject();
    if (numeric) {
        cJSON_AddNumberToObject(doc, key, atof(value));
    } else {
        cJSON_AddStringToObject(doc, key, value);
    }
    config_apply_json(doc);
    cJSON_Delete(doc);
}

static void handle_message(const char *recv_topic, int topic_len, const char *data, int data_len)
{
    char t[48] = {0};
    int tl = topic_len < (int)sizeof(t) - 1 ? topic_len : (int)sizeof(t) - 1;
    memcpy(t, recv_topic, tl);

    char payload[512] = {0};
    int dl = data_len < (int)sizeof(payload) - 1 ? data_len : (int)sizeof(payload) - 1;
    memcpy(payload, data, dl);

    char cmp[48];
    topic(cmp, sizeof(cmp), "cmd");
    if (strcmp(t, cmp) == 0) {
        if (strcmp(payload, "reboot") == 0) {
            config_flush();
            vTaskDelay(pdMS_TO_TICKS(200));
            esp_restart();
        }
        if (strcmp(payload, "sync") == 0) net_force_time_sync();
        return;
    }
    topic(cmp, sizeof(cmp), "config");
    if (strcmp(t, cmp) == 0) {
        cJSON *doc = cJSON_Parse(payload);
        if (doc) {
            config_apply_json(doc);
            cJSON_Delete(doc);
            publish_state();
        }
        return;
    }
    topic(cmp, sizeof(cmp), "set/brightness");
    if (strcmp(t, cmp) == 0) {
        apply_single_field("manual", payload, true);
        publish_state();
        return;
    }
    topic(cmp, sizeof(cmp), "set/mode");
    if (strcmp(t, cmp) == 0) {
        int mode = strcmp(payload, "schedule") == 0 ? 1 : strcmp(payload, "sun") == 0 ? 2 : 0;
        char num[4];
        snprintf(num, sizeof(num), "%d", mode);
        apply_single_field("mode", num, true);
        publish_state();
        return;
    }
    // Unlike set/brightness above, these deliberately do NOT force manual
    // mode -- the floor only means anything while an automatic mode is
    // driving, so an automation nudging it must not knock the clock out of
    // sun/schedule as a side effect.
    topic(cmp, sizeof(cmp), "set/minbright");
    if (strcmp(t, cmp) == 0) {
        apply_single_field("minPct", payload, true);
        // These two calls are the only thing in the firmware that marks the
        // floor as being driven from outside, and therefore the only thing
        // that makes it apply at all. See brightness.h.
        brightness_note_floor_write();
        publish_state();
        return;
    }
    topic(cmp, sizeof(cmp), "set/minenable");
    if (strcmp(t, cmp) == 0) {
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddBoolToObject(doc, "minEnabled", strcmp(payload, "ON") == 0);
        config_apply_json(doc);
        cJSON_Delete(doc);
        brightness_note_floor_write();
        publish_state();
        return;
    }
    topic(cmp, sizeof(cmp), "set/logo");
    if (strcmp(t, cmp) == 0) {
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddBoolToObject(doc, "logo", strcmp(payload, "ON") == 0);
        config_apply_json(doc);
        cJSON_Delete(doc);
        publish_state();
    }
}

static void event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        break;
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "connected");
        {
            char sub[48];
            topic(sub, sizeof(sub), "cmd");             esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "config");           esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "set/brightness");   esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "set/mode");         esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "set/logo");         esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "set/minbright");    esp_mqtt_client_subscribe(s_client, sub, 0);
            topic(sub, sizeof(sub), "set/minenable");    esp_mqtt_client_subscribe(s_client, sub, 0);
        }
        publish_discovery();
        publish_state();
        break;
    case MQTT_EVENT_DATA:
        handle_message(event->topic, event->topic_len, event->data, event->data_len);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Task: rebuilds the client if config's mqtt fields changed, publishes state
// every 10s while connected. The reconnect-on-change check is here rather
// than event-driven because config.h deliberately has no change-notification
// mechanism (see its header) -- polling a cheap copy_out every few seconds is
// simpler than adding one just for this.
// ---------------------------------------------------------------------------
static void mqtt_task(void *arg)
{
    char last_host[64] = {0};
    uint16_t last_port = 0;

    while (true) {
        clock_config_t cfg;
        config_get(&cfg);
        net_status_t net;
        net_get_status(&net);

        bool want_client = net.connected && cfg.mqtt_host[0] != '\0';
        bool changed = strcmp(last_host, cfg.mqtt_host) != 0 || last_port != cfg.mqtt_port;

        if (want_client && (!s_client || changed)) {
            if (s_client) {
                esp_mqtt_client_destroy(s_client);
                s_client = nullptr;
            }
            char uri[96];
            snprintf(uri, sizeof(uri), "mqtt://%s:%u", cfg.mqtt_host, cfg.mqtt_port ? cfg.mqtt_port : 1883);

            char lwt_topic[48];
            topic(lwt_topic, sizeof(lwt_topic), "status");

            esp_mqtt_client_config_t mc = {};
            mc.broker.address.uri = uri;
            // s_base (unique per chip), not the literal "clockwise" this used
            // to be -- a shared client ID makes the broker disconnect
            // whichever board connected first every time the other
            // reconnects, so two Clockwise boards on one broker would fight
            // indefinitely rather than either staying connected.
            mc.credentials.client_id = s_base;
            mc.credentials.username = cfg.mqtt_user[0] ? cfg.mqtt_user : nullptr;
            mc.credentials.authentication.password = cfg.mqtt_pass[0] ? cfg.mqtt_pass : nullptr;
            mc.session.last_will.topic = lwt_topic;
            mc.session.last_will.msg = "offline";
            mc.session.last_will.retain = true;
            mc.session.last_will.qos = 0;

            s_client = esp_mqtt_client_init(&mc);
            if (s_client) {
                esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, event_handler, nullptr);
                esp_mqtt_client_start(s_client);
                strlcpy(last_host, cfg.mqtt_host, sizeof(last_host));
                last_port = cfg.mqtt_port;
                s_discovery_sent = false;
            }
        } else if (!want_client && s_client) {
            esp_mqtt_client_stop(s_client);
            esp_mqtt_client_destroy(s_client);
            s_client = nullptr;
            s_connected = false;
            last_host[0] = '\0';
        }

        if (s_client) publish_state();
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

bool mqtt_is_connected(void)
{
    return s_client != nullptr && s_connected;
}

esp_err_t mqtt_init(void)
{
    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(s_base, sizeof(s_base), "clockwise_%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    xTaskCreate(mqtt_task, "mqtt", 5120, nullptr, 3, nullptr);
    return ESP_OK;
}
