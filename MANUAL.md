# Clockwise — manual

An Ajanta OLC-501 wall clock with the original controller replaced by a Wemos D1
Mini (ESP8266). It keeps time from an SD3078 RTC, corrects itself from NTP,
dims itself, and is controlled from an Android app over plain HTTP on your own
WiFi — no cloud, no account, no broker required.

- [Hardware](#hardware)
- [How brightness works](#how-brightness-works)
- [Brightness curves](#brightness-curves)
- [PWM frequency and flicker](#pwm-frequency-and-flicker)
- [Brightness modes](#brightness-modes)
- [Sun mode](#sun-mode)
- [Time and the RTC](#time-and-the-rtc)
- [HTTP API](#http-api)
- [Config reference](#config-reference)
- [Serial commands](#serial-commands)
- [Updating firmware](#updating-firmware)
- [Location and timezone](#location-and-timezone)
- [Resetting the clock](#resetting-the-clock)
- [Troubleshooting](#troubleshooting)

---

## Hardware

| Part | Detail |
|---|---|
| Display | Ajanta OLC-501, 112 LED segments via shift registers, constant-current drivers |
| Controller | Wemos D1 Mini (ESP8266) |
| RTC | SD3078 over I²C at address `0x32` |
| Presence | HLK-LD2402 24GHz mmWave radar, on the ESP's hardware UART — engineering mode, full data. Driver: the standalone [LD2402](https://github.com/g0urav2410/LD2402) library |

### Pins

| Signal | GPIO | Notes |
|---|---|---|
| `PIN_SDI` | 13 | shift register data |
| `PIN_CLK` | 12 | shift register clock |
| `PIN_LE` | 5 | latch enable |
| `PIN_OE` | 14 | output enable — **active low**, PWM'd for brightness |
| `PIN_SDA` | 0 | I²C to RTC |
| `PIN_SCL` | 2 | I²C to RTC |
| `PIN_BUTTON` | 4 (D2) | reset button — see below |
| UART RX/TX | 3 / 1 | HLK-LD2402 radar (TX→RX, RX→TX), 115200 8N1 |

**The UART is the radar's alone — there is no serial command console.** The
sensor's binary data would otherwise be misread as console commands (it blanked
the display).

**USB flashing needs the sensor disconnected.** The sensor and the USB-serial
chip both drive the same RX pin, and in engineering mode the sensor streams
continuously (~775 bytes/s), which garbles the uploader's handshake — the board
enters its bootloader and then times out waiting for a clean packet. Pull the
sensor's power (or just its **T** wire) before flashing over USB and put it back
afterwards. **With the sensor connected, OTA is the only way in** — so keep OTA
working.

Brightness is **only** ever changed by PWM on `PIN_OE`. Because OE is active
low, the firmware writes `1023 - duty`: a larger duty means a brighter display.

The button wires between **D2 and GND**, the ordinary way: the internal
pull-up holds it HIGH when idle and pressing pulls it LOW. No external resistor.

D2 is one of the five ESP8266 pins with no boot-time role (the mmWave sensor is
on the hardware UART, not D2). The button was previously on D0, which
sits in the RTC domain, can read HIGH around reset, and has a pull-**down** that
only exists under `INPUT_PULLDOWN_16` — plain `INPUT` left it floating, and
floating noise here reads as a reset. **D0 is now spare.**

---

## How brightness works

Three numbers are involved, and confusing them causes most of the head-scratching:

- **Percent (0–100)** — what you set in the app, what the API speaks, what gets
  stored in config.
- **Duty (0–1023)** — the actual PWM value on the pin. This is what the LEDs
  respond to.
- **The curve** — how percent maps onto duty. This is where the interesting
  behaviour lives.

The mapping is deliberately *not* a straight line, because your eye isn't
linear. Going from duty 10 to 20 doubles the light and is obvious; going from
500 to 510 is invisible. A good curve makes each 1% step *look* like the same
size change.

Transitions between levels are faded in **duty** space, not percent, and
throttled to ~50 Hz. Fading in percent was too coarse at the dim end — 2% to 1%
is only two steps to move through, which is a jump with extra ceremony. In duty
those same levels are ten steps apart.

---

## Brightness curves

Set in the app under **Settings → Advanced → Display tuning**. Four options
(`gamma`: 100 Linear, 180 Standard, 220 Strong, 0 Even):

### Duty produced at each slider percent

| pct | Linear | Standard | Strong | Even |
|---|---|---|---|---|
| 1 | 10 | 1 | 1 | 1 |
| 2 | 20 | 1 | 1 | 2 |
| 3 | 31 | 2 | 1 | 3 |
| 4 | 41 | 3 | 1 | 5 |
| 5 | 51 | 5 | 1 | 6 |
| 10 | 102 | 16 | 6 | 12 |
| 20 | 205 | 56 | 30 | 31 |
| 30 | 307 | 117 | 72 | 64 |
| 50 | 512 | 294 | 223 | 188 |
| 75 | 767 | 610 | 543 | 494 |
| 100 | 1023 | 1023 | 1023 | 1023 |

### Distinct levels — how many slider positions actually change anything

| Range | Linear | Standard | Strong | Even |
|---|---|---|---|---|
| 1–5% | 5/5 | 4/5 | **1/5** | 5/5 |
| 1–10% | 10/10 | 9/10 | 6/10 | 10/10 |
| 1–20% | 20/20 | 19/20 | 16/20 | 20/20 |
| 1–100% | 100/100 | 99/100 | 96/100 | 100/100 |

### What each one is

**Linear** (`gamma: 100`) — duty tracks percent directly. Every position is
distinct, but the step *sizes* are wrong: 1%→2% doubles the light while
99%→100% is imperceptible. This is what makes the dim end feel steppy.

**Standard** (`gamma: 180`) — a power curve. Evens the steps out, costs one
level at the very bottom.

**Strong** (`gamma: 220`) — a stronger power curve. It collapses **1–5% onto a
single duty value**. It appears smooth down there only because nothing is
changing — four of those five slider positions do nothing at all.

**Even** (`gamma: 0`) — the CIE 1931 lightness curve, which is what human
brightness perception actually follows. The only option that keeps every percent
a distinct level *and* keeps the steps perceptually even. Lands exactly on duty
1 at 1% and duty 1023 at 100%, so nothing falls off either end.

**Recommended: Even.** It is what Strong is trying to be, without the dead zone.

### The floor nobody can beat

All four curves share the same worst-case jump: **2×**, at the very bottom,
where the only step available is duty 1 → duty 2. That is a hardware limit of
10-bit PWM, not a curve problem. `dutyFloor` (default 1) sets the lowest
non-zero duty; raise it if very short pulses shimmer.

---

## PWM frequency and flicker

`oeFreq` sets the PWM frequency (100–40000 Hz, default 1000).

**Higher is not better.** Higher frequency means shorter pulses, and the
ESP8266's PWM is generated in software — WiFi interrupts jitter the timing by
roughly a microsecond. When a pulse is only a couple of microseconds long, a
microsecond of jitter is a large fraction of it, and you see flicker.

Pulse width at 1 kHz:

| pct | Linear | Standard | Strong | Even |
|---|---|---|---|---|
| 1% | 9.8 µs | 1.0 µs | 1.0 µs | 1.0 µs |
| 2% | 19.6 µs | 1.0 µs | 1.0 µs | 2.0 µs |
| 5% | 49.9 µs | 4.9 µs | 1.0 µs | 5.9 µs |
| 10% | 99.7 µs | 15.6 µs | 5.9 µs | 11.7 µs |

Any curve other than Linear sits near 1 µs at the dim end.

**The flicker had a root cause, and it is fixed.** ESP8266 modem sleep suspends
and wakes the radio periodically, and every wake is a burst of interrupts — the
jitter that stretches short pulses. It used to flicker visibly at 10–20 kHz.
With `WIFI_NONE_SLEEP` set, 20 kHz on the Even curve at 2% brightness stayed
steady through 3,779 requests in two minutes (~31/sec), which is the worst case
in every dimension at once: shortest pulses, highest frequency, heaviest radio
traffic.

So the old "keep it at 1 kHz" rule no longer applies. The default remains 1000
because it has the most margin and nothing needs more, but 20 kHz is a tested,
supported choice.

If the dim end ever shimmers again, in order of preference:

1. Check `WIFI_NONE_SLEEP` is still being set after WiFi connects — this was the
   original cause
2. Drop `oeFreq` to 1000, then 500 — doubles every pulse width
3. Raise `dutyFloor` to 3 — never produce a pulse shorter than ~3 µs
4. Use the Linear curve — much longer pulses, at the cost of steppiness

---

## Brightness modes

Set in the app under **Automations**. Exactly one is active at a time, and
**each mode remembers its own levels** — changing brightness in one does not
affect the others.

| Mode | `mode` | Stores | Behaviour |
|---|---|---|---|
| Manual | 0 | `manual` | Stays where you put it. Restored on boot. |
| Schedule | 1 | `full`, `night` | Two levels by clock time, with a timed ramp between. |
| Sun | 2 | `sunFull`, `sunNight` | Follows the real sun for your location. |

**Schedule** uses `nightStart`/`nightEnd` (whole hours, wraps past midnight) and
`transition` minutes to ramp rather than switch.

All automatic changes run from the RTC on the device itself. **No WiFi, phone,
or broker is needed** — if the network is down the clock still dims correctly.

---

## Sun mode

Brightness follows the sun's height for your location, computed on the ESP from
its own RTC date/time plus the configured latitude and longitude. There is no
external data source and no network dependency; it is pure astronomy, the same
NOAA approximation used everywhere.

The curve is scaled to **each day's own peak** rather than a fixed angle:

```
t = (sin(elevation) - sin(twilight floor)) / (sin(peak today) - sin(twilight floor))
brightness = sunNight + (sunFull - sunNight) * t
```

Scaling to the day's own peak matters because the sun's maximum height changes
with latitude and season. An earlier version ramped between two fixed angles,
which meant brightness sat pinned at maximum for about ten hours a day in summer
and under five in winter. Scaling to the peak is self-adjusting and needs no
tuning. `sunHigh` is what used to set that ceiling; it is still stored but
nothing reads it.

Subtracting the twilight floor matters too, and its absence was a real bug: the
formula used to be `sin(elevation) / sin(peak)`, and sine of a *negative*
elevation is negative, so everything after sunset clamped to zero. Brightness
dropped to the night level the instant the sun crossed the horizon and the dusk
setting could never do anything.

### Twilight

Two settings, one for each end of the day, because the sun is symmetric but the
use of a clock isn't — you are awake in the evening and asleep before dawn.

| Setting | Range | Effect |
|---|---|---|
| `sunDawn` | −24° to +20° | Positive waits until the sun is properly up before brightening; negative starts before sunrise |
| `sunDusk` | −24° to +20° | Negative keeps light after sunset |

Stored as angles rather than minutes because angles are the real definition of
twilight and behave sensibly at any latitude — "30 minutes after sunset" stops
meaning anything far north, where in summer the sun barely sets. The app shows
the resulting offset in minutes, so you never have to think in degrees.

The cost is a small seasonal drift: measured at 33°N, an angle worth 32 minutes
in July gives 28–33 across the year. That's under a minute of change per three
weeks.

Roughly, at 33°N: −6° ≈ 32 min, −12° ≈ 66 min, −24° ≈ 143 min, +10° ≈ 51 min
after sunrise, +20° ≈ 101 min.

### The day curve

The app draws the whole day as a filled curve — height is brightness, daylight
warm and night cool, with sunrise, peak, sunset and daylight length underneath at
one-minute resolution. It replaced a row of shaded blocks, which couldn't show
the middle hours differing because the eye can't rank opacity that finely.

The day's sun positions are computed once and cached, so the twilight sliders can
show the time an angle produces on every frame of a drag.

### Testing sun mode without waiting for dusk

`firmware_pio/tools_fake_sun.py` shifts the clock's longitude to fake a
different sun position, leaving the RTC untouched:

```
py tools_fake_sun.py --host 192.168.0.50 25        aim sun mode at 25%
py tools_fake_sun.py --host 192.168.0.50 restore   put the real longitude back
```

While faking, the app's day strip will disagree with reality — it is drawn from
the same fake longitude. Always restore when finished.

---

## Time and the RTC

The SD3078 runs in **12-hour mode**. The hour register packs flags into its top
bits, so a raw dump does not read as a decimal hour:

```
0x27  =  0 0 1 0 0 1 1 1
         │ │ │ └───────┘
         │ │ │     └── BCD hour = 7
         │ │ └──────── bit5 = 1 → PM
         │ └────────── bit6 unused
         └──────────── bit7 = 0 → 12-hour mode
```

`0x27` is therefore **7 PM**, not hour 27. The other registers (minutes, date,
month, year) have no flag bits, so their hex digits read as decimal.

Internally the firmware passes 24-hour integers and the API reports 24-hour
strings — both are just unambiguous formats. The display itself shows 12-hour.

**NTP** runs at boot, on demand from the app, and daily at 03:00 if `autoSync`
is on. It only writes the RTC when drift exceeds **2 seconds**, so repeated
syncs do not wear the chip.

Leading zeros on the minutes are blanked by default: on the hour both minute
digits go dark, and `:01`–`:09` drops the tens digit. That is a design choice,
not a fault — and it is now optional, see
[Leading zero on minutes](#leading-zero-on-minutes). The **hour** can never be
padded: its tens digit is a half-digit wired only for `1`.

---

## HTTP API

Plain HTTP on port 80. If an API token is set, requests need Basic auth.

| Method | Path | Purpose |
|---|---|---|
| GET | `/api/info` | name, firmware version, IP, chip ID, whether auth is required, static device-health facts (see below) |
| GET | `/api/state` | live values — see below |
| GET | `/api/config` | all persisted settings |
| POST | `/api/config` | patch any subset of settings; **saves to flash** |
| POST | `/api/name` | rename the clock |
| POST | `/api/brightness` | `{"v": 0-100}` — live preview, **not** persisted |
| POST | `/api/cmd` | `{"cmd": "sync"}` or `{"cmd": "reboot"}` |
| GET | `/api/log` | recent notable events (NTP, calibration, sensor recovery, config changes, boot) — see [Device log](#device-log--debug-console) |
| POST | `/api/debugcmd` | `{"cmd": "s"}` — runs one debug-console command over HTTP, same set as the USB console |
| POST | `/update` | OTA firmware upload — HTTP Basic auth (`admin` / PIN), optional `md5` field, see [Updating firmware](#updating-firmware) |

Errors are uniform: **401** wrong or missing PIN, **400** malformed body, **409**
the sensor is mid-exchange (retry shortly), **504** the sensor isn't answering
at all, **413** body too large.

`/api/state` returns:

```json
{"time":"19:24:13","date":"2026-07-18","dow":6,"rtcOk":true,
 "sunElev":17.83,"sunPct":15,"brightness":15,"presence":false,
 "lastSync":"2026-07-18 19:21:51 Sat","rssi":-65,"uptime":90,
 "mqttConnected":false,"manualMode":false,
 "freeHeap":31992,"heapFragPct":2,"maxFreeBlock":31480,"loopHz":18428}
```

`manualMode`/`freeHeap`/`heapFragPct`/`maxFreeBlock`/`loopHz` are
device-health/state fields — see [Device health](#device-health).
`maxFreeBlock` was added in firmware 0.3.1; older firmware omits it.

`/api/brightness` sets the light immediately without saving, and holds off the
scheduler for a few seconds so a preview isn't instantly overwritten. Use it for
slider drags; persist the final value with `/api/config`.

**The server handles one connection at a time.** Clients should serialise
requests rather than firing them in parallel.

---

## Config reference

Every key below is readable from `GET /api/config` and settable by posting a
subset to `POST /api/config`.

| Key | Default | Meaning |
|---|---|---|
| `name` | `Clockwise` | display name |
| `mode` | 0 | 0 manual · 1 schedule · 2 sun |
| `manual` | 100 | Manual mode's level |
| `full` | 100 | Schedule daytime level |
| `night` | 0 | Schedule night level |
| `nightStart` | 23 | night begins, whole hour |
| `nightEnd` | 6 | night ends, whole hour |
| `transition` | 30 | ramp length in minutes |
| `sunFull` | 100 | Sun mode midday level |
| `sunNight` | 0 | Sun mode night level |
| `lat` / `lon` | 20.59 / 78.96 | location for sun maths |
| `tz` | `IST-5:30` | POSIX TZ rule, set from Settings → Device → Location & timezone. Carries the region's DST rule, which newlib applies on every NTP resync — set once, correct forever |
| `sunDawn` | −6 | morning twilight floor, −24 to +20 |
| `sunDusk` | −6 | evening twilight floor, −24 to +20 |
| `sunLow` | −6 | legacy alias — reads as both, served as `sunDusk` |
| `sunHigh` | 25 | legacy, nothing reads it |
| `fade` | 1500 | fade duration in ms |
| `gamma` | 100 | 0 = Even (CIE) · 100–300 = power curve |
| `dutyFloor` | 1 | lowest non-zero PWM duty |
| `oeFreq` | 1000 | PWM frequency in Hz |
| `zeroPad` | Minutes as `05` rather than the leading digit blanked (hour can't be padded — half-digit) |
| `logo` | true | logo LED |
| `autoSync` | true | daily 03:00 NTP check |
| `timeout` | 300 | presence timeout, seconds |
| `mqttHost` / `mqttPort` / `mqttUser` | — | optional broker |
| `serialDebug` | false | USB debug console armed (sensor paused while armed + unplugged) |
| `autoReboot` | false | scheduled restart on/off — see [Device health](#device-health) |
| `autoRebootDays` | 7 | days between scheduled restarts (app offers 1/7/30 presets) |
| `autoRebootHour` | 4 | hour of day (0-23, device time) the scheduled restart fires |

`sched` is a legacy boolean kept for older MQTT clients. Sending it alone forces
Manual or Schedule; sending `mode` in the same payload takes precedence.

---

## Serial console — behind a toggle

The hardware UART is normally the HLK-LD2402 radar's; the sensor's binary data
would be misread as commands (it blanked the display), so the serial console is
**off by default**. Everything the old console did is now done through the app /
`/api/*` and OTA.

If you do need the console (bench work, a repair), there's a persisted toggle —
**Settings → Presence sensor → USB serial debug** (`serialDebug` in
`/api/config`). How it behaves, simply:

- **Off (default):** UART is the sensor's; no console.
- **On + sensor still plugged in:** the sensor keeps working; the console stays
  **asleep**. Flipping the toggle can't break anything.
- **On + sensor unplugged:** ~2 s after the stream stops, the console **wakes
  up** — the same command set listed in
  [firmware/SERIAL_COMMANDS.md](firmware/SERIAL_COMMANDS.md).

USB *flashing* works regardless of the toggle. Turn it off to return to normal.

---

## Device health

The ESP8266 has no real task scheduler and so no "CPU load %" to report — the
closest useful equivalent, shown in **Settings → Device → Device health**:

| Field | Meaning |
|---|---|
| Free memory | RAM headroom. Steadily shrinking over days/weeks would mean a leak — a single reading swinging around minute to minute is normal and not the same thing. |
| Memory fragmentation | How chopped-up the free RAM is, as a %. A live, noisy snapshot (bounces with whatever the clock is doing at that instant). It's derived from the two numbers either side of it rather than measured on its own, so prefer *Largest free block* when actually investigating. |
| Largest free block | The biggest single run of free bytes, and the number that really decides whether the next allocation succeeds. Free memory can look comfortable while being scattered into holes too small to use — if this figure falls while free memory holds steady, that's fragmentation for real. Firmware 0.3.1+. |
| Main loop rate | How many times/sec the firmware's main loop completes. The closest thing to "how busy is it" — dips while the firmware is mid-exchange with the sensor (a settings read, a threshold save) or during an OTA. Serving HTTP no longer affects it: the web server is asynchronous. **Only compare this against itself within one firmware version.** Each build has its own baseline (the chip runs code from flash through a small instruction cache, and rebuilding shifts the layout), so a lower number after an update is normal and means nothing. A sudden drop *without* a firmware change is the signal worth acting on. |
| CPU speed | Fixed setting (80/160MHz), not a live load. |
| Firmware storage used | Flash space the firmware occupies vs. what's left. |
| Last reboot cause | Power-on, crash/watchdog, or a software restart (e.g. after OTA). |

### Scheduled restart

Optional, **off by default** — an experiment to opt into, not a default
behavior. Firmware 0.3.1 removed the firmware's own biggest contributor —
responses are now built in a single correctly-sized allocation instead of a
grow-copy-discard chain — but the web server's own in-flight connection buffers
still allocate and free as clients come and go, so some fragmentation is
inherent; a scheduled restart just resets it to 0 instead. **Settings → Device → Scheduled restart**:
a toggle, a Day/Week/Month interval, and an hour-of-day slider (device time,
defaults to 4am — after the nightly NTP sync). Turning it on doesn't fire an
immediate restart; the schedule is anchored to the day it's turned on (or
retimed), so the first restart is properly a full interval away.

---

## Device log & debug console

**Settings → Device log** — a small in-RAM rolling log (40 entries, lost on
reboot) plus a command input, for debugging without a USB cable. Goes entirely
over WiFi/HTTP — it never touches the physical UART pins the sensor uses, so
it works regardless of sensor/debug-console mode.

**What's logged**: boot (with reset reason), NTP sync results, calibration
start/result, sensor auto-recovery, WiFi connect/disconnect, and any settings
change (which keys changed, not values — passwords live in the same payloads).
**WiFi drops** get one line when the connection goes, one when it returns, with
how long it was away — not one per retry. The SDK re-announces a disconnection
every few seconds until it reconnects, and logging each of those used to fill
the 40-entry buffer from a single brief outage, discarding the history you'd
actually want.

The reason is named rather than numbered. The ones worth recognising:

| Message | Means |
|---|---|
| lost contact with the router (weak signal?) | The router stopped being heard. Usually signal strength — the most common by far |
| network not found | Out of range, or the router is off |
| wrong WiFi password | The saved password no longer works |
| router ended the session | The router chose to disconnect it — typical of band steering or mesh roaming, not a fault at the clock's end |
| router sent reason N | An 802.11 code the ESP8266 doesn't name. It came from the router, so look there |

It is *not* a full mirror of the physical USB console's continuous output
(the per-second tick log, etc.) — those exist behind `serialDebug` specifically
because writing to Serial at all sends bytes out on the wire the sensor's RX
listens on, so most of that output is intentionally suppressed while the
sensor is active anyway.

**Commands** (`POST /api/debugcmd`, `{"cmd":"..."}`) mirror the same set the
physical console takes (see
[firmware/SERIAL_COMMANDS.md](firmware/SERIAL_COMMANDS.md)) — but
`runDebugCmd()` in `main.cpp` is a deliberately **separate implementation**
from `handleSerialDebug()`, not shared code, so this HTTP path can never
change how the physical console behaves.

Commands that put the display into **manual/test mode** (a bare number, `c`,
`x`, `n`, `p`) or write the RTC (`u`) ask for confirmation in the app before
sending, since there's no way to see the clock's physical face to catch a
mistake. Manual mode has **no auto-timeout on the clock's side** — the app's
own safety net is that leaving the Device log screen after entering it from
there automatically sends `r` to resume. `/api/state`'s `manualMode` field
also drives a persistent warning banner if it's ever left on.

---

## Presence sensor (HLK-LD2402)

On the hardware UART, engineering mode — full data. Controlled from
**Settings → Presence sensor** in the app, over these endpoints:

| Endpoint | Purpose |
|---|---|
| `GET /api/sensor` | live: presence, moving/still, distance, 32 energy gates (16 motion + 16 micro) |
| `GET /api/sensor/config` | firmware, max distance, disappearance delay, power-interference status |
| `POST /api/sensor/config` | set max distance / delay / mode / thresholds (`save:true` also commits to the sensor's flash) |
| `GET /api/sensor/thresholds` | all 16 motion + 16 micro per-gate thresholds |
| `POST /api/sensor/gate` | `{"gate":N, "triggerThresholdDb":x, "motionlessThresholdDb":y, "save":true}` — writes one gate without touching the other 15 |
| `POST /api/sensor/calibrate` | start auto-generating thresholds for the room (returns instantly — see Calibrating below) |
| `GET /api/sensor/calibrate/progress` | live status of a run started above: `running`, `done`, `percent`, and once done `ok`/`interference` |
| `POST /api/sensor/autogain` | correct a saturated front-end |

Gates are ~0.7 m distance slices, gate 0 nearest — but the sensor's own
supported range tops out at **10.0 m** (the app clamps the max-distance slider
there, and gate labels beyond it read "beyond 10.0m range" rather than a real
number). Gate rows beyond the currently-configured max distance are shown
dimmed in the app — the radar always measures its full physical range
regardless of that setting, but only uses gates inside it when deciding
moving/still/presence, so a dimmed gate's threshold has no effect right now.

Each gate has a motion threshold (moving targets) and a micro threshold
(still / breathing), both **0–95 dB** — matches the sensor's own documented
parameter range exactly. Presence-based auto-dim ("dim when empty") is
on the same screen. See the standalone
[LD2402](https://github.com/g0urav2410/LD2402) library for the protocol.

**Gate 15 "quirk" — actually wasn't the sensor's bug at all.** Long believed
to be a genuine LD2402 firmware bug (v3.3.5) reported to Hi-Link at
https://ask.hlktech.net/questions/10010000000000503, with a workaround
(set, read back, set again, exit config without the normal save command)
that was empirically verified but never fully understood. Direct protocol
testing later found the real cause: exiting config mode alone persists
every parameter to the sensor's flash — the explicit save command
(`0x00FD`) isn't needed for *any* gate, and the official Hi-Link config
tool, captured live via a MITM serial relay, never sends it either. Our own
driver's habit of sending it anyway was the actual bug; gate 15 wasn't
special, it just happened to be the one gate someone had tried a
workaround-without-save on and found it worked. The save command and the
gate-15-specific workaround are both removed now — every gate, including
15, just uses the normal set-then-exit-config path like everything else.

**Per-gate tuning (Settings → Presence sensor)** — one card handles both
viewing and adjusting:

1. **"Show live gate signal"** turns Full data on (if it wasn't already) and
   loads the 16 gates' current thresholds in one step.
2. Opens **view-only**: live signal bars for every gate, with each threshold
   shown as a marker on the bar (visible, not draggable) — safe to just look
   without risk of nudging a value by accident.
3. An **Edit** switch in the same section unlocks dragging the markers, and
   reveals **Save this gate** (writes just that one gate, via
   `/api/sensor/gate`) and a bulk **Save to sensor** for everything changed.
   Both are disabled/hidden once there's nothing unsaved to write.

**Apply vs. Save to sensor**, for the separate **Range & timing** card (max
distance, disappearance delay): Apply sends the value live (the sensor's RAM)
so it's in effect immediately, but reverts if the sensor module itself loses
power. Save to sensor additionally commits it to the sensor's own flash, so it
survives that. This distinction is the sensor firmware's own design (flash has
limited write cycles) — the **Full data** toggle doesn't have this split
because the ESP always persists that one flag itself, regardless.

### Calibrating

**Auto-calibrate** (Settings → Presence sensor) generates fresh thresholds for
the room the clock is actually in. It can take **up to two minutes** — the
sensor's own datasheet gives no fixed duration, since it depends on the room —
and **the room needs to stay clear of movement** while it runs, or the result
may be reported as affected by interference (the app will say which ~0.7 m
gate). If it stops before reaching 100%, retry once the room's quiet; a
result stuck partway despite a quiet room can mean the sensor's UART link is
unreliable — check the wiring. The app shows a live `Calibrating… N%` while it
runs, and it no longer freezes the rest of the clock — the display keeps
ticking, and other API calls (Home screen, Device log) keep working
throughout. The one thing that does stay stale during a run is the sensor's
own presence/moving/distance data, unavoidably — it's not streaming normal
readings while it's in config mode calibrating.

**Auto-gain** corrects a saturated front-end (typically needed once, if the
sensor was mounted somewhere reflective) and finishes in a few seconds.

Neither one blocks the API any more. The web server is asynchronous and the
sensor exchange runs in the firmware's main loop, so the clock keeps answering
requests and keeps its display ticking throughout. A second request that needs
the sensor while one is already in progress gets **`409 sensor busy`** — a
"try again shortly", not a failure.

---

## Updating firmware

Easiest way is **Settings → Device → Firmware update** in the app: pick the
`.bin` and it uploads with a progress bar.

Over the air from a terminal, no cable:

```
cd firmware_pio
pio run
M=$(md5sum .pio/build/d1_mini/firmware.bin | cut -d' ' -f1)
curl -u "admin:<pin>" -F "md5=$M"      -F "image=@.pio/build/d1_mini/firmware.bin" http://<clock-ip>/update
```

It reboots itself and comes back in about 15 seconds. Drop the `-u` if no PIN
is set. An interrupted upload leaves the old firmware intact.

**Send the `md5` field.** It must come *before* the file part. The clock hashes
what actually reached its flash and refuses to install a mismatch, replying
`Update Failed (error 7)` and staying on the firmware it's already running.
Without it a corrupted transfer can be installed and leave the clock unbootable,
recoverable only over USB — which, with the sensor connected, means unplugging
the sensor first. The app always sends it.

Note the file field is **`image`**; the app sends `firmware`. Either works — the
server takes whichever file part it's given.

**Don't update during a power cut, and this is not paranoia.** After the upload
finishes and the clock replies "Update Success! Rebooting...", its bootloader
still has to copy the new image into place on the next boot. Losing power during
those couple of seconds leaves a partial image and a clock that boots to a dark
display and no network — recovered only by USB reflash (sensor disconnected
first). This has happened once, in exactly that way.

The `md5` field does **not** protect against this. It verifies what arrived over
the network, and that part was fine; the damage happens afterwards, during the
bootloader's own write. Nothing in firmware can close that window. If mains
power where the clock lives is unreliable, update at a time it's stable — and
your settings survive regardless, since a reflash doesn't erase the filesystem.

---

## Backup and restore

**Settings → Device → Backup & restore.** *Back up* writes every setting to a
`.json` file you choose a location for; *Restore* reads one back.

It covers the clock's own settings **and the sensor's**: range, disappearance
delay, and all 32 per-gate thresholds. The sensor half matters most — those live
in the sensor's own flash, they take the longest to tune by hand, and a single
auto-calibration run with someone moving in the room can undo them in under a
minute.

Restoring the sensor thresholds writes all 32 in one session and takes about six
seconds, which is normal.

**Not included:** the WiFi password and the API PIN. The clock never returns
those from its API, so a backup file is safe to keep or send to yourself.

If the sensor is busy (mid-calibration) or unplugged when you back up, the clock
settings are still saved and the file simply says the sensor part is missing —
rather than failing outright.

---

### Leading zero on minutes

**Settings → Appearance → Leading zero on minutes.** Off (the default), five past
nine reads `9:5` — the single minute digit sits next to the colon and the outer
one stays blank. On, it reads `9:05`, and the top of the hour reads `9:00`
instead of blanking both minute digits.

**The hour can't be padded.** Its tens digit isn't a full digit — the original
clock wires only two segments there, enough to draw a `1` and nothing else. So
`01:05` is not something this display can show, whatever the setting.

---

### The name your router shows

The clock registers its device name with your router, so it appears in the
router's client list as the name you set in the app rather than `ESP_<chipid>`.
Letters, digits and hyphens only — anything else becomes a hyphen, so "My Clock"
registers as `My-Clock`.

That name is sent when the clock joins the network, so **renaming takes effect
on the next restart**, not immediately. Routers also cache what they were told,
so one may keep showing the old name until its lease expires; removing the
device from the router's list clears that at once.

---

## Location and timezone

One setting, in **Settings → Device → Location & timezone**, because the two
have to agree: the timezone decides what time is displayed, the coordinates
decide when the sun rises and sets for sun mode. It sits next to the NTP sync
row rather than under sun mode, since it governs the clock's core job.

Three ways it gets set, in order of accuracy:

1. **Use my location** — GPS. Exact coordinates and the phone's own zone.
2. **Search** — 15,088 cities and states worldwide. A city is exact; a state
   is its population-weighted centre, up to ~100km out, which moves sunrise
   about four minutes. Invisible in a half-hour brightness ramp.
3. **Nothing** — a brand-new clock picks it up from the browser during WiFi
   setup, so it is correct out of the box anywhere in the world.

### Daylight saving

Handled entirely by the clock. The stored `tz` is a POSIX rule such as
`EST5EDT,M3.2.0,M11.1.0`, which carries the region's whole DST rule; newlib
re-resolves it against the current date on every NTP sync. Set the place once
and the nightly 03:00 sync keeps it right through every future transition,
forever, with the app never involved again.

India has no daylight saving, so `IST-5:30` never changes.

### The clock face on Home

The top of the Home screen draws the actual 7-segment clock face — day column,
digits, colon, amber divider, D/M/Y — as its own Flutter widget
(`app/lib/widgets/seven_segment_clock.dart`), built to match the Home
Assistant Lovelace card pixel-for-pixel rather than showing a plain text
readout. It reflects live state (polled every 4s) and settings like the logo
LED (polled every ~12s, since those change far less often).

The colon blinks **on for 800ms, a brief 200ms blank, once per second** — one
clear flash marks each second, rather than a 50/50 on/off that only completes
a cycle every two seconds and is hard to count by eye. This timing is shared
across the physical clock's LED, the HA card, and this app widget.

**Single-digit hour/minute display (2026-07-24):** both sides of the colon
reserve two digit-widths always, with a single digit (1-9) sitting in the
slot **next to the colon** and the other slot going dark — not a collapsed
one-digit box, and not the reverse (blank next to the colon, digit at the
outer edge, which is how minutes used to render and read inconsistently
against the hour side). This is the physical clock's own firmware behavior
(`renderAll()` in `main.cpp`), mirrored in the app and the HA card so all
three read the same way. The "blank" slot is drawn as a dim, all-segments-off
digit shape (not a truly empty gap) — a real UI bug where it briefly
rendered as invisible empty space (both in the app's `SevenSegDigit` and the
HA card's `digitsHTML`) made a single digit look like it was floating in
unexplained empty space rather than sitting in a proper unlit LED slot.

The app's clock face uses a **shared 1.25x scale factor** (digits, colon
dots, day-column labels, and D/M/Y all scale together) and is wrapped in
`IntrinsicWidth` + `Center` so the whole face sizes to its own content and
centers in the card, rather than stretching to the card's full width (which
is what happens if any piece inside it — e.g. the amber divider bar —
"expands to fill" available space).

### The drift warning on Home

Compares what the clock's RTC reports against universal time plus the clock's
*own* timezone offset — not against the phone's clock. A clock deliberately
set to London is meant to read 4h30 behind an Indian phone; that is not drift.

The warning means the RTC has genuinely wandered, which points at the nightly
NTP sync failing: auto-sync switched off, NTP blocked on the network, or a
failing RTC backup battery. "Sync now" in Settings → Device forces a fetch.

The offset comes from the clock itself: `/api/state` reports `tzOff`, the
device's current offset with daylight saving already applied. So this works on
a fresh app install, or a second phone, with nothing configured — the app no
longer needs its own record of where the clock is.

It stays silent only against firmware too old to report `tzOff` on a phone that
also has no saved zone for the clock. With neither, the app would be comparing
against *its own* timezone, which is exactly the false alarm above.

---

## Resetting the clock

Two physical controls, both requiring the case to be open (or extended out of
it):

- **RST button** (built into the D1 Mini) — plain reboot, same as power-cycling.
- **Reset button on D2** — hold it and the display stops showing the time and
  starts counting, telling you what letting go would do:

  | Display | Let go here |
  |---|---|
  | `1`, `2` | Nothing happens |
  | `3 rE` … `7 rE`, with `Con` on the year digits | **WiFi reset.** Clears the saved network and reboots into the `Clockwise` portal, same as first-time setup |
  | `8 Fr`, with `CLr` on the year digits | **Factory reset.** Also wipes every setting (brightness, schedule, sun location, PIN) back to defaults |
  | `15 no` | Nothing — cancelled |

  The rest of the display goes dark while you hold it, so there's no chance of
  misreading the time as the count. The reset fires on release, and the time
  comes straight back if you release below `3`.

  **Changed your mind?** Keep holding. At 15 seconds the display reads `no` and
  releasing does nothing at all. This is also why a button jammed by the case
  or a mounting screw can't quietly factory-reset the clock — it sails past 8,
  reaches `no`, and stops there.

Plain reboot is also available from the app or `/api/cmd` (see
[HTTP API](#http-api)) without touching the clock. WiFi reset and factory
reset are physical-button-only for now — there's no app/API equivalent yet.

---

## Troubleshooting

**The clock shows `no` and `Con` where the date and year go.** It has lost
WiFi. The notice alternates with the real date and year every 5 seconds, and
clears itself the moment the network is back. The timing is adjustable over
serial with `a <on> <off>` (seconds, saved to flash); `a 0 0` switches the
notice off altogether. The time is unaffected — the RTC keeps
running perfectly without a network, so nothing is wrong with the clock itself;
it just can't reach NTP to check itself against, or be controlled from the app.

**The app says it can't reach the clock.** Check `uptime` in `/api/state` — if
it keeps climbing, the clock never rebooted and it is a network problem.
ESP8266 modem sleep was the cause of long unreachable periods; `WIFI_NONE_SLEEP`
fixes it.

**The display flickers.** Lower `oeFreq` (try 1000, then 500). Flicker comes
from short PWM pulses plus interrupt jitter, and higher frequencies make it
worse, not better.

**The dim end has visible steps.** Use the Even curve. If it still steps at
1–2%, that is the duty 1 → 2 hardware floor.

**Brightness changed by itself.** Check which mode is active. Schedule and Sun
both move brightness on their own, from the RTC, with no network involved.

**The display looks brighter as the room gets darker.** There is no light
sensor; output is constant while your eyes adapt.

**Sun mode seems wrong.** Look at the day curve. If it is flat, the midday and
night levels are too close together. If the shape looks right but the timing
doesn't, check the twilight settings — they move each end independently.

**Times are wrong.** Check Settings → Device → Location & timezone. That one
setting carries both the timezone and the sun position, and the clock applies
that region's daylight saving itself from then on, so setting it once fixes it
for good. If the clock is deliberately set somewhere else, it is *supposed* to
show that place's time.

**Forgot the WiFi password / need to switch networks.** Use the D2 reset
button — hold until the 3rd flash, then let go. See
[Resetting the clock](#resetting-the-clock).

---

See the [issue tracker](https://github.com/g0urav2410/clockwise-smart-clock/issues) for known problems and
work in progress.
