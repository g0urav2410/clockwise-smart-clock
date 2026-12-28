# How we decoded the clock

A commercial wall clock arrived with no schematic, no datasheet for its main
chip, and no documentation of any kind. It now runs firmware we wrote. This is
how the gap was crossed.

The [raw investigation log](REVERSE_ENGINEERING.md) has every measurement and
dead end as it happened. This is the readable version — what we did, what
surprised us, and what we'd tell anyone attempting the same thing.

---

## The situation

An **Ajanta Quartz OLC-501 SMD**: seven-segment LEDs for time, date, month,
year, and days of the week. Inside, a 24-pin microcontroller with markings that
match no public datasheet, seven unknown 24-pin chips, four MOSFETs, and a
real-time clock.

It was also far too bright. At night it threw light straight into the eyes of
anyone trying to sleep, and that is why this project exists: all we wanted was a
way to turn it down.

To control the brightness, we had to control the display. So the goal became
total replacement: rip out the original brain, put an ESP8266 in
its place, and drive every LED ourselves.

![The untouched OLC-501 board: seven driver chips spread between the LEDs, with the regulator in the middle](../docs/images/02-original-board.jpg)

![The unmarked 24-pin microcontroller next to its programming header, with the SD3078 clock chip on the right](../docs/images/04-mcu-and-rtc.jpg)

Page 1 of the notebook, written before anything was unsoldered:

![Handwritten page: the goal, the unlabelled MCU with the few pins identified so far, and the RTC pinout](../docs/images/notes-1-goal-mcu-rtc.jpg)

Which meant first understanding a board nobody had documented.

---

## Rule one: capture everything before you break anything

The single most useful decision was writing a **pre-desolder checklist**.

The original MCU was the only thing that knew how to drive this display
correctly. The moment it came off the board we'd lose the live signals, the
working behaviour to compare against, and any chance of tracing which of its
pins did what.

So nothing was removed until we had:

- every control line traced from the chip to its destination
- voltages on every rail, measured at **two** brightness levels
- a photograph and pin-by-pin map of the MCU itself
- logic levels confirmed (did we need a level shifter? no, as it turned out)

![Handwritten map of the MCU footprint, drawn from the copper side, with each traced signal labelled](../docs/images/notes-6-mcu-footprint.jpg)

**It's tempting to start by desoldering.** Everything after that point is easier
with the original still running beside you.

---

## Identifying the display drivers

The seven mystery chips turned out to be **TC5020EJ** constant-current LED
drivers — 16 outputs each, **112 outputs in total**, daisy-chained as shift
registers.

![Close-up of one TC5020EJ LED driver with its current-setting resistor](../docs/images/03-led-driver-tc5020ej.jpg)

![Handwritten TC5020EJ pinout: 16 constant-current outputs, data, clock, latch and output enable](../docs/images/notes-2-led-driver-pinout.jpg)

Finding the real datasheet mattered enormously. It gave us the pinout, and more
importantly the **latch behaviour**: `LE` high makes the shift register
transparent to the outputs, `LE` low holds them. So the sequence is: shift 112
bits in with `LE` low, then pulse it to display them.

It also told us clock data shifts on the **rising** edge — the kind of detail
that turns "nothing works and I don't know why" into a working display.

### Finding the first chip in the chain

With seven identical chips wired in a row, which one does the data enter?

The answer is structural: **chip #1 is the one whose data-in comes from the
original MCU rather than from another chip's data-out.** Every other chip is fed
by its neighbour. One continuity check per chip and the chain's direction falls
out.

From there, three traces to cut:

| Chip #1 pin | Signal | Went to MCU pin |
|---|---|---|
| 2 | Data | 8 |
| 3 | Clock | 17 |
| 4 | Latch | 3 |

Clock and latch are shared across all seven chips. Cut those three, wire the ESP
in their place, and the display belongs to you.

![The D1 Mini lying on the board with hair-thin wires running to the driver chips](../docs/images/09-wiring-the-driver-chain.jpg)

---

## Mapping 112 outputs to actual LEDs

Knowing you can light output 47 doesn't tell you *which* segment output 47 is.
There's no map, and guessing the arrangement is hopeless — the layout follows
the PCB's convenience, not human logic.

So we didn't guess. We wrote a **walking-bit test**: light exactly one output,
look at the clock, write down what lit, advance.

