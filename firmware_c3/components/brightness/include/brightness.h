#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Everything that decides how bright the display is: the three modes
// (manual / schedule / sun), the presence-dim overlay on top of them, the
// gamma curve, and the fade between levels.
//
// This exists as its own component because the first version of the C3 port
// didn't have it at all. The config fields were being stored and served to
// the app faithfully, and nothing anywhere acted on any of them -- the only
// code that ever moved the PWM was two HTTP handlers. The display therefore
// also booted dark, since display_init() leaves the active-low OE at full
// duty. An API-contract check can't catch that class of bug: it compares the
// words both sides use, not whether anything happens behind them.
//
// The maths is ported from the ESP8266 build, comments included, because it
// describes how daylight and the eye behave rather than anything about a
// particular chip.

#ifdef __cplusplus
extern "C" {
#endif

// Starts the task. Applies a sane level immediately so the display is never
// dark waiting for the first tick. Call after config_init() and display_init().
esp_err_t brightness_init(void);

// The user-facing 0-100 the active mode currently wants -- what /api/state
// reports. Not the gamma-corrected duty actually written to the PWM.
uint8_t brightness_get_pct(void);

// The minimum-brightness floor's freshness. The floor is only ever written
// from Home Assistant over MQTT, so it can go quiet in a way an ordinary
// setting cannot -- these three say whether anything is currently steering it
// and whether that thing has stopped. See config.h's min_stale_min.
//
// Call brightness_note_floor_write() from the MQTT command handlers and
// nowhere else: it is the one thing that marks the floor as being driven from
// outside, and therefore the one thing that makes it apply at all.
void brightness_note_floor_write(void);
bool brightness_floor_following(void);
bool brightness_floor_stale(void);

// Gamma/CIE-corrected 0-1000 duty for a given 0-100 percent, using the
// config's own curve -- the same conversion brightness_task applies to
// whatever the active mode wants. Exported so any OTHER code that has to
// set display_set_brightness() directly (namely main.cpp's boot animation)
// lands on the exact same value, rather than reinventing the conversion and
// silently diverging from it. That divergence was a real bug: the boot
// animation used a plain linear pct*10, which -- because the CIE curve is
// steep at the dark end -- made a manual brightness of 1% boot up looking
// like roughly 5-6%, every single time, since brightness_task's own internal
// "what's actually on the PWM" bookkeeping was never told about the
// animation's direct hardware writes and had no reason to correct it.
uint16_t brightness_level_for_pct(int pct);

// Live preview while the app's slider is dragged: applied immediately and not
// persisted, and it holds until the next config change rather than being
// overwritten by the next tick. Passing <0 cancels the preview.
void brightness_preview(int pct);

// Cancels any active preview. Called when config changes, so a committed
// value takes over from the dragged one.
void brightness_cancel_preview(void);

// Sun position for /api/state. Both return false when the clock has no valid
// time yet, in which case sun mode has nothing real to report.
bool brightness_sun_elevation(float *deg);

bool brightness_sun_pct(int *pct);

#ifdef __cplusplus
}
#endif
