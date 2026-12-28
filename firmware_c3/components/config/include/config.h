#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

// Persistent settings, the C3 port's equivalent of the ESP8266 build's `cfg`.
//
// Two deliberate differences from that build:
//
//   1. It is stored as a single versioned NVS blob, not a JSON file. The
//      ESP8266 wrote JSON to LittleFS, which meant a parse and a pile of
//      String allocations on every save -- and String churn is exactly what
//      manufactured the fragmentation that took a whole session to chase down
//     . A struct blob has no parse step and no allocation.
//   2. Nothing outside config.cpp holds a pointer to it. Readers take a copy
//      under a mutex. Sharing one mutable global across tasks is the race this
//      port is trying not to inherit.

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CLOCK_MODE_MANUAL = 0,
    CLOCK_MODE_SCHEDULE,
    CLOCK_MODE_SUN,
} clock_mode_t;

// Bump when a field is added, removed or reinterpreted. A blob whose version
// does not match is discarded in favour of defaults rather than being read as
// the wrong shape -- garbage brightness values are worse than a reset.
#define CONFIG_BLOB_VERSION 6

typedef struct {
    uint32_t version;

    // --- network ---
    char wifi_ssid[33];
    char wifi_pass[65];
    char device_name[32];
    char api_token[17];         // local API PIN; empty = open until one is set

    // --- mqtt ---
    char mqtt_host[64];
    uint16_t mqtt_port;
    char mqtt_user[32];
    char mqtt_pass[32];

    // --- time ---
    char tz_posix[48];          // POSIX TZ rule, DST included
    bool auto_sync;             // once-a-day NTP check

    // --- brightness ---
    uint8_t mode;               // clock_mode_t
    uint8_t manual_pct;
    uint8_t full_pct;
    uint8_t dim_pct;
    uint8_t night_pct;
    uint8_t night_start;
    uint8_t night_end;
    uint16_t fade_ms;
    uint16_t transition_min;
    bool sched_enabled;

    // Sun mode keeps its own pair. Sharing them with the scheduler on the
    // ESP8266 meant editing one mode silently edited the other.
    uint8_t sun_full_pct;
    uint8_t sun_night_pct;
    float lat;
    float lon;
    // Twilight floors, separately for each end of the day. The ESP8266 build
    // also reports sun_dusk_deg under the legacy key "sunLow"; the app still
    // reads that as a fallback, so /api/config emits both.
    float sun_dawn_deg;
    float sun_dusk_deg;
    float sun_high_deg;

    // --- display ---
    bool logo_on;
    bool zero_pad_min;
    // Perceptual brightness curve, x100 (180 = 1.8). Stored so the app's
    // setting round-trips; the display component does not apply it yet.
    uint16_t gamma_x100;

    // --- WiFi outage indicator (blink cadence, seconds) ---
    uint16_t wifi_alert_on_s;
    uint16_t wifi_alert_off_s;

    // --- scheduled restart ---
    // Off by default. The ESP8266 needed this to reset heap fragmentation
    // rather than eliminate it; kept here for parity with the app's UI.
    bool auto_reboot_enabled;
    uint8_t auto_reboot_interval_days;
    uint8_t auto_reboot_hour;

    // --- reserved (formerly the LD2402 presence-sensor fields, removed when
    // the sensor was split into its own product) ---
    //
    // Left as padding, not deleted, per the append-only rule below: deleting
    // them would shift every field after this point, and an existing clock
    // migrating an older blob forward would read those fields' old bytes as
    // whatever now sits at their offset -- the exact corruption class the
    // rule exists to prevent (see wifi_power_save's and
    // auto_reboot_anchor_day's history further down).
    // Minimum-brightness floor. While min_enabled, the automatic modes may
    // not take the display below min_pct -- see mode_target_pct() in
    // brightness.cpp, and MANUAL.md for why it exists (short version: this
    // clock has no light sensor, so the floor is exposed to Home Assistant
    // as a writable number + switch and steered by an automation from a
    // reading taken elsewhere). Manual mode is exempt on purpose.
    //
    // Carved out of the reserved padding above rather than appended, so the
    // blob keeps its exact layout and CONFIG_BLOB_VERSION stays at 6 -- an
    // existing clock's saved settings survive. Three one-byte fields
    // replacing four one-byte fields at the same offset, all byte-aligned,
    // so nothing after this point moves. The old bytes read as 0, which is
    // this feature's off state. Same approach as the ESP8266 build, which
    // has an equivalent reserved block from the same sensor removal.
    bool min_enabled;
    uint8_t min_pct;
    // Minutes of MQTT silence after which the floor stops being applied.
    //
    // 0 is not "never expire" -- it means "unset", and reads as the 30-minute
    // default (see floor_stale_minutes()). It has to: this field was carved
    // out of a reserved byte, so every blob already saved by an older build
    // migrates forward with a 0 here, and giving 0 its natural meaning would
    // silently hand every existing clock the exact never-expiring floor this
    // field exists to prevent. Nothing needs an off switch anyway -- a floor
    // that never expires is the bug, not a configuration.
    //
    // The floor is only ever written from Home Assistant
    // (min_pct is a readout in the app, not a field), so it can go stale in a
    // way an ordinary setting cannot: if whatever was steering it dies, the
    // last number it sent would otherwise stay applied forever. Dying at
    // night leaves the clock dim through a bright morning; dying in daylight
    // leaves it blazing all night, which is worse.
    //
    // uint8_t rather than the ESP8266's int, so it fits the reserved byte and
    // the blob layout doesn't move -- 255 minutes is far past any useful
    // value, and a uint16_t here would need 2-byte alignment this offset
    // cannot promise.
    //
    // Deliberately in firmware rather than a Home Assistant automation: HA
    // going down is one of the failures this protects against.
    uint8_t min_stale_min;
    uint8_t reserved_presence[1];

    // ---------------------------------------------------------------------
    // APPEND NEW FIELDS BELOW THIS LINE, NEVER IN THE MIDDLE.
    //
    // config_init() migrates an older blob by copying it over a
    // defaults-filled struct, which only works while existing fields keep
    // their offsets. Inserting a field shifts everything after it and turns a
    // migration into garbage, so the version check would have to discard the
    // blob instead -- which means every clock in the field loses its WiFi
    // credentials on the update that added the setting.
    //
    // This is not hypothetical: `wifi_power_save` was first added in the
    // middle of this struct, and the very next flash dropped a working clock
    // back to the setup portal.
    // ---------------------------------------------------------------------

    // WiFi modem sleep. Off by default, matching the ESP8266's
    // WIFI_NONE_SLEEP, because sleep adds up to a beacon interval of latency
    // to every inbound packet -- MQTT commands and mDNS replies as well as the
    // app -- and the ~0.16W it saves is nothing on a mains-powered clock.
    //
    // A setting rather than a constant because the one real argument for it is
    // thermal, and that is now measurable: flip it, watch cpuTempC, decide
    // from the number.
    bool wifi_power_save;

    // OE PWM frequency, Hz (100-40000). Debug console's 'f' command --
    // ported from the ESP8266's cfg.oeFreq, which does persist it
    // (saveConfig() in that build's 'f' handler); the C3 port's first pass
    // at 'f' applied the change live via display_set_oe_freq() but never
    // added anywhere to persist it, silently downgrading a command the
    // reference sheet still listed under "Persists". Default is 20000, not
    // the ESP8266's 1000: that build needs a low frequency because its
    // software PWM is audible above a few kHz; the C3's hardware LEDC PWM
    // doesn't have that problem, so there's no reason to inherit a setting
    // that exists to work around hardware this chip doesn't have.
    uint32_t oe_freq_hz;

    // Civil day number (days since 1970-01-01) the auto-reboot schedule was
    // last armed or last fired. Matches the ESP8266's cfg.autoRebootAnchorDay
    // -- without it, an uptime-based stand-in resets on every incidental
    // reboot (OTA, crash, power blip), silently pushing the schedule back
    // each time. (This field was briefly inserted in the middle of the
    // struct instead of appended here -- see git history -- which shifted
    // every field after it and corrupted them across one migration. Genuine
    // append-only from here on.)
    int32_t auto_reboot_anchor_day;
} clock_config_t;