112 times.

![LEDs lit across the bare board with the D1 Mini in control](../docs/images/12-it-lives.jpg)

Each result went straight into the notebook. First which chip owns which digits,
then the output number of every single segment:

![Handwritten list: chips 1 to 7 and the part of the display each one drives](../docs/images/notes-3-chip-to-digit-map.jpg)

![Handwritten segment map for hours, minutes, date, month and days, with an output number on every segment](../docs/images/notes-4-time-date-segment-map.jpg)

![Handwritten segment map for the year digits](../docs/images/notes-5-year-segment-map.jpg)

The result is [SEGMENT_MAP.md](SEGMENT_MAP.md), and it's the reason the firmware
can render anything at all. Tedious, and completely reliable — which beats
clever and wrong.

**The same principle applied to bit order.** We deliberately refused to assume
whether data was most- or least-significant-bit first, or which chip came first
in the stream. The walking-bit test answers both as a side effect.

---

## The power tree, and knowing when to stop

Both supply rails **sag under load** — the input drops about a volt between a
dim display and a bright one. That matters, because an ESP8266 briefly pulls
~300mA when its WiFi transmits, and hanging that off a soft rail causes resets.

![The board’s original voltage regulator](../docs/images/05-voltage-regulator.jpg)

![Handwritten page: perfboard layout, the note that 5V drops to 4.2V at full brightness, and the ESP8266 pin assignments](../docs/images/notes-7-perfboard-and-pinout.jpg)

Two findings shaped the whole build:

**The regulator's output follows its sagging input.** The logic rail measured
~3.97V dim and ~3.3V bright. Nothing was broken — the input was simply soft.

**The ESP gets its own supply.** It taps the raw input and uses its own onboard
regulator, isolated from the display's rail. (Much later this proved doubly
right: an external buck converter *did* brown out at full brightness, because
the sagging 5V fell below its minimum input. The onboard regulator tolerates
what the buck couldn't.)

Then, deliberately, we **stopped**:

> *"POWER INVESTIGATION — CLOSED (enough known). Exact rail topology not fully
> resolved from in-circuit readings — and doesn't need to be."*

The exact regulator topology was never fully pinned down. It didn't need to be.
We knew the input range, that ground was common, that the chain runs at 3.3–4V,
and that the ESP's logic levels were valid. That was sufficient to build on.

**Knowing which unknowns are safe to leave unknown is a skill.** Investigation
can absorb unlimited time.

One hard-won measurement lesson: **stop probing resistance in-circuit.**
Parallel paths through the rest of the board give readings that look meaningful
and aren't. Compare voltages instead.

---

## The I2C problem, and a neat escape

The real-time clock sits on that ~4V rail. Its I2C pull-up resistors would
therefore put **4V on the bus** — above the ESP8266's 3.6V maximum. Damage
territory.

The obvious fix is moving the RTC to a 3.3V supply. The better one exploits how
I2C actually works.

**I2C is open-drain.** No device ever drives the line high; they only pull it
*low*, and a pull-up resistor provides the high level. So whatever voltage the
pull-ups are connected to *is* the bus's high level.

Source the pull-ups from the **ESP's own 3.3V pin** and the bus tops out at
3.3V — safe. The RTC still reads it fine, because its threshold for "high" is
about 2.8V. The RTC keeps its original supply, nothing is moved, and two
resistors solve it.

![Wires tapped onto the legs of the RTC chip](../docs/images/07-tapping-the-rtc.jpg)

---

## Four MOSFETs, and a surprise

Four MOSFETs gate different parts of the display. Working out what each one did
produced the build's most important rule:

**A MOSFET that feeds the driver chips' own supply must be hardwired on, never
switched.** Brightness is controlled by the drivers' output-enable pin instead.
Only separately-powered things get switched directly.

Then the colon surprised us.

We assumed it was on the chain like everything else. It isn't. Its **anode** is
on a permanently-powered rail, and its **cathode is switched straight by an MCU
pin** — ground-side blink control, entirely outside the shift-register chain.

Which means after removing the MCU, the colon needs its own ESP pin. Miss that
and everything works except the blinking colon, with no obvious reason why.

![A transistor and two resistors soldered in mid-air to test switching the colon LEDs, with “Direct I/O driven” written on the board](../docs/images/08-transistor-test.jpg)

