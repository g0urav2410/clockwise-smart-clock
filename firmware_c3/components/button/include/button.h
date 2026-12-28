#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// The physical reset button: momentary to GND on the pin in pins.h, with the
// internal pull-up, so it idles high.
//
// Three tiers by hold duration, matching the ESP8266 build exactly because
// they are documented in MANUAL.md and people have them in muscle memory:
//
//   3s  -- WiFi reset: forget the network, reboot into the setup portal
//   8s  -- factory reset: forget everything, back to defaults
//   15s -- cancelled: nothing happens at all
//
// The last tier is not a courtesy. A button physically jammed by a case screw
// would otherwise wipe the clock's settings on every single boot, forever, and
// the owner would have no way to tell why.

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t button_init(void);

// How many whole seconds the button has been held, 0 when released. The
// display task reads this to draw the countdown, so the user can see which
// tier they are about to trigger and let go in time.
int button_held_secs(void);

#ifdef __cplusplus
}
#endif
