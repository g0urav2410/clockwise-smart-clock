# Bringing up a bare ESP32-C3-MINI-1

Notes for wiring a **bare module** — the silver-shielded SMD part with
castellated pads, no USB socket, no regulator, no headers. Not a dev board.

Everything here is checked against
Espressif's ESP32-C3-MINI-1 datasheet v2.2
(Tables 3-1, 4-1, 4-3, 6-2).

Purpose: prototyping the ESP32 port of Clockwise
for hardware PWM, which retires an entire class of flicker bug.

---

## The pins that exist

The module has 53 pads, but only **15 GPIOs** are brought out:

**IO0, IO1, IO2, IO3, IO4, IO5, IO6, IO7, IO8, IO9, IO10, IO18, IO19, IO20,
IO21**

Plus `3V3` (pad 3), `EN` (pad 8), and GND on pads 1, 2, 11, 14 and 36–53.

**GPIO11–17 do not exist on this module.** They're wired internally to the
in-package SPI flash. Don't go looking for them; general ESP32-C3 pinout charts
list them because the raw chip has them.

Three pads have jobs you need to respect:

| Pin | Job | What it means for you |
|---|---|---|
| **IO2** | strapping | Datasheet recommends pulling **high**, purely to avoid glitches. Doesn't select boot mode. |
| **IO8** | strapping | Must be **high** at reset to enter download mode. Floats by default. |
| **IO9** | strapping | **Low at reset = download mode.** Has an internal weak pull-up, so it boots normally if left alone. This is the BOOT button. |
| **IO18/IO19** | USB D− / D+ | Usable as ordinary GPIOs, but doing so kills USB. Don't. |

Boot mode, from Table 4-3: `IO9` high → run from flash. `IO9` low **and** `IO8`
high → download. Strapping values are latched at reset, so all three are normal
GPIOs afterwards.

---

## Minimum circuit to make it boot

Five things. Nothing here is optional.

```
        3.3V (≥500 mA)
          │
          ├──────────────┬─────────────► 3V3   (pad 3)
          │              │
        [10 µF]       [100 nF]           both as close to pad 3 as you can get
          │              │
         GND            GND

        3.3V ──[10 k]──┬──────────────► EN    (pad 8)
                       │
                    [1 µF]
                       │
                      GND
```

1. **3.3V, and it must be 3.3V.** Recommended range 3.0–3.6 V, absolute max
   3.6 V (Table 6-1). **5 V destroys it.** The module has no regulator.
2. **A supply that can deliver 500 mA.** Table 6-2 specifies this as a minimum,
   not a peak — WiFi transmit bursts are what it's for. A weak supply gives you
   brownout resets that look exactly like firmware crashes, which is a trap this
   project has already fallen into once on the ESP8266 side.
3. **Decoupling right at the pad**: 10 µF bulk + 100 nF. Long thin wires from a
   bench supply are an inductor; the caps are what stop the RF bursts sagging
   the rail.
4. **EN must never float** — the datasheet says so explicitly. 10 k to 3V3 plus
   1 µF to GND gives the power-on reset delay.
5. **Keep the antenna end clear.** One end of the module is a marked keep-out
   zone. No wires, no metal, no tape with foil, and don't lay it on anything
   conductive. Overhang the edge of whatever you mount it on.

---

## Programming it: solder a USB cable straight on

The C3 has **native USB** — a USB-Serial-JTAG peripheral in silicon. No FTDI, no
CH340, no auto-reset transistors.

Cut a USB cable and wire four conductors:

| USB wire | Goes to |
|---|---|
| D− (usually white) | **IO18** |
| D+ (usually green) | **IO19** |
| GND (black) | GND |
| VBUS (red) | **a 3.3V regulator's input** — never straight to 3V3 |

That's the whole programmer. `esptool` can usually put it into download mode by
itself over USB; if it won't, ground **IO9** while power-cycling, then release.

A momentary button from IO9 to GND is worth adding — one press and it's a BOOT
button. Add a second from EN to GND for reset if you like.

**VBUS is 5 V.** It goes to a regulator, and the regulator's output goes to 3V3.
Connecting it directly is the single most likely way to kill the module.

---

## Harvesting the dead Super Mini boards

Worth checking before building a supply from scratch. Look at what's on the dead
board:

- **A silver shielded module** (same shape as the bare one) — then its PCB is a
  ready-made carrier. Desolder the dead module with hot air and the footprint,
  USB-C socket, regulator and caps are all sitting there waiting.
- **A bare square chip with a separate PCB antenna trace** — no footprint match,
  but still harvest the **USB-C socket** and the **3.3V LDO** with its caps.
  Those are the two fiddly parts of the circuit above.

Either way the dead boards save the most annoying soldering. Check with a meter
that the LDO still regulates before trusting it.

---

## Pin plan for the Clockwise display chain

Avoids all three strapping pins for anything with an external pull, and puts the
shift-register lines on the native SPI pins so the chain can be clocked by
hardware instead of bit-banged.

| Signal | Pin | Why |
|---|---|---|
| Chain **DATA** | **IO7** | FSPID — native SPI MOSI |
| Chain **CLK** | **IO6** | FSPICLK |
| Chain **LATCH** | **IO10** | FSPICS0, or drive it as a plain GPIO |
| **OE** (brightness PWM) | **IO5** | LEDC hardware PWM — any pin works, LEDC is routed through the GPIO matrix |
| RTC **SDA** / **SCL** | **IO3** / **IO2** | I²C needs pull-ups to 3V3 anyway, which is exactly what IO2 wants |
| Button | **IO1** | plain input, internal pull-up |

The colon is **not** on a dedicated pin — an earlier revision of this table
said it was, and that was wrong, caught before anything was wired. Its
cathode is on spare chain output 67, so it blinks as an ordinary frame bit
and follows OE brightness like everything else, same as the ESP8266 build's
`COLON_OUT = 67`. See `pins.h`'s `COLON_CHAIN_OUTPUT`.

Left spare: IO0, IO4, IO8.

**UART0 stays free.** The debug console runs over native USB.

**OE brightness becomes hardware PWM.** LEDC generates it in silicon rather than
from a software timer that WiFi interrupts disturb. Every flicker problem
on the ESP8266 — the 20 kHz shimmer, the frequency ceiling, `dutyFloor` — traces
back to software PWM.

---

## Logic levels

The TC5020EJ drivers were characterised in this project at 3.3–4 V and worked
fine driven at 3.3 V from the ESP8266, so the C3's 3.3 V outputs are a direct
swap. No level shifter, same as before.

The C3 sources 40 mA and sinks 28 mA per pin at full drive strength (Table 6-3),
far more than shift-register inputs need.

---

## First thing to check

Power it, flash a blink, confirm WiFi associates. **Establish that before
attaching anything else.** A module that won't boot because EN is floating looks
identical to one that won't boot because of the thing you just soldered to it.
