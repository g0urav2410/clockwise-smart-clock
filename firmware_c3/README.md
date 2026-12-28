# Clockwise — ESP32-C3 port (ESP-IDF)

The ESP32-C3 rewrite of the firmware, on **ESP-IDF v5.5.1** with FreeRTOS
tasks. It runs on the real clock with the same features as the ESP8266 build in
[`../firmware/`](../firmware/), which remains the simplest one to flash.

Hardware notes, including how to wire a **bare** ESP32-C3-MINI-1 module, are in
[HARDWARE.md](HARDWARE.md).

---

## Why this port exists

Two things the ESP8266 cannot do, in order of how much they matter:

1. **Hardware PWM.** The C3's LEDC peripheral generates the display's
   brightness signal in silicon. Every software-PWM flicker problem — the 20 kHz shimmer, the frequency ceiling, `dutyFloor` — exists because the
   ESP8266 makes that signal in software, where WiFi interrupts disturb the
   timing. That whole class of bug disappears.
2. **Two OTA slots.** A failed update rolls back instead of leaving an
   unbootable clock — a corrupt update cost a USB reflash more than once.

The C3 also has a free UART (console on native USB, UART0 otherwise idle),
which mattered while both boards ran the LD2402 presence sensor and had to
arbitrate for the ESP8266's single UART -- no longer a factor now that the
sensor has been split into its own product.

FreeRTOS is a consequence, not the goal. It's worth being honest that the
freeze it would have fixed was already fixed on the ESP8266 by moving to an
async web server; what tasks buy here is that the fix stops being something
every future endpoint has to remember.

---

## Setting up on a second machine

ESP-IDF is installed per-machine and is **not** in this repo — only the project
is. On a fresh PC:

1. Install **ESP-IDF v5.5.1** with the Windows installer, or:
   ```
   git clone -b v5.5.1 --recursive https://github.com/espressif/esp-idf.git
   ```
2. Run its `install.ps1` (or `install.sh`) once. It downloads the RISC-V
   toolchain, CMake and Ninja.
3. In each new shell, activate it, then build:
   ```
   . $HOME/esp/v5.5.1/esp-idf/export.ps1
   idf.py set-target esp32c3
   idf.py build
   ```

`sdkconfig` is generated and **gitignored** — `sdkconfig.defaults` is the
committed source of truth, so every machine and every fresh clone configures
identically. Never commit `sdkconfig`; change `sdkconfig.defaults` instead and
delete the generated one.

### Two gotchas on Windows

Both cost time here, so they're written down:

- **IDF refuses to run under Git Bash / MSYS** — "MSys/Mingw is not supported".
  Use PowerShell or the ESP-IDF command prompt.
- **`export.ps1` picks up whichever `python` is first on PATH.** If a system
  Python 3.13 is installed it will look for a `py3.13` virtualenv that the
  installer never created, and fail claiming IDF isn't installed. Put the
  bundled interpreter first:
  ```
  $env:PATH = "$env:USERPROFILE\.espressif\tools\idf-python\3.11.2;" + $env:PATH
  ```

---

## Flashing and monitoring

Over native USB — no USB-serial adapter, no auto-reset circuit:

```
idf.py -p COM<n> flash monitor
```

`Ctrl+]` exits the monitor. If the board won't enter download mode, hold BOOT
(IO9 to GND) while power-cycling.

---

## Layout

```
CMakeLists.txt        project definition
sdkconfig.defaults    committed configuration -- the source of truth
partitions.csv        two OTA slots + LittleFS, on 4 MB flash
main/
  main.cpp            app_main, task creation, the segment map and render
components/
  board/              shared pin map (pins.h), matching HARDWARE.md
  display/            TC5020EJ chain over hardware SPI, brightness over LEDC
  config/             settings as a versioned NVS blob, with debounced writes
  net/                WiFi station, reconnect backoff, SNTP
  brightness/         modes, sun position, gamma curve, fade
  http/               esp_http_server REST API + OTA
  mqtt_pub/           esp-mqtt publish + Home Assistant discovery
HARDWARE.md           wiring a bare module: power, EN, boot straps, USB
```

---

## Architecture: tasks, not one loop

The ESP8266 build has a single `loop()` that every subsystem must be polite
inside. Here each concern is its own task and the scheduler preempts them, so
a slow HTTP or MQTT exchange simply cannot stall the display.

