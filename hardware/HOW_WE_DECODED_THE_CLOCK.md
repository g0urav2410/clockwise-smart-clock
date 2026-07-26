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

The goal was total replacement: rip out the original brain, put an ESP8266 in
its place, and drive every LED ourselves.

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

**It's tempting to start by desoldering.** Everything after that point is easier
with the original still running beside you.

---

## Identifying the display drivers

The seven mystery chips turned out to be **TC5020EJ** constant-current LED
drivers — 16 outputs each, **112 outputs in total**, daisy-chained as shift
registers.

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

---

## Mapping 112 outputs to actual LEDs

Knowing you can light output 47 doesn't tell you *which* segment output 47 is.
There's no map, and guessing the arrangement is hopeless — the layout follows
the PCB's convenience, not human logic.

So we didn't guess. We wrote a **walking-bit test**: light exactly one output,
look at the clock, write down what lit, advance.

112 times.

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

A fourth MOSFET — labelled "CR" on the board — still has no known purpose.
Toggling it changed nothing visible. Some things stay unexplained.

---

## Two bugs that pretended to be software

Both of these cost real time by looking like firmware faults:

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

**When a symptom appears only at a particular brightness, suspect the power.**
Firmware doesn't know how bright the display is.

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
7. **Write it down while it's fresh.** The raw log in this folder was written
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
