#pragma once
#include <stdint.h>
#include "esp_err.h"

// The TC5020EJ chain: 7 chips x 16 outputs = 112 bits, so 14 bytes per frame.
#define DISPLAY_CHIPS      7
#define DISPLAY_OUTPUTS    (DISPLAY_CHIPS * 16)
#define DISPLAY_FRAME_LEN  (DISPLAY_OUTPUTS / 8)

#ifdef __cplusplus
extern "C" {
#endif

// Brings up SPI2 for the chain and LEDC for the output-enable PWM. Call once,
// before any other function here.
esp_err_t display_init(void);

// Shifts a full 112-bit frame out and pulses the latch. Bit 0 of frame[0] is
// the first bit sent over SPI, hence the first output shifted into the
// chain (physically ends up farthest down the chain from the MCU by the
// time shifting stops).
//
// SEGMENT_MAP.md's output numbers were transcribed from the ESP8266 build,
// which shifts bit-banged in the opposite direction (highest output first).
// Callers building a frame from that map must store output N at bit
// position (DISPLAY_OUTPUTS-1-N), not bit N, or every segment lands on the
// wrong physical pin -- confirmed on real hardware as a scrambled/shifted
// display before this was caught. main.cpp's set_out() does this mirroring;
// this function itself just sends whatever bit pattern it's given, in the
// order documented above.
esp_err_t display_write_frame(const uint8_t frame[DISPLAY_FRAME_LEN]);

// 0-1000 (tenths of a percent), so the dim end keeps resolution the ESP8266's
// whole-percent steps could not. Applied to the drivers' active-low OE, so the
// duty is inverted internally.
// Owned by the brightness task, which is the only caller. It passes a value
// already through the gamma curve, so this stays a linear write to the PWM --
// the curve is a policy decision and does not belong in a driver.
void display_set_brightness(uint16_t per_mille);

// Reconfigures the OE PWM's frequency at runtime (100-40000 Hz). Not
// persisted here -- the caller (the debug console's 'f' command) is
// responsible for that, same split as the ESP8266's `cfg.oeFreq` +
// analogWriteFreq(). Re-applies the current duty afterward, since
// ledc_timer_config() resets it.
bool display_set_oe_freq(uint32_t hz);

// There is no colon function: the colon is chain output 67 (see pins.h), so it
// is set as a frame bit like any other segment and inherits OE brightness.

// ---------------------------------------------------------------------------
// Manual/bring-up mode: light one output, or one chip's alternating outputs,
// by segment-map index (the same numbering SEGMENT_MAP.md, main.cpp's
// set_out(), and the ESP8266 build's own manual-mode commands all use, not
// this file's raw SPI wire order) -- for walking the physical chain and
// checking a segment map against reality, output number for output number.
// Same purpose and syntax as the ESP8266 build's single-char debug commands
// (bare number, c/n/p/x), exposed here as functions so http.cpp's debug
// console can drive it; main.cpp's display task checks
// display_manual_active() and calls display_manual_render() in place of its
// own rendering while active.
//
// This is also the tool that would have caught the C3 port's shift-order bug
// immediately: light output 0, look at the physical clock, see it's not
// where output 0 is supposed to be. It didn't exist yet when that bug shipped.
// ---------------------------------------------------------------------------
bool display_manual_active(void);

// Lights exactly one output by segment-map index (0..DISPLAY_OUTPUTS-1),
// clearing whatever was on before. Enters manual mode if not already in it.
void display_manual_set_output(int out);

// Turns on every other output (0,2,4...14) of one chip (0..DISPLAY_CHIPS-1),
// ADDED to whatever's already lit rather than replacing it -- lets you light
// several chips at once to sanity-check chip boundaries. Enters manual mode.
void display_manual_add_chip(int chip);

// Moves the single lit output from display_manual_set_output() forward/back
// by one and re-lights it. No-op if manual mode isn't active or was last
// entered via display_manual_add_chip() (there's no single position to step).
void display_manual_step(int delta);

// Blanks the manual frame. Stays in manual mode (still overriding the real
// clock face) until display_manual_resume() is called.
void display_manual_clear(void);

// Exits manual mode -- the display task goes back to showing the real time.
void display_manual_resume(void);

// Renders the current manual frame. Called by the display task instead of
// its own rendering while display_manual_active() is true.
void display_manual_render(uint8_t frame[DISPLAY_FRAME_LEN]);

#ifdef __cplusplus
}
#endif
