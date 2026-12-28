#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// WiFi station, plus the time sync that depends on it.
//
// The ESP8266 build drove reconnection from inside loop() with its own timers.
// Here the driver's events do that job and a task only handles the backoff, so
// a router that is off for an hour costs nothing but a few log lines.

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool connected;      // associated and holding an IP
    bool time_valid;     // SNTP has landed at least once
    int8_t rssi;         // dBm, meaningful only while connected
    char ip[16];
    uint32_t disconnects;   // since boot; a rising count is the useful signal
    // "YYYY-MM-DD HH:MM:SS" of the last successful SNTP sync, empty before the
    // first. The app shows this so a clock that has quietly stopped syncing is
    // visible rather than just slowly wrong.
    char last_sync[24];
    // The mDNS name the clock answers to, without the ".local" -- the app
    // discovers it by this rather than by IP, so a DHCP move doesn't lose it.
    char mdns_host[24];
} net_status_t;

// Brings up the netif/event plumbing and starts the WiFi task. Returns
// ESP_ERR_INVALID_STATE if no SSID is configured -- that is the setup-portal
// case, not a failure, and the caller decides what to do about it.
esp_err_t net_init(void);

void net_get_status(net_status_t *out);

// Applies whatever credentials config holds now, reconnecting if they differ
// from the ones in use. Call after the app or the setup portal changes them.
esp_err_t net_reconfigure(void);

// Re-publishes the device name into the mDNS records. Call after a rename, or
// the app keeps seeing the old name until the next reboot.
void net_mdns_update_name(void);

// Forces an immediate SNTP poll rather than waiting for the hourly one.
// Backs the app's "sync" command and MQTT's sync button.
void net_force_time_sync(void);

// Re-reads wifi_power_save from config and applies it to the radio. Call after
// the setting changes; no reboot needed.
void net_apply_power_save(void);

#ifdef __cplusplus
}
#endif