// Loads the blob from NVS, or fills in defaults if there is none or its
// version does not match, and starts the task that persists later changes.
esp_err_t config_init(void);

// Copies the current settings out. Safe from any task.
void config_get(clock_config_t *out);

// Replaces the settings and schedules a write. The write is debounced by a few
// seconds inside the config task, so a slider dragged across the app's
// brightness control costs one flash erase, not forty.
void config_set(const clock_config_t *in);

// Forces the pending write out now. Call before a deliberate reboot or an OTA;
// the debounce means a change made a second earlier is otherwise still only in
// RAM.
esp_err_t config_flush(void);

// Restores defaults and persists them immediately -- the factory-reset tier of
// the button.
esp_err_t config_reset(void);

// Applies whichever of the app's config keys are present in `doc`, clamping
// each to its valid range, and schedules the debounced write. Lives here
// rather than in the web server because two callers need it -- POST
// /api/config and MQTT's clock/config topic -- and a second implementation
// would drift from the first. Key names are fixed by the app's
// clock_api.dart; see the note at the top of components/http/http.cpp.
//
// Deliberately does not touch the display: applying a new manual brightness
// live is the caller's job, so this component stays below display in the
// dependency order.
void config_apply_json(cJSON *doc);

#ifdef __cplusplus
}
#endif
