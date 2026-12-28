#pragma once
#include "driver/gpio.h"

// Pin map for the ESP32-C3 port. Rationale and the datasheet references live
// in ../HARDWARE.md -- read that before changing anything here.
//
// Only 15 GPIOs exist on an ESP32-C3-MINI-1: IO0-IO10 and IO18-IO21. GPIO11-17
// are wired to the in-package flash and are not brought out, whatever a generic
// ESP32-C3 pinout chart shows.
//
// IO2, IO8 and IO9 are boot strapping pins. Nothing below drives them with an
// external pull except I2C, which pulls IO2 high -- the direction the datasheet
// recommends anyway.

// --- Display: 7x TC5020EJ shift registers -------------------------------
// On the native SPI pads so the chain is clocked by hardware rather than
// bit-banged. 112 bits per frame; latch is driven manually because the
// registers want it pulsed after the full frame, not per byte.
#define PIN_DISP_DATA   GPIO_NUM_7    // FSPID  (MOSI)
#define PIN_DISP_CLK    GPIO_NUM_6    // FSPICLK
#define PIN_DISP_LATCH  GPIO_NUM_10   // FSPICS0, driven as plain GPIO

// Brightness, via the drivers' active-low output-enable. LEDC generates this
// in silicon -- the reason for the whole port. Every flicker problem
// comes from the ESP8266 making this in software, where WiFi
// interrupts disturb the timing.
#define PIN_DISP_OE     GPIO_NUM_5

// The colon is NOT on a dedicated pin. An earlier revision of this file said
// it was, and that was wrong: on the built hardware its cathode was rewired to
// spare chain output 67, so it blinks as an ordinary frame bit and its
// brightness follows OE like everything else. See
// ../../hardware/SEGMENT_MAP.md, which records it as verified
// working, and the ESP8266 build's COLON_OUT = 67.
//
// Caught before anything was wired. Had it stood, the colon would simply never
// have blinked, and GPIO4 would have been driven for nothing.
#define COLON_CHAIN_OUTPUT  67

// --- SD3078 RTC (I2C @ 0x32) --------------------------------------------
// SCL on IO2 deliberately: I2C needs pull-ups to 3V3, and IO2 wants to be
// pulled high at boot anyway.
#define PIN_I2C_SDA     GPIO_NUM_3
#define PIN_I2C_SCL     GPIO_NUM_2
#define I2C_ADDR_RTC    0x32

// --- Reset button --------------------------------------------------------
// Momentary to GND with the internal pull-up. 3s WiFi reset, 8s factory,
// 15s cancel, same tiers as the ESP8266 build.
#define PIN_BUTTON      GPIO_NUM_1

// Spare and unassigned: IO0, IO8, and UART0 (IO20/IO21).
