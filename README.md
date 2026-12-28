# Clockwise

**My wall clock was so bright I couldn't sleep, so I gave it a new brain.**

Every night it threw light straight into my eyes. All I wanted was a dimmer. I got
one, and then I kept going.

An Ajanta OLC-501 LED wall clock, no schematic, an unmarked chip in charge.
Clockwise replaces that chip with a D1 Mini (ESP8266), so the clock sets itself,
follows the sun, and answers to a phone and Home Assistant. Everything runs
locally: no cloud, no account.

![The clock face showing the time, weekday and full date](docs/images/15-clock-face.jpg)

Built in summer 2026 and still running today.

**[Read how it was done →](hardware/HOW_WE_DECODED_THE_CLOCK.md)** ·
[Manual](MANUAL.md) · [Home Assistant](homeassistant/README.md)

---

## The build

| | |
|---|---|
| ![The original board](docs/images/02-original-board.jpg) | **1. Open it up.** Seven identical driver chips, one unmarked microcontroller, no documentation. |
| ![Notebook page with the goal and first pinouts](docs/images/notes-1-goal-mcu-rtc.jpg) | **2. Trace it by hand.** Every control line and voltage goes in a notebook while the original chip still works. |
| ![Thin wires from the D1 Mini to the driver chips](docs/images/09-wiring-the-driver-chain.jpg) | **3. Take over.** Cut the old chip out of the chain and wire the D1 Mini in its place. |
| ![Handwritten segment map](docs/images/notes-4-time-date-segment-map.jpg) | **4. Map it.** Light each of the 112 outputs in turn and write down what comes on. |
| ![LEDs lit on the bare board](docs/images/12-it-lives.jpg) | **5. Alive.** The original board, running new code. |
| ![Scrambled digits](docs/images/14-random-segments-fault.gif) | **6. Break it.** Random segments, several weekdays at once. The code was fine; cold solder joints on the driver chips were not. |
| ![Final wiring](docs/images/13-esp8266-final-wiring.jpg) | **7. Finish it.** Chips reflowed, wiring tidied, case closed. |

---

## The app

<p>
  <img src="docs/images/app-home.png" width="250" alt="Home screen with a live copy of the clock face">
  <img src="docs/images/app-automations.png" width="250" alt="Brightness following the sun">
  <img src="docs/images/app-display-tuning.png" width="250" alt="Display tuning">
</p>

---

## Features

- **Always right.** Internet time, with a battery-backed clock chip through power
  cuts. Daylight saving is handled on the device.
- **Brightness that makes sense.** Manual, a day/night schedule, or following the
  real sunrise and sunset where you live.
- **Phone app.** Finds the clock by itself and controls everything.
- **Home Assistant.** Appears automatically over MQTT, with an optional card that
  copies the clock face. Another sensor in the house can set the minimum brightness.
- **Safe updates.** Over WiFi, PIN-protected, and a corrupted file is refused.
- **Easy setup.** Join the clock's own WiFi, pick your network, done.
- **Backup and restore**, a health screen, an event log, and a physical reset button.

---

## Hardware

- Ajanta Quartz **OLC-501** clock (board marked `OLC-501 SMD V5.3`)
- **Wemos D1 Mini** (ESP8266), powered from the clock's 5 V input through its own
  regulator
- The clock's own **7 × TC5020EJ** LED drivers and **SD3078** clock chip, both reused

| Signal | D1 Mini pin | GPIO |
|---|---|---|
| LED driver data (SDI) | D7 | 13 |
| LED driver clock (CLK) | D6 | 12 |
| LED driver latch (LE) | D1 | 5 |
| Brightness (OE, PWM) | D5 | 14 |
| Clock chip SDA | D3 | 0 |
| Clock chip SCL | D4 | 2 |
| Reset button | D2 | 4 |

There is also an [ESP32-C3 version](firmware_c3/), which makes the brightness
signal in hardware and can roll back a bad update.

---

## Build and flash

Firmware, with [PlatformIO](https://platformio.org/):

```bash
cd firmware
pio run -t upload
```

Then join the **`Clockwise`** WiFi network and follow the setup page. Later
updates go over WiFi, from the app.

App, with [Flutter](https://flutter.dev/):

```bash
cd app
flutter build apk --release
```

---

## What's in here

| Folder | |
|---|---|
| [`hardware/`](hardware/) | [The build story](hardware/HOW_WE_DECODED_THE_CLOCK.md), the [raw investigation log](hardware/REVERSE_ENGINEERING.md) and the [segment map](hardware/SEGMENT_MAP.md) |
| [`firmware/`](firmware/) | ESP8266 firmware |
| [`firmware_c3/`](firmware_c3/) | ESP32-C3 firmware (ESP-IDF) |
| [`app/`](app/) | Flutter app |
| [`homeassistant/`](homeassistant/) | Clock-face card and setup guide |

The radar presence sensor that was once part of this clock is now its own
library, **[LD2402](https://github.com/g0urav2410/LD2402)**.

---

## License and credits

[GPL v3](LICENSE). City and timezone data from [GeoNames](https://www.geonames.org/),
CC BY 4.0. "Ajanta" and "OLC-501" only describe the clock being modified; this is an
independent hobby project, not connected to its maker.