| Task | Priority | Owns |
|---|---|---|
| `display` | 6 | SPI2 shift chain and the colon. Hard 1 Hz beat, very little work. |
| `net` | 4 | WiFi association, reconnect backoff, SNTP, RSSI. |
| `brightness` | 5 | The three modes, gamma, fade. Owns the LEDC channel. |
| `mqtt_pub` | 3 | Broker connect/reconnect, state publish, HA discovery. |
| `config` | 2 | The settings blob and its debounced write to NVS. |
| `health` | 1 | Periodic heap/task/network diagnostics. |
| *(none)* | — | `http`: esp_http_server's own worker pool serves `/api/*` and `/update`. |

`http` has no task of its own since esp_http_server runs its own worker pool;
`mqtt_pub` runs at priority 3, polling `config` every 10s for broker changes
and publishing state on the same beat. Named `mqtt_pub` rather than `mqtt`
only to avoid shadowing the built-in ESP-IDF `mqtt` component of the same
name.

Two decisions inside those, both taken because of something the ESP8266 build
taught:

- **Settings are a versioned struct in NVS, not JSON on a filesystem.** The
  ESP8266 wrote JSON, which meant a parse and a heap of temporary strings on
  every save — and that String churn is precisely what manufactured the
  heap fragmentation seen there. A blob has neither. A blob whose version does
  not match is discarded for defaults rather than reinterpreted.
- **WiFi credentials are kept in RAM as far as the driver is concerned**
  (`WIFI_STORAGE_RAM`). The config blob is the only copy. On the ESP8266 the
  SDK's own shadow copy survived a WiFi reset and got re-adopted at the next
  boot, so the clock rejoined the old network instead of opening the setup
  portal — a bug that needed a whole extra `wifiMigrated` flag to work around.

**The rule that replaces "never block" is "never share."** Tasks reach each
other only through mutex-guarded getters that copy state out (`config_get`,
`net_get_status`), never through shared pointers � and
each piece of *hardware* has exactly one owning task. That second half matters:
`display` and `brightness` both call into `display.h`, but `display` owns the
SPI chain and the colon while `brightness` owns the LEDC channel, and neither
touches the other's half. An earlier revision funnelled brightness through a
queue into `display_task` to keep a single caller; that broke the moment fades
existed, because a 40 ms fade step against a 500 ms beat overruns any sane
queue depth. Splitting ownership by resource is the honest fix. This is the real cost
of the model: the ESP8266's failure mode was a freeze, which is obvious and
reproducible; the failure mode here is a race, which appears once a week and
never while you're watching. Keeping the rule strict from the first commit is
much cheaper than retrofitting it.

Debug aids are on by default in `sdkconfig.defaults` for exactly this reason:
task watchdog with panic, stack-overflow canaries, and light heap poisoning.
Turn them down for a release build, not before.

---

## State

Running on real hardware, driving the full display: time, date, weekday,
brightness modes, HTTP API, MQTT and over-the-air updates.

It did not boot the first time, and the reason is worth keeping: a task started
before every component had finished initialising and took a mutex that did not
exist yet. **`app_main` now finishes every `*_init()` before starting any task.**
That is an ordering rule, not a style preference.

One display bug was found and fixed on the way, worth knowing about because it
would have looked like a wrong segment map on the bench: `display.cpp` was
clocking bytes out MSB-first while `display.h` promised callers that bit 0 of
`frame[0]` is the first output in the chain. Every digit would have come out
bit-reversed within each byte, and the obvious-but-wrong response would have
been to go re-derive a map that is actually correct.

### Why there is a `brightness` component

Because the first version of this port didn't have one, and the omission was
invisible in exactly the way that matters. The config fields for schedule
mode, sun mode, fade and gamma were all stored, loaded and
served to the app faithfully — and nothing anywhere acted on a single one of
them. The only code that ever moved the PWM was two HTTP handlers, so the
clock also booted **dark**: `display_init()` leaves the active-low OE at full
duty, and nothing lowered it until you happened to drag the app's slider.

Worth recording *why* it went unnoticed: the check run against the app's API
contract compared key names on both sides and came back clean. It proved the
two halves use the same vocabulary. It cannot prove anything exists behind a
word. A contract check is not a behaviour check, and reporting one as the
other is how a missing subsystem gets written up as two missing fields.

### The app is the specification