A fourth MOSFET — labelled "CR" on the board — still has no known purpose.
Toggling it changed nothing visible. Some things stay unexplained.

---

## Four bugs that pretended to be software

All of these cost real time by looking like firmware faults:

**Ghosting.** The date, day and month digits showed faint light on segments that
should have been dark, but only at low brightness. Not a rendering bug. Those
three drivers share a rail gated by one MOSFET, and it couldn't supply the
combined current transient when several chips switched together at the
brightness-PWM rate. The driver's own datasheet notes its current-spike
mitigation works per-chip, not across chips. Fixed by bypassing that MOSFET and
adding local decoupling — a hardware fix for what looked like a software
problem.

**Random reboots at full brightness.** Logged as "Power On" resets, so it looked
like a crash. It was the LED load sagging the 5V rail to ~4.2V, below the
external buck converter's minimum input, collapsing its output. Powering the ESP
from its own onboard regulator fixed it permanently.

**A faint pulsing in the LEDs.** It appeared after a radar presence sensor was
added to the clock. The first theory was timing: the ESP8266 makes its
brightness signal in software, so perhaps the sensor's constant serial traffic
was disturbing it. Then the same pulsing showed up on an ESP32-C3, which makes
that signal in hardware and can't be disturbed that way. Theory dead. Cutting
the sensor's power wire stopped it at once: the sensor's own current draw was
rippling the supply. A capacitor near the ESP made no difference. In the end the
sensor came off the clock altogether and became a project of its own.

![The radar presence sensor fitted to the clock board](../docs/images/10-presence-sensor.jpg)

**Random segments.** The best one, because it was so convincingly wrong:

![The clock showing scrambled digits and several weekdays at once](../docs/images/14-random-segments-fault.gif)

*([Full-quality video](../docs/images/14-random-segments-fault.mp4))*

Segments switched themselves on and off and several weekdays lit together. The
firmware only ever lights one weekday, so this could not be a logic bug.
Meanwhile the ESP was perfectly healthy: WiFi up, no crash, and brightness still
adjustable from the phone while the digits were garbage. That narrowed it to the
data travelling down the chain of driver chips.

The first time, a reboot cleared it, and since there had been power cuts it was
written down as a one-off electrical glitch. **That was wrong.** It came back, and
the real cause was cold solder joints on the driver chips. Reflowing the chips
fixed it.

A reboot that "fixes" an intermittent fault hasn't told you anything about the
cause. On a hand-reworked board, check the joints first.

**When a symptom appears only at a particular brightness, suspect the power.**
Firmware doesn't know how bright the display is.

---

## Where it ended up

The dimmer came first: a slider from full glare down to a faint glow. Then came
the schedule, brightness that follows the sun, the app and Home Assistant. The
clock now dims itself every night, which is all it was ever meant to do.

The temporary wiring gave way to a tidy loom behind the case:

![The D1 Mini with its final colour-coded wiring](../docs/images/13-esp8266-final-wiring.jpg)

![The finished clock face showing the time, weekday and full date](../docs/images/15-clock-face.jpg)

---

## What we'd tell someone doing this

1. **Capture before you destroy.** The original chip is your best reference right
   up until you remove it.
2. **Find the real datasheet.** Hours of guessing versus a table that tells you
   the latch behaviour and clock edge.
3. **Discover, don't assume.** Bit order, chip order, segment layout — a walking
   bit answers all three and can't be wrong.
4. **Decide what you don't need to know.** Then write down that you decided it.
5. **Voltages, not in-circuit resistance.** Parallel paths lie.
6. **Brightness-dependent bugs are power bugs.**
7. **Intermittent means joints.** Reflow before you theorise.
8. **Write it down while it's fresh.** The raw log in this folder was written
   during the work, and it's the only reason this account can be accurate.

---

## Where the details live

- **[REVERSE_ENGINEERING.md](REVERSE_ENGINEERING.md)** — the raw log, kept as-is
  including the dead ends. Its pin numbers predate the final firmware; the
  [main README](../README.md) has the shipped pinout.
- **[SEGMENT_MAP.md](SEGMENT_MAP.md)** — all 112 outputs mapped to physical LEDs.
- **[GHOSTING_TEST_GUIDE.pdf](GHOSTING_TEST_GUIDE.pdf)** — the full ghosting
  investigation.
- **[firmware/](../firmware/)** — what all of it turned into.
