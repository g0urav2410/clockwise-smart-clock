#include "config.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"

static const char *TAG = "config";

#define NVS_NAMESPACE "clockwise"
#define NVS_KEY       "cfg"

// How long a change sits in RAM before it reaches flash. Long enough that a
// dragged brightness slider collapses into one write, short enough that a
// power cut rarely costs anything the user would notice. config_flush() exists
// for the cases where "rarely" is not good enough.
#define WRITE_DEBOUNCE_MS 3000

static clock_config_t s_cfg;
static SemaphoreHandle_t s_lock;
static volatile bool s_dirty = false;

static void fill_defaults(clock_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->version = CONFIG_BLOB_VERSION;

    strncpy(c->device_name, "Clockwise", sizeof(c->device_name) - 1);
    c->mqtt_port = 1883;

    // Same default as the ESP8266 build so a clock moved between firmwares
    // does not silently change timezone.
    strncpy(c->tz_posix, "IST-5:30", sizeof(c->tz_posix) - 1);
    c->auto_sync = true;
    c->wifi_power_save = false;

    c->mode = CLOCK_MODE_MANUAL;
    c->manual_pct = 100;
    c->full_pct = 100;
    c->dim_pct = 10;
    c->night_pct = 0;
    c->night_start = 23;
    c->night_end = 6;
    c->fade_ms = 1500;
    c->transition_min = 30;
    c->sched_enabled = false;

    c->sun_full_pct = 100;
    c->sun_night_pct = 0;
    c->min_enabled = false;   // the floor is opt-in
    c->min_pct = 0;
    c->min_stale_min = 30;
    // Near Greenwich, as a neutral placeholder. (0,0) is the Atlantic and gives
    // a visibly wrong sun curve. Only the app's location flow ever overwrites
    // this -- the setup portal sends a timezone but never coordinates, so a
    // clock that has only been through the portal is still sitting here.
    c->lat = 51.48f;
    c->lon = 0.0f;
    c->sun_dawn_deg = -6.0f;
    c->sun_dusk_deg = -6.0f;
    c->sun_high_deg = 25.0f;

    c->logo_on = true;
    c->zero_pad_min = false;
    c->gamma_x100 = 180;

    c->wifi_alert_on_s = 1;
    c->wifi_alert_off_s = 4;

    c->auto_reboot_enabled = false;
    c->auto_reboot_interval_days = 7;
    c->auto_reboot_hour = 4;
    c->auto_reboot_anchor_day = 0;

    memset(c->reserved_presence, 0, sizeof(c->reserved_presence));

    c->oe_freq_hz = 20000;
}

static esp_err_t write_blob(const clock_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(h, NVS_KEY, c, sizeof(*c));
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

// Persists whenever something has changed, and does nothing at all otherwise.
// Polling a flag once a second is cheaper here than it looks: the alternative,
// a queue carrying whole 300-byte config structs, costs more RAM than the
// thing it is guarding.
static void config_task(void *arg)
{
    TickType_t dirty_since = 0;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(500));

        if (!s_dirty) { dirty_since = 0; continue; }
        if (dirty_since == 0) { dirty_since = xTaskGetTickCount(); continue; }
        if ((xTaskGetTickCount() - dirty_since) < pdMS_TO_TICKS(WRITE_DEBOUNCE_MS)) continue;

        config_flush();
        dirty_since = 0;
    }
}

esp_err_t config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) return err;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    fill_defaults(&s_cfg);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        clock_config_t stored;
        size_t len = sizeof(stored);
        esp_err_t rerr = nvs_get_blob(h, NVS_KEY, &stored, &len);
        nvs_close(h);

        if (rerr == ESP_OK && len == sizeof(stored) && stored.version == CONFIG_BLOB_VERSION) {
            s_cfg = stored;
            ESP_LOGI(TAG, "loaded (name=%s tz=%s mode=%u)",
                     s_cfg.device_name, s_cfg.tz_posix, s_cfg.mode);
        } else if (rerr == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "no stored config, using defaults");
        } else if (rerr == ESP_OK && len > 0 && len <= sizeof(stored) &&
                   stored.version > 0 && stored.version < CONFIG_BLOB_VERSION) {
            // An older but recognisable blob. Migrate rather than discard.
            //
            // Discarding was the original behaviour, on the reasoning that
            // garbage settings are worse than a reset. True for a corrupt
            // blob, wrong for an older one: it means every firmware update
            // that adds a setting silently factory-resets the clock and drops
            // it off WiFi, with the owner left at a setup portal wondering
            // what broke. That happened here on the very next flash.
            //
            // Safe because fields are only ever appended (see the note in
            // config.h): every field the old blob had is still at the same
            // offset, and anything past its length keeps the default already
            // filled in below.
            memcpy(&s_cfg, &stored, len);
            s_cfg.version = CONFIG_BLOB_VERSION;
            ESP_LOGW(TAG, "migrated config v%u -> v%u (%u of %u bytes carried over)",
                     (unsigned)stored.version, CONFIG_BLOB_VERSION,
                     (unsigned)len, (unsigned)sizeof(stored));
        } else {
            // Corrupt, or from a newer firmware that was downgraded. Defaults
            // beat reading a blob as a shape it was not written in.
            ESP_LOGW(TAG, "stored config rejected (err=%s len=%u ver=%u), using defaults",
                     esp_err_to_name(rerr), (unsigned)len, (unsigned)stored.version);
        }
    }

    xTaskCreate(config_task, "config", 3072, nullptr, 2, nullptr);
    return ESP_OK;
}

