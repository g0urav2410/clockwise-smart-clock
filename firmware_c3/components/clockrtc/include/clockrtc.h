#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

// SD3078 real-time clock, on I2C at 0x32 (pins in board/pins.h).
//
// This is what makes it a clock rather than a network appliance: it keeps
// time across a power cut and with no WiFi at all, and the ESP8266 build's
// whole design principle -- the display and the time never depend on the
// network -- rests on it. SNTP only corrects its drift.
//
// The chip's register quirks are carried over from that build verbatim,
// because they describe silicon, not software. In particular the hour
// register is always driven in 12-hour mode; see rtc.cpp.

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t clockrtc_init(void);

// Reads the chip and fills a struct tm (tm_year = years since 1900,
// tm_mon = 0-11, tm_wday = 0=Sun). False when the chip does not answer or
// returns an impossible hour, which is the same test the ESP8266 uses.
bool clockrtc_read(struct tm *out);

// Writes the chip from a struct tm. Used by the SNTP callback and by a manual
// set; unlocks and re-locks the write-protect registers around the write.
bool clockrtc_write(const struct tm *in);

// Pushes the RTC's time into the system clock, so localtime() and everything
// built on it are right before -- or without -- any network.
bool clockrtc_sync_to_system(void);

// True once a read has succeeded since boot; what /api/state reports as rtcOk.
bool clockrtc_present(void);

// Raw bytes of registers 00H-06H (sec, min, hour, dow, date, month, year),
// straight off the chip with no BCD decoding or interpretation -- for the
// debug console's 'v' command, same purpose as the ESP8266 build's: seeing
// exactly what the chip holds when clockrtc_read()'s sanity check is
// rejecting it, which a decoded read can't show you.
bool clockrtc_read_raw(uint8_t out[7]);

#ifdef __cplusplus
}
#endif
