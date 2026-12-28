#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// The small in-RAM ring of notable events served by GET /api/log -- the
// stand-in for a serial monitor when nothing is plugged into USB. Oldest
// first, lost on reboot.
//
// It lives in its own component rather than inside the web server because the
// ESP8266 build calls its equivalent from 27 places across every subsystem:
// WiFi up/down with the outage duration, NTP results, calibration start and
// finish, boot reason, scheduled restarts. Keeping the buffer
// private to `http` meant /api/log could only ever report things HTTP itself
// did, which is the least interesting subset.
//
// Deliberately not the same thing as ESP_LOGI. That goes to the USB console
// and is gone the moment nothing is attached; this is what the app can read
// after the fact, so it holds events worth explaining to a user, not traces.

#ifdef __cplusplus
extern "C" {
#endif

#define EVLOG_LINES     24
#define EVLOG_LINE_LEN  96

esp_err_t evlog_init(void);

// Safe before evlog_init() (the line is dropped) and from any task.
void evlog_add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Prefixes the line with the clock's local time when it is known, so the app
// shows "14:32 WiFi reconnected" rather than a bare list. Falls back to the
// unprefixed line before the first sync.
void evlog_add_stamped(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Copies out up to `max` lines, oldest first, into caller-owned storage.
// Returns how many were written.
size_t evlog_get(char out[][EVLOG_LINE_LEN], size_t max);

#ifdef __cplusplus
}
#endif