void config_get(clock_config_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

void config_set(const clock_config_t *in)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *in;
    s_cfg.version = CONFIG_BLOB_VERSION;   // callers must not be able to forge this
    s_dirty = true;
    xSemaphoreGive(s_lock);
}

esp_err_t config_flush(void)
{
    if (!s_dirty) return ESP_OK;

    // Copy under the lock, write outside it: an NVS commit can take tens of
    // milliseconds and no other task should wait on flash to read a setting.
    clock_config_t snapshot;
    config_get(&snapshot);
    s_dirty = false;

    esp_err_t err = write_blob(&snapshot);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "save failed: %s", esp_err_to_name(err));
        s_dirty = true;   // try again on the next tick rather than losing it
    } else {
        ESP_LOGI(TAG, "saved");
    }
    return err;
}

esp_err_t config_reset(void)
{
    clock_config_t fresh;
    fill_defaults(&fresh);
    config_set(&fresh);
    s_dirty = true;
    return config_flush();
}

// ---------------------------------------------------------------------------
static int clamp_i(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static float clamp_f(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void config_apply_json(cJSON *doc)
{
    clock_config_t cfg;
    config_get(&cfg);

    cJSON *v;
    bool mode_given = false;

    if ((v = cJSON_GetObjectItem(doc, "name")) && cJSON_IsString(v))
        strlcpy(cfg.device_name, v->valuestring, sizeof(cfg.device_name));
    if ((v = cJSON_GetObjectItem(doc, "full")) && cJSON_IsNumber(v))
        cfg.full_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "dim")) && cJSON_IsNumber(v))
        cfg.dim_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "night")) && cJSON_IsNumber(v))
        cfg.night_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "fade")) && cJSON_IsNumber(v))
        cfg.fade_ms = (uint16_t)v->valuedouble;
    if ((v = cJSON_GetObjectItem(doc, "nightStart")) && cJSON_IsNumber(v))
        cfg.night_start = clamp_i((int)v->valuedouble, 0, 23);
    if ((v = cJSON_GetObjectItem(doc, "nightEnd")) && cJSON_IsNumber(v))
        cfg.night_end = clamp_i((int)v->valuedouble, 0, 23);
    if ((v = cJSON_GetObjectItem(doc, "autoSync")) && cJSON_IsBool(v))
        cfg.auto_sync = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "wifiPowerSave")) && cJSON_IsBool(v))
        cfg.wifi_power_save = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "tz")) && cJSON_IsString(v))
        strlcpy(cfg.tz_posix, v->valuestring, sizeof(cfg.tz_posix));
    if ((v = cJSON_GetObjectItem(doc, "logo")) && cJSON_IsBool(v))
        cfg.logo_on = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "zeroPad")) && cJSON_IsBool(v))
        cfg.zero_pad_min = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "transition")) && cJSON_IsNumber(v))
        cfg.transition_min = clamp_i((int)v->valuedouble, 0, 240);
    // 0 is a valid gamma (the CIE curve), so it can't share the 100-300 clamp.
    if ((v = cJSON_GetObjectItem(doc, "gamma")) && cJSON_IsNumber(v)) {
        int g = (int)v->valuedouble;
        cfg.gamma_x100 = (g == 0) ? 0 : (uint16_t)clamp_i(g, 100, 300);
    }
    if ((v = cJSON_GetObjectItem(doc, "mode")) && cJSON_IsNumber(v)) {
        cfg.mode = (uint8_t)clamp_i((int)v->valuedouble, 0, 2);
        mode_given = true;
    }
    if ((v = cJSON_GetObjectItem(doc, "lat")) && cJSON_IsNumber(v))
        cfg.lat = clamp_f((float)v->valuedouble, -90.0f, 90.0f);
    if ((v = cJSON_GetObjectItem(doc, "lon")) && cJSON_IsNumber(v))
        cfg.lon = clamp_f((float)v->valuedouble, -180.0f, 180.0f);
    // sunLow is the legacy single value and sets both ends; sunDawn/sunDusk
    // override it, so a payload carrying all three lands on the caller's
    // intent rather than on whichever was parsed last.
    if ((v = cJSON_GetObjectItem(doc, "sunLow")) && cJSON_IsNumber(v)) {
        float f = clamp_f((float)v->valuedouble, -18.0f, 10.0f);
        cfg.sun_dawn_deg = cfg.sun_dusk_deg = f;
    }
    if ((v = cJSON_GetObjectItem(doc, "sunDawn")) && cJSON_IsNumber(v))
        cfg.sun_dawn_deg = clamp_f((float)v->valuedouble, -24.0f, 20.0f);
    if ((v = cJSON_GetObjectItem(doc, "sunDusk")) && cJSON_IsNumber(v))
        cfg.sun_dusk_deg = clamp_f((float)v->valuedouble, -24.0f, 20.0f);
    if ((v = cJSON_GetObjectItem(doc, "sunHigh")) && cJSON_IsNumber(v))
        cfg.sun_high_deg = clamp_f((float)v->valuedouble, 2.0f, 70.0f);
    if ((v = cJSON_GetObjectItem(doc, "sunFull")) && cJSON_IsNumber(v))
        cfg.sun_full_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "sunNight")) && cJSON_IsNumber(v))
        cfg.sun_night_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "manual")) && cJSON_IsNumber(v))
        cfg.manual_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "minEnabled")) && cJSON_IsBool(v))
        cfg.min_enabled = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "minPct")) && cJSON_IsNumber(v))
        cfg.min_pct = clamp_i((int)v->valuedouble, 0, 100);
    if ((v = cJSON_GetObjectItem(doc, "minStaleMin")) && cJSON_IsNumber(v))
        cfg.min_stale_min = (uint8_t)clamp_i((int)v->valuedouble, 1, 255);
    // Legacy MQTT/HA clients still send this boolean instead of `mode`. Only
    // honour it when the same payload didn't also set `mode` directly --
    // otherwise {"mode":2,"sched":false} would undo the mode it just set.
    if ((v = cJSON_GetObjectItem(doc, "sched")) && cJSON_IsBool(v) && !mode_given) {
        cfg.mode = cJSON_IsTrue(v) ? CLOCK_MODE_SCHEDULE : CLOCK_MODE_MANUAL;
    }
    cfg.sched_enabled = (cfg.mode != CLOCK_MODE_MANUAL);

    if ((v = cJSON_GetObjectItem(doc, "mqttHost")) && cJSON_IsString(v))
        strlcpy(cfg.mqtt_host, v->valuestring, sizeof(cfg.mqtt_host));
    if ((v = cJSON_GetObjectItem(doc, "mqttPort")) && cJSON_IsNumber(v))
        cfg.mqtt_port = (uint16_t)v->valuedouble;
    if ((v = cJSON_GetObjectItem(doc, "mqttUser")) && cJSON_IsString(v))
        strlcpy(cfg.mqtt_user, v->valuestring, sizeof(cfg.mqtt_user));
    if ((v = cJSON_GetObjectItem(doc, "mqttPass")) && cJSON_IsString(v))
        strlcpy(cfg.mqtt_pass, v->valuestring, sizeof(cfg.mqtt_pass));
    // No explicit broker reconnect needed here: mqtt_pub's task notices the
    // host/port change on its next tick and rebuilds the client.

    if ((v = cJSON_GetObjectItem(doc, "wifiAlertOn")) && cJSON_IsNumber(v))
        cfg.wifi_alert_on_s = clamp_i((int)v->valuedouble, 0, 300);
    if ((v = cJSON_GetObjectItem(doc, "wifiAlertOff")) && cJSON_IsNumber(v))
        cfg.wifi_alert_off_s = clamp_i((int)v->valuedouble, 0, 300);
    if ((v = cJSON_GetObjectItem(doc, "autoReboot")) && cJSON_IsBool(v))
        cfg.auto_reboot_enabled = cJSON_IsTrue(v);
    if ((v = cJSON_GetObjectItem(doc, "autoRebootDays")) && cJSON_IsNumber(v))
        cfg.auto_reboot_interval_days = clamp_i((int)v->valuedouble, 1, 365);
    if ((v = cJSON_GetObjectItem(doc, "autoRebootHour")) && cJSON_IsNumber(v))
        cfg.auto_reboot_hour = clamp_i((int)v->valuedouble, 0, 23);
    // Same 100-40000 range the debug console's "f" command already enforces
    // (see display_set_oe_freq) -- this was missing entirely, which is why
    // the app's display-tuning field never actually persisted a change.
    if ((v = cJSON_GetObjectItem(doc, "oeFreq")) && cJSON_IsNumber(v))
        cfg.oe_freq_hz = (uint32_t)clamp_i((int)v->valuedouble, 100, 40000);

    config_set(&cfg);
}
