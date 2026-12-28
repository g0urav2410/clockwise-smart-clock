#include "net.h"
#include "config.h"
#include "evlog.h"
#include "clockrtc.h"

#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sntp.h"
#include "mdns.h"

static const char *TAG = "net";

#define BIT_CONNECTED     BIT0
#define BIT_DISCONNECTED  BIT1

static EventGroupHandle_t s_events;
static net_status_t s_status;
static esp_netif_t *s_netif = nullptr;

// Backoff between reconnection attempts. Starts fast because the common case
// is a two-second router hiccup, and caps low enough that a clock left
// overnight next to a rebooted router is back before anyone looks at it.
// Set when the link drops, so a reconnect can report how long the outage
// actually lasted -- the number that tells you whether the router rebooted or
// the clock is on the edge of range. The ESP8266 build logs the same thing.
static int64_t s_down_since_us = 0;

#define RETRY_MIN_MS  1000
#define RETRY_MAX_MS  30000

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        auto *ev = (wifi_event_sta_disconnected_t *)data;
        bool was_up = s_status.connected;
        s_status.connected = false;
        s_status.disconnects++;
        s_status.ip[0] = '\0';
        // Only log a real transition. The driver re-fires this every retry
        // while a router is off, which would otherwise fill the whole ring
        // buffer with the same line and push out the events worth keeping.
        if (was_up) {
            s_down_since_us = esp_timer_get_time();
            evlog_add_stamped("WiFi disconnected (reason %d)", ev ? ev->reason : 0);
        }
        xEventGroupClearBits(s_events, BIT_CONNECTED);
        xEventGroupSetBits(s_events, BIT_DISCONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        auto *ev = (ip_event_got_ip_t *)data;
        snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_status.connected = true;
        xEventGroupClearBits(s_events, BIT_DISCONNECTED);
        xEventGroupSetBits(s_events, BIT_CONNECTED);
        ESP_LOGI(TAG, "connected, ip=%s", s_status.ip);
        if (s_down_since_us != 0) {
            evlog_add_stamped("WiFi reconnected after %llds, IP %s",
                              (esp_timer_get_time() - s_down_since_us) / 1000000LL, s_status.ip);
            s_down_since_us = 0;
        } else {
            evlog_add_stamped("WiFi connected, IP %s", s_status.ip);
        }
    }
}

static void on_time_sync(struct timeval *tv)
{
    bool first = !s_status.time_valid;
    s_status.time_valid = true;
    // Recorded as the wall-clock moment of the sync, which is what the app
    // shows as "last sync" and what makes a drifting clock visible.
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(s_status.last_sync, sizeof(s_status.last_sync), "%Y-%m-%d %H:%M:%S", &tmv);
    ESP_LOGI(TAG, "time synced: %s", s_status.last_sync);

    // Push the corrected time into the RTC, which is the actual timekeeper.
    // Without this the clock is only right while the network is, and a power
    // cut with the router down would leave it blank -- the exact thing having
    // an RTC is for. But only if it's actually drifted -- ported from the
    // ESP8266 build's ntpSync(): a battery-backed RTC's crystal drift is a
    // couple of seconds a day at most, so an unconditional write every sync
    // (every hour, plus once at boot) is a write for no reason on almost
    // every call. Forces a write if the RTC can't be read, or its date
    // doesn't match NTP's -- either means the RTC's time isn't trustworthy
    // enough to diff against in the first place.
    struct tm rtc_now;
    long drift_sec = 999999;
    if (clockrtc_read(&rtc_now) &&
        rtc_now.tm_mday == tmv.tm_mday && rtc_now.tm_mon == tmv.tm_mon && rtc_now.tm_year == tmv.tm_year) {
        long ntp_sec = tmv.tm_hour * 3600L + tmv.tm_min * 60 + tmv.tm_sec;
        long rtc_sec = rtc_now.tm_hour * 3600L + rtc_now.tm_min * 60 + rtc_now.tm_sec;
        drift_sec = ntp_sec - rtc_sec;
    }
    const long SYNC_TOLERANCE_SEC = 2;
    if (labs(drift_sec) > SYNC_TOLERANCE_SEC) {
        clockrtc_write(&tmv);
        evlog_add_stamped(first ? "Time synced, RTC drift %lds, corrected"
                                 : "Time resynced, RTC drift %lds, corrected", drift_sec);
    } else {
        evlog_add_stamped(first ? "Time synced, RTC already accurate (drift %lds)"
                                 : "Time resynced, RTC already accurate (drift %lds)", drift_sec);
    }
}

// Advertised as clockwise-<chipid>.local, matching the ESP8266 build so the
// app's discovery finds either firmware the same way. The service record is
// what the app browses for; the plain hostname is what a person can type.
static void start_mdns(void)
{
    if (s_status.mdns_host[0]) return;   // already up

    uint8_t mac[6] = {0};
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    snprintf(s_status.mdns_host, sizeof(s_status.mdns_host),
             "clockwise-%02x%02x%02x", mac[3], mac[4], mac[5]);

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init: %s", esp_err_to_name(err));
        s_status.mdns_host[0] = '\0';
        return;
    }
    clock_config_t cfg;
    config_get(&cfg);
    mdns_hostname_set(s_status.mdns_host);
    mdns_instance_name_set(cfg.device_name);
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
    mdns_service_txt_item_set("_http", "_tcp", "name", cfg.device_name);

    ESP_LOGI(TAG, "mdns: %s.local", s_status.mdns_host);
    evlog_add("Reachable at %s.local", s_status.mdns_host);
}

