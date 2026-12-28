#pragma once
#include <stdbool.h>
#include "esp_err.h"

// First-time setup: the "Clockwise" access point, the captive portal that
// pops up on the phone, and the join attempt.
//
// Blocks until setup succeeds or `timeout_sec` elapses (0 = forever). On
// success it saves the credentials and REBOOTS -- it does not return into
// normal operation. That is deliberate; see the long note in setup.cpp.
//
// Only called when there is no stored SSID, or after the button's WiFi reset.

#ifdef __cplusplus
extern "C" {
#endif

// Returns false only on timeout with no successful join (on success it never
// returns -- the device restarts).
bool setup_run_portal(uint32_t timeout_sec);

#ifdef __cplusplus
}
#endif