`../app/lib/services/clock_api.dart` is already shipped to phones and
published, so **it defines the API and the firmware conforms to it** — not the
other way round. This was learned the expensive way: the first version of
`http` was written from a summary of the ESP8266's routes and invented
tidier-looking key names (`fullPct`, `trigger`, `sensorMoving`). The result
compiled perfectly and would have failed at runtime, because nothing type-checks
across an HTTP boundary — the app silently falls back to defaults for keys it
can't find, and hard-throws on a type it doesn't expect (`lastResetReason` as a
number where a String was declared). Check `clock_api.dart` before touching any
string literal in `components/http/http.cpp`.

Every route is implemented and every key/unit is verified against that file:
`/api/info`, `/api/state`, `/api/config` (GET+POST), `/api/name`,
`/api/brightness`, `/api/cmd`, `/api/log`, `/api/debugcmd`, and `/update`
(OTA, HTTP Basic auth, same `curl -u admin:<PIN>` command as the ESP8266 build).

`loopHz` is deliberately not sent: there is no `loop()` here, and inventing a
number would be worse than the app showing nothing.

`mqtt_pub` publishes the same state topics and Home Assistant discovery entities
as the ESP8266 build.

**`config_apply_json()` lives in the `config` component, not in `http`.** Two
callers need it — `POST /api/config` and MQTT's `clock/config` — and a second
implementation would drift from the first. Putting it in `http` created a
dependency cycle (`http` needs `mqtt_is_connected`, `mqtt_pub` needed the apply
helper); moving it down to `config` broke the cycle and is better layering
anyway. It deliberately does not touch the display, so `config` stays below
`display` in the dependency order — applying a new manual brightness live is
the caller's job.

### Why the local API is plain HTTP, not HTTPS

Deliberate, and the same call the ESP8266 build made:

- **There is no name to certify.** The clock lives at a DHCP address or a
  `.local` mDNS name. No CA issues certificates for either, so it would have to
  be self-signed — which means the app either pins it or disables verification.
  Verification-disabled TLS gives encryption but not identity, so it doesn't
  actually stop the attacker it looks like it stops.
- **The cost is real.** A TLS handshake costs seconds and tens of KB of RAM per
  connection. The app polls `/api/state` every 4s and the threshold endpoints
  hold a worker for ~32 UART round-trips.
- **The threat model is the LAN.** The API is never exposed to the internet;
  the PIN is what stops another device on your own network.
- **The exposure that does matter is OTA**, where an unsigned image is accepted
  over the wire. The fix for that is **signed OTA** (already on the security
  checklist), not transport encryption — signing survives a compromised
  transport, TLS doesn't survive a malicious image.

If remote access is ever added, TLS becomes mandatory — but it terminates at a
cloud endpoint holding a real certificate, not on the clock.

The app image is ~1.1 MB, leaving ~30% of an OTA slot free.


## Security checklist

The ESP8266 build's threat model was "the local network is trusted, an API
PIN is enough." Worth doing better here since ESP-IDF makes it cheap. Split
into what's safe to do immediately and what needs stable hardware first —
flash encryption and secure boot both involve efuse settings that are
irreversible on some configurations, so they're not a day-one activity.

**Do alongside `config` / `http`, no hardware risk:**
- [ ] Generate a random `api_token` on first boot rather than leaving it
      empty — the ESP8266 build ships "open until you set one," which is a
      real window.
- [ ] Constant-time comparison for the token check (not `strcmp`/`memcmp`) —
      avoids a timing attack from anyone already on the LAN.
- [ ] Backoff/lockout after repeated failed auth attempts.
- [ ] Signed OTA images once `http` exists, checked before `Update.end()`'s
      equivalent — MD5 alone (the current OTA scheme) verifies the transfer,
      not that the image is one you actually built.

**After the board is bring-up tested and stable, not before:**
- [ ] NVS encryption — `config.cpp`'s blob holds the WiFi password and API
      token in plaintext flash today.
- [ ] Flash encryption + Secure Boot V2 — protects against someone pulling
      firmware/credentials off the chip physically. Changes the flashing
      workflow, so do this once the board isn't being reflashed constantly
      for bring-up.

**Deliberately not doing:** TLS/HTTPS on the local API. Cert management for
a LAN-only clock is a lot of overhead against a threat model that's already
"someone on your home network" — the PIN + token covers that case, matching
the ESP8266 build's approach.