// The device name is the mDNS instance name too, so a rename has to reach the
// record or the app keeps showing the old one until a reboot.
void net_mdns_update_name(void)
{
    if (!s_status.mdns_host[0]) return;
    clock_config_t cfg;
    config_get(&cfg);
    mdns_instance_name_set(cfg.device_name);
    mdns_service_txt_item_set("_http", "_tcp", "name", cfg.device_name);
}

static void start_sntp(void)
{
    if (esp_sntp_enabled()) return;
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    sntp_set_time_sync_notification_cb(on_time_sync);
    // Hourly. The RTC is the actual timekeeper; SNTP only corrects its drift,
    // and hammering a public pool for a clock that is already right is rude.
    sntp_set_sync_interval(60 * 60 * 1000);
    esp_sntp_init();
}

// IDF defaults to WIFI_PS_MIN_MODEM, which parks the radio between beacons and
// only wakes on the DTIM interval. That is the right trade for a battery
// device and the wrong default here: it adds up to a beacon interval of
// latency to every inbound packet -- the app's poll, an MQTT command, an mDNS
// query -- and the ~0.16W it saves is nothing next to the display's draw.
//
// So it is off unless asked for. The one real argument for enabling it is
// running the module cooler, and cpuTempC now makes that a measurement rather
// than an argument.
void net_apply_power_save(void)
{
    clock_config_t cfg;
    config_get(&cfg);
    wifi_ps_type_t ps = cfg.wifi_power_save ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE;
    esp_err_t err = esp_wifi_set_ps(ps);
    ESP_LOGI(TAG, "wifi power save %s%s", cfg.wifi_power_save ? "on" : "off",
             err == ESP_OK ? "" : " (failed)");
}

void net_force_time_sync(void)
{
    if (!esp_sntp_enabled()) return;
    // Restarting the client makes it poll now instead of at the next interval.
    esp_sntp_restart();
    evlog_add_stamped("Time sync requested");
}

// Owns the retry policy and nothing else. The driver's events do the work; this
// task exists so the backoff can simply sleep instead of being a timer and a
// state variable inside somebody else's loop.
static void net_task(void *arg)
{
    uint32_t backoff = RETRY_MIN_MS;

    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            s_events, BIT_CONNECTED | BIT_DISCONNECTED, pdFALSE, pdFALSE, portMAX_DELAY);

        if (bits & BIT_CONNECTED) {
            backoff = RETRY_MIN_MS;
            start_mdns();
            start_sntp();

            // Refresh RSSI while up. Cheap, and it is the number that explains
            // most "why did it drop" questions after the fact.
            while (s_status.connected) {
                wifi_ap_record_t ap;
                if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) s_status.rssi = ap.rssi;
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            continue;
        }

        ESP_LOGW(TAG, "disconnected, retrying in %ums", (unsigned)backoff);
        vTaskDelay(pdMS_TO_TICKS(backoff));
        backoff = backoff * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : backoff * 2;
        esp_wifi_connect();
    }
}

static esp_err_t apply_credentials(void)
{
    clock_config_t cfg;
    config_get(&cfg);

    if (cfg.wifi_ssid[0] == '\0') return ESP_ERR_INVALID_STATE;

    wifi_config_t wc = {};
    strncpy((char *)wc.sta.ssid, cfg.wifi_ssid, sizeof(wc.sta.ssid) - 1);
    strncpy((char *)wc.sta.password, cfg.wifi_pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;   // let the AP decide; open networks exist
    return esp_wifi_set_config(WIFI_IF_STA, &wc);
}

esp_err_t net_init(void)
{
    s_events = xEventGroupCreate();
    if (!s_events) return ESP_ERR_NO_MEM;
    memset(&s_status, 0, sizeof(s_status));

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        on_wifi_event, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        on_wifi_event, nullptr, nullptr));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // Credentials live in our own config blob, so there is no reason to let the
    // driver keep a second copy in its own NVS namespace and re-adopt it later.
    // On the ESP8266 exactly that shadow copy made a WiFi reset fail to open
    // the setup portal.
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    // DHCP Option 12 -- what the router's own admin UI shows for this device.
    // Without this, esp_netif falls back to a generic "espressif"-derived
    // default, which is what a router that's never been told otherwise
    // displays -- distinct from and unrelated to the mDNS hostname set in
    // start_mdns() below (that's what the app uses to find the clock; this
    // is what a person glancing at their router's device list sees). Same
    // mac-suffixed scheme as the mDNS name, computed independently here
    // since this has to happen before esp_wifi_start() -- before start_mdns()
    // has ever run -- and a free-text device name isn't safe to hand DHCP
    // unsanitized (device_name is user-editable; DHCP option 12 doesn't
    // tolerate arbitrary characters the way an mDNS instance name does).
    {
        uint8_t mac[6] = {0};
        esp_wifi_get_mac(WIFI_IF_STA, mac);
        char hostname[32];
        snprintf(hostname, sizeof(hostname), "clockwise-%02x%02x%02x", mac[3], mac[4], mac[5]);
        esp_netif_set_hostname(s_netif, hostname);
    }

    clock_config_t cfg;
    config_get(&cfg);
    setenv("TZ", cfg.tz_posix, 1);
    tzset();

    esp_err_t err = apply_credentials();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no SSID configured -- setup portal territory");
        return err;
    }

    ESP_ERROR_CHECK(esp_wifi_start());

    net_apply_power_save();

    xTaskCreate(net_task, "net", 4096, nullptr, 4, nullptr);
    return ESP_OK;
}

void net_get_status(net_status_t *out)
{
    *out = s_status;
}

esp_err_t net_reconfigure(void)
{
    esp_err_t err = apply_credentials();
    if (err != ESP_OK) return err;
    esp_wifi_disconnect();
    return esp_wifi_connect();
}
