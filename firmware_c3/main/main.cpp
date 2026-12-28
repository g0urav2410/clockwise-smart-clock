// Clockwise, ESP32-C3 / ESP-IDF port.
//
// The structural difference from the ESP8266 build is that there is no single
// loop() every subsystem has to be polite inside. Each concern is a FreeRTOS
// task with its own priority and stack, and the scheduler preempts them, so a
// slow radar exchange cannot stall the display the way it did before the async
// migration -- and the RadarJob deferred-job machinery that fix needed does not
// need to exist here at all.
//
// The discipline that replaces "never block" is "never share". Tasks talk
// through queues; they do not reach into each other's state. A race is far
// harder to find than a freeze, so the rule is worth keeping strict from the
// first commit rather than retrofitted.

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_random.h"

#include "pins.h"
#include "display.h"
#include "config.h"
#include "net.h"
#include "brightness.h"
#include "http.h"
#include "mqtt_pub.h"
#include "evlog.h"
#include "telemetry.h"
#include "setup.h"
#include "clockrtc.h"
#include "button.h"

// Matches the ESP8266's default. Long enough to find your phone and type a
// password, short enough that a clock left alone eventually goes back to just
// being a clock instead of broadcasting an open AP indefinitely.
#define SETUP_PORTAL_TIMEOUT_SEC 180

static const char *reset_reason_text(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "Power on";
    case ESP_RST_EXT:      return "External reset";
    case ESP_RST_SW:       return "Software reset";
    case ESP_RST_PANIC:    return "Exception";
    case ESP_RST_INT_WDT:  return "Hardware Watchdog";
    case ESP_RST_TASK_WDT: return "Software Watchdog";
    case ESP_RST_BROWNOUT: return "Brownout";
    case ESP_RST_USB:        return "USB reset";
    case ESP_RST_JTAG:       return "JTAG reset";
    case ESP_RST_PWR_GLITCH: return "Power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default:               return "Unknown";
    }
}

static const char *TAG = "clockwise";

// The version lives in the top-level CMakeLists.txt as PROJECT_VER, so that
// the app descriptor, /api/info and this log line cannot disagree.
#define FW_VERSION (esp_app_get_description()->version)

// ---------------------------------------------------------------------------
// Ownership of the display hardware is split by *resource*, not by header:
//
//   display_task (here)  owns the SPI shift chain and the colon GPIO
//   brightness task      owns the LEDC channel behind display_set_brightness()
//
// They never touch each other's half, so no lock or queue is needed between
// them. An earlier revision routed brightness changes through a queue into
// this task; that broke as soon as fades existed, because a 40 ms fade step
// against this task's 500 ms beat overruns any sane queue depth. Splitting by
// resource is the honest fix -- the rule is one owner per piece of hardware.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Segment map, transcribed from ../hardware/SEGMENT_MAP.md -- the
// output positions found by walking the ESP8266 build's mapper. Same
// TC5020EJ chain, same physical wiring, only the driving chip changed, so
// this is carried over rather than re-derived. Time only (hours + minutes)
// for the first hardware bring-up, matching that doc's own stated order --
// date/month/year/day-of-week is a follow-up once this is confirmed live.
// ---------------------------------------------------------------------------
// -1 means that segment does not physically exist on that digit: several are
// part-digits wired only for the values they ever have to show.
static const int8_t H2_SEG[7] = {77, 76, 74, 73, 72, 71, 75};   // a b c d e f g
static const int8_t M1_SEG[7] = {80, 86, 85, 83, 82, 81, 84};
static const int8_t M2_SEG[7] = {91, 93, 94, 95, 89, 90, 92};
static const int8_t D1_SEG[7] = {34, 35, 36, 37, 38, -1, 47};   // date tens: 0-3 only, f absent
static const int8_t D2_SEG[7] = {46, 45, 43, 42, 41, 40, 44};
static const int8_t O2_SEG[7] = {109, 108, 107, 103, 104, 105, 106};   // month units
static const int8_t Y1_SEG[7] = {16, 22, -1, 19, 18, -1, 20};   // thousands, only ever "2"
static const int8_t Y2_SEG[7] = {29, 28, 27, 23, 24, 25, -1};   // hundreds, only ever "0"
static const int8_t Y3_SEG[7] = {0, 5, 4, 3, 2, 1, 6};
static const int8_t Y4_SEG[7] = {15, 14, 9, 13, 12, 11, 10};

#define H1_SEG_B 65      // hour tens is a half-digit: it can show "1" or nothing
#define H1_SEG_C 66
#define O1_SEG_B 102     // month tens, likewise "1" or nothing
#define O1_SEG_C 101
#define LED_D    110
#define LED_M    111
#define LED_Y    8
#define LOGO_OUT 79

// Two outputs per day, near and far side of the same label. Index 0 is MONDAY
// -- the panel's own order, which is not struct tm's.
static const uint8_t DOW_SEG[7][2] = {
    {62,48},{61,49},{60,50},{59,51},{58,52},{57,53},{56,54}
};

// tm_wday is 0=Sun..6=Sat; the panel runs Mon..Sun. Getting this wrong lights
// the day before, every day, and lights Monday on Sundays -- which reads as
// plausible rather than broken, so it would survive a casual look at the clock.
static inline int dow_index(const struct tm *t)
{
    return (t->tm_wday + 6) % 7;
}

// Standard 7-segment font, bit0=a .. bit6=g.
static const uint8_t DIGIT_FONT[10] = {
    0b0111111, 0b0000110, 0b1011011, 0b1001111, 0b1100110,
    0b1101101, 0b1111101, 0b0000111, 0b1111111, 0b1101111,
};

// Letters. Used for the "no Con" WiFi notice and the button-hold prompts.
#define GL_n 0b1010100
#define GL_o 0b1011100
#define GL_C 0b0111001
#define GL_r 0b1010000
#define GL_E 0b1111001
#define GL_F 0b1110001
#define GL_L 0b0111000
// Uppercase A and lowercase t -- only used by the "OtA" in-progress notice.
#define GL_A 0b1110111
#define GL_t 0b1111000

static inline void set_out(uint8_t frame[DISPLAY_FRAME_LEN], int out)
{
    if (out < 0) return;                 // segment absent on this digit
    // The segment map's output numbers were transcribed from the ESP8266
    // build (see the comment above), which shifts the chain bit-banged from
    // output 111 down to output 0 -- output 111 leaves the pin first and so
    // travels furthest down the chain, ending up physically farthest from
    // the MCU; output 0 leaves last and stays nearest.
    //
    // display_write_frame() instead sends this buffer over SPI, byte 0
    // first and LSB-first within each byte -- i.e. bit 0 of frame[0] leaves
    // first. Storing "output N" at bit N like the ESP8266's frame[] array
    // would send output 0 first and output 111 last: the exact reverse of
    // the order above, landing every single segment on the wrong physical
    // pin (confirmed on real hardware as a scrambled/shifted-looking
    // display, not a blank one -- something lights on every frame, just not
    // the right thing).
    //
    // Storing at the mirrored position (111-N) instead reproduces the
    // ESP8266's physical shift order using SPI's fixed forward transmission,
    // with no change to display_write_frame(), SPI config, or the segment
    // map itself.
    int mirrored = (DISPLAY_OUTPUTS - 1) - out;
    frame[mirrored / 8] |= (uint8_t)(1u << (mirrored % 8));
}

static void put_bits(uint8_t frame[DISPLAY_FRAME_LEN], const int8_t seg[7], uint8_t bits)
{
    for (int s = 0; s < 7; s++) {
        if (bits & (1 << s)) set_out(frame, seg[s]);
    }
}

static void put_digit(uint8_t frame[DISPLAY_FRAME_LEN], const int8_t seg[7], int d)
{
    if (d < 0 || d > 9) return;
    put_bits(frame, seg, DIGIT_FONT[d]);
}

// The whole face: time, date, month, year, day-of-week and the indicator LEDs.
// Every convention here is carried over from the ESP8266's renderAll() -- they
// are decisions about how this specific panel reads, not implementation.
static void render_all(uint8_t frame[DISPLAY_FRAME_LEN], const struct tm *t,
                       const clock_config_t *cfg, bool colon_on, bool wifi_alert)
{
    int h12 = t->tm_hour % 12;
    if (h12 == 0) h12 = 12;
    int mins = t->tm_min;

    if (h12 >= 10) { set_out(frame, H1_SEG_B); set_out(frame, H1_SEG_C); }
    put_digit(frame, H2_SEG, h12 % 10);

    if (cfg->zero_pad_min) {
        // "00" through "59", the way a clock is normally read. Only the minutes
        // can do this: the hour's tens is a half-digit wired for "1" alone, so
        // it can show 1 or nothing -- never 0.
        put_digit(frame, M1_SEG, mins / 10);
        put_digit(frame, M2_SEG, mins % 10);
    } else if (mins > 0) {          // on the hour, blank both rather than "00"
        // Single-digit minutes sit in M1, against the colon -- the same
        // "leading digit hugs the colon" convention the hour side uses. An
        // earlier version put them in M2, which pushed the digit to the outer
        // edge and left the gap beside the colon: the opposite of the hour
        // side, and inconsistent across the middle of the display.
        if (mins >= 10) {
            put_digit(frame, M1_SEG, mins / 10);
            put_digit(frame, M2_SEG, mins % 10);
        } else {
            put_digit(frame, M1_SEG, mins);
        }
    }

    if (http_ota_in_progress()) {
        // Checked ahead of the "no Con" notice below, not folded into
        // wifi_alert: writing the OTA image to flash can make
        // net_get_status() briefly report disconnected (flash writes stall
        // interrupts long enough to miss a WiFi beacon -- see
        // http_ota_in_progress()'s own doc), and "no Con" flashing up for
        // what's actually a firmware update landing in a few seconds is a
        // worse, misleading message. Time stays up regardless, same rule as
        // that notice.
        //
        // All three letters fit in the year block alone: Y2_SEG is the
        // "only ever 0" digit (see its own definition -- it has no segment g
        // wired, and 0 is the one digit whose font doesn't need g), which is
        // exactly the shape of 'O' anyway, so it doubles as one for free.
        // Y3/Y4 are both full 7-segment digits. D2/O2 (an earlier version of
        // this used them) are left alone instead.
        put_digit(frame, Y2_SEG, 0);   // 'O' -- also just what this digit always shows
        put_bits(frame, Y3_SEG, GL_t);
        put_bits(frame, Y4_SEG, GL_A);
        set_out(frame, DOW_SEG[dow_index(t)][0]);
        set_out(frame, DOW_SEG[dow_index(t)][1]);
        if (cfg->logo_on) set_out(frame, LOGO_OUT);
        if (colon_on) set_out(frame, COLON_CHAIN_OUTPUT);
        return;
    }

    if (wifi_alert) {
        // "no Con" across the date and year, deliberately never over the time,
        // which has to stay readable at a glance whatever else is wrong. The
        // RTC keeps perfect time without a network, so this is a notice, not an
        // error: it says why the clock stopped syncing, nothing more.
        put_bits(frame, D1_SEG, GL_n); put_bits(frame, D2_SEG, GL_o);
        put_bits(frame, Y2_SEG, GL_C); put_bits(frame, Y3_SEG, GL_o); put_bits(frame, Y4_SEG, GL_n);
        // Month blanked and the D/M/Y labels left dark so the two words read as
        // one message -- a month sitting between them just interrupts the
        // sentence, and lit labels announce a date and year that aren't shown.
        set_out(frame, DOW_SEG[dow_index(t)][0]);
        set_out(frame, DOW_SEG[dow_index(t)][1]);
        if (cfg->logo_on) set_out(frame, LOGO_OUT);
        if (colon_on) set_out(frame, COLON_CHAIN_OUTPUT);
        return;
    }

    if (t->tm_mday / 10 > 0) put_digit(frame, D1_SEG, t->tm_mday / 10);
    put_digit(frame, D2_SEG, t->tm_mday % 10);

    int mon = t->tm_mon + 1;
    if (mon >= 10) { set_out(frame, O1_SEG_B); set_out(frame, O1_SEG_C); }
    put_digit(frame, O2_SEG, mon % 10);

    int yr = t->tm_year + 1900;
    put_digit(frame, Y1_SEG, (yr / 1000) % 10);
    put_digit(frame, Y2_SEG, (yr / 100) % 10);
    put_digit(frame, Y3_SEG, (yr / 10) % 10);
    put_digit(frame, Y4_SEG, yr % 10);

    int dow = dow_index(t);
    set_out(frame, DOW_SEG[dow][0]);
    set_out(frame, DOW_SEG[dow][1]);

    set_out(frame, LED_D); set_out(frame, LED_M); set_out(frame, LED_Y);
    if (cfg->logo_on) set_out(frame, LOGO_OUT);
    if (colon_on) set_out(frame, COLON_CHAIN_OUTPUT);
}

// The button-hold countdown, replacing the whole face while held so the user
// can see which tier they are about to trigger and let go in time. Blanking the
// clock the instant it is pressed is itself the feedback that something is
// happening.
static void render_button_hold(uint8_t frame[DISPLAY_FRAME_LEN], int count)
{
    // The hour position carries two digits -- its tens only ever forms a "1",
    // which is all 10-15 needs -- so the count stays readable right up to the
    // abort point instead of sticking at 9.
    if (count >= 10) {
        set_out(frame, H1_SEG_B); set_out(frame, H1_SEG_C);
        put_digit(frame, H2_SEG, count % 10);
    } else if (count >= 1) {
        put_digit(frame, H2_SEG, count);
    }

    if (count >= 15) {                    // "no" -- held too long, nothing fires
        put_bits(frame, M1_SEG, GL_n); put_bits(frame, M2_SEG, GL_o);
    } else if (count >= 8) {              // "Fr" + "CLr" -- factory reset
        put_bits(frame, M1_SEG, GL_F); put_bits(frame, M2_SEG, GL_r);
        put_bits(frame, Y2_SEG, GL_C); put_bits(frame, Y3_SEG, GL_L); put_bits(frame, Y4_SEG, GL_r);
    } else if (count >= 3) {              // "rE" + "Con" -- WiFi reset
        put_bits(frame, M1_SEG, GL_r); put_bits(frame, M2_SEG, GL_E);
        put_bits(frame, Y2_SEG, GL_C); put_bits(frame, Y3_SEG, GL_o); put_bits(frame, Y4_SEG, GL_n);
    }
}

// ---------------------------------------------------------------------------
// The WiFi-down notice: "no Con" appears over the date and year for a few
// seconds out of every cycle rather than sitting there permanently, so a
// glance at the clock still mostly shows a clock. Cadence comes from config
// (wifi_alert_on_s / wifi_alert_off_s), and zero for either disables it.
// ---------------------------------------------------------------------------
static bool wifi_alert_active(void)
{
    net_status_t net;
    net_get_status(&net);
    if (net.connected) return false;

    clock_config_t cfg;
    config_get(&cfg);
    uint32_t on_s = cfg.wifi_alert_on_s, off_s = cfg.wifi_alert_off_s;
    if (on_s == 0 || off_s == 0) return false;

    uint32_t period = on_s + off_s;
    uint32_t sec = (uint32_t)(esp_timer_get_time() / 1000000ULL);
    return (sec % period) < on_s;
}

// Civil day number (days since 1970-01-01), Howard Hinnant's algorithm --
// duplicated from http.cpp's copy (same reasoning as this file's other
// small self-contained helpers: not worth a shared header for one function).
static int32_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int32_t)(era * 146097 + (int64_t)doe - 719468);
}

// ---------------------------------------------------------------------------
// Scheduled restart. Off by default. It exists because heap fragmentation on
// the ESP8266 was easier to reset than to eliminate; kept here for parity, and
// because it is still the cheapest insurance against a slow leak nobody has
// found yet. Fires at the configured hour, once the interval has elapsed.
// ---------------------------------------------------------------------------
static void maybe_auto_reboot(const struct tm *t)
{
    clock_config_t cfg;
    config_get(&cfg);
    if (!cfg.auto_reboot_enabled) return;
    if (t->tm_hour != cfg.auto_reboot_hour || t->tm_min != 0) return;

    // Anchored to a persisted civil day, matching the ESP8266's
    // cfg.autoRebootAnchorDay exactly -- an uptime-based stand-in used to be
    // here, but uptime resets on every incidental reboot (OTA, crash, power
    // blip), which silently pushed the schedule back each time. The anchor
    // is set/reset whenever the schedule is touched (see h_config_post) and
    // advanced here the instant it fires.
    int32_t today = days_from_civil(t->tm_year + 1900, t->tm_mon + 1, t->tm_mday);
    if (today - cfg.auto_reboot_anchor_day < (int32_t)cfg.auto_reboot_interval_days) return;

    cfg.auto_reboot_anchor_day = today;
    config_set(&cfg);
    evlog_add_stamped("Scheduled restart (every %ud)", cfg.auto_reboot_interval_days);
    config_flush();
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

// Copies one output's lit/dark state from target into frame, if it's a real
// output (skips -1, same convention set_out() uses for a segment that
// doesn't physically exist on a given half-digit). Applies the same mirror
// set_out() does, since target/frame are both in that storage order.
static void reveal_output(uint8_t frame[DISPLAY_FRAME_LEN], const uint8_t target[DISPLAY_FRAME_LEN], int out)
{
    if (out < 0) return;
    int mirrored = (DISPLAY_OUTPUTS - 1) - out;
    if (target[mirrored / 8] & (uint8_t)(1u << (mirrored % 8))) {
        frame[mirrored / 8] |= (uint8_t)(1u << (mirrored % 8));
    }
}

// ---------------------------------------------------------------------------
// Boot animation. Runs once, at the start of display_task, before its normal
// loop begins -- non-blocking with respect to everything else: net/
// mqtt are already started by the time display_task exists (see app_main's
// ordering), so this doesn't delay them by a single tick.
//
// Reveals the REAL current face (not a generic test pattern) one individual
// segment at a time, in actual reading order -- time, then date, month,
// year, the indicator LEDs, and the weekday last -- while brightness ramps
// smoothly from dark up to whatever the clock's actual current mode already
// wants (brightness_init() has already run by the time this task starts, so
// brightness_get_pct() is real, not a placeholder; if the configured
// brightness is genuinely 0 this correctly stays dark throughout).
//
// The order is an explicit flat list, not grouped stages -- an earlier
// version lit whole groups (all of "time", then all of "date", ...) at once,
// which read as chunky jumps rather than individual lights coming on. It's
// assembled at runtime rather than a single static array because the
// weekday pair depends on today's actual day.
// ---------------------------------------------------------------------------
static void play_boot_animation(void)
{
    struct tm t;
    if (!clockrtc_read(&t)) {
        time_t now = time(nullptr);
        localtime_r(&now, &t);
    }
    clock_config_t cfg;
    config_get(&cfg);

    uint8_t target[DISPLAY_FRAME_LEN];
    memset(target, 0, sizeof(target));
    render_all(target, &t, &cfg, /*colon_on=*/true, /*wifi_alert=*/false);

    // brightness_init() (in app_main, before this task exists) computes the
    // real target synchronously -- including sun mode, live off the RTC's
    // actual time, not a stale/cached value -- and applies it to the
    // hardware immediately so the display isn't black while everything
    // else starts up. That means by the time this animation runs, the OE
    // duty is already sitting at the target, not 0 -- so without this
    // explicit reset the very first frame below would flash to full target
    // brightness for an instant before dropping back down to begin the
    // ramp, rather than a clean fade from dark.
    const uint8_t target_pct = brightness_get_pct();
    display_set_brightness(0);

    uint8_t frame[DISPLAY_FRAME_LEN];
    memset(frame, 0, sizeof(frame));

    // Center-out rings from the colon (ring 0) outward -- ring N is
    // conceptually "N reading-steps from the middle of the face" rather than
    // physical chain distance, since that's what the colon-outward feel
    // actually reads as to a viewer. Within each ring, order is shuffled
    // (Fisher-Yates, esp_random()) for a sparkle rather than a clean sweep;
    // ring order itself stays fixed so it still reads as expanding outward
    // overall. Brightness ramps continuously across the WHOLE animation,
    // not per-ring or per-step, so segments sparkling in and the face
    // brightening happen as one motion rather than looking like two
    // separate effects stapled together.
    const int dow = dow_index(&t);
    int8_t rings[5][32];
    int ring_n[5] = {0};
    rings[0][ring_n[0]++] = COLON_CHAIN_OUTPUT;
    { int8_t *r = rings[1];
      r[ring_n[1]++] = H1_SEG_B; r[ring_n[1]++] = H1_SEG_C;
      for (int i = 0; i < 7; i++) r[ring_n[1]++] = H2_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[1]++] = M1_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[1]++] = M2_SEG[i]; }
    { int8_t *r = rings[2];
      for (int i = 0; i < 7; i++) r[ring_n[2]++] = D1_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[2]++] = D2_SEG[i];
      r[ring_n[2]++] = O1_SEG_B; r[ring_n[2]++] = O1_SEG_C;
      for (int i = 0; i < 7; i++) r[ring_n[2]++] = O2_SEG[i]; }
    { int8_t *r = rings[3];
      for (int i = 0; i < 7; i++) r[ring_n[3]++] = Y1_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[3]++] = Y2_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[3]++] = Y3_SEG[i];
      for (int i = 0; i < 7; i++) r[ring_n[3]++] = Y4_SEG[i]; }
    { int8_t *r = rings[4];
      r[ring_n[4]++] = LED_D; r[ring_n[4]++] = LED_M; r[ring_n[4]++] = LED_Y; r[ring_n[4]++] = LOGO_OUT;
      r[ring_n[4]++] = DOW_SEG[dow][0]; r[ring_n[4]++] = DOW_SEG[dow][1]; }

    int total = 0;
    for (int rg = 0; rg < 5; rg++) {
        // Fisher-Yates using the chip's hardware RNG -- a real shuffle, not
        // just "looks random"; esp_random() is available from boot with no
        // WiFi/entropy-pool wait, unlike esp_fill_random()'s documented
        // caveats about early-boot quality, which don't apply here anyway
        // since a boot-animation shuffle has no security stake in it.
        for (int i = ring_n[rg] - 1; i > 0; i--) {
            int j = (int)(esp_random() % (uint32_t)(i + 1));
            int8_t tmp = rings[rg][i]; rings[rg][i] = rings[rg][j]; rings[rg][j] = tmp;
        }
        total += ring_n[rg];
    }

    const TickType_t step_delay = pdMS_TO_TICKS(2400 / total);
    int done = 0;
    for (int rg = 0; rg < 5; rg++) {
        for (int i = 0; i < ring_n[rg]; i++) {
            reveal_output(frame, target, rings[rg][i]);
            display_write_frame(frame);
            done++;
            // Ramps toward the gamma-corrected target level, not a plain
            // linear pct*10 (that was the bug -- see brightness_level_for_pct's
            // own comment). Interpolating the CORRECTED end value, rather than
            // gamma-correcting the fraction itself, is a cheap approximation
            // that's fine for a fade nobody's measuring, and guarantees the
            // ramp's last step lands exactly on the same value the final
            // call below sets.
            uint16_t ramp_target = brightness_level_for_pct(target_pct);
            display_set_brightness((uint16_t)((uint32_t)ramp_target * done / total));
            vTaskDelay(step_delay);
        }
    }
    display_write_frame(target);
    display_set_brightness(brightness_level_for_pct(target_pct));
}

// ---------------------------------------------------------------------------
// Display task. Owns the SPI shift chain. The LEDC channel belongs to the
// brightness task -- see the ownership note above.
//
// Highest priority of the application tasks: it has a hard 1 Hz beat and does
// very little work, so letting it preempt everything costs nothing and means
// the clock keeps ticking no matter what the network is doing. That property
// is the entire reason this port exists.
// ---------------------------------------------------------------------------
static void display_task(void *arg)
{
    play_boot_animation();

    uint8_t frame[DISPLAY_FRAME_LEN];
    bool colon = false;
    TickType_t next = xTaskGetTickCount();

    while (true) {
        clock_config_t cfg;
        config_get(&cfg);

        // The RTC is the source of truth, exactly as on the ESP8266: the face
        // must be right with no network at all. Falls back to system time only
        // if the chip doesn't answer.
        struct tm t;
        if (!clockrtc_read(&t)) {
            time_t now = time(nullptr);
            localtime_r(&now, &t);
        }

        memset(frame, 0, sizeof(frame));
        int held = button_held_secs();
        if (display_manual_active()) {
            display_manual_render(frame);
        } else if (held > 0) {
            render_button_hold(frame, held);
        } else {
            render_all(frame, &t, &cfg, colon, wifi_alert_active());
        }
        display_write_frame(frame);

        maybe_auto_reboot(&t);

        // On for 200ms then blanked for 800ms, rather than a 50/50 square wave:
        // one clear flash per second that can actually be counted, instead of a
        // cycle that only completes every two seconds. (The delay below is
        // chosen by the FLIPPED value of `colon`, since it governs how long the
        // frame just rendered -- with the pre-flip value -- stays on screen.)
        colon = !colon;
        vTaskDelayUntil(&next, pdMS_TO_TICKS(colon ? 800 : 200));
    }
}

// ---------------------------------------------------------------------------
// Health task. Prints what the ESP8266 build exposed over /api/state, until
// there is a web server here to serve it.
//
// Free heap and the largest free block are both printed deliberately: the
// ESP8266 taught that free heap alone hides fragmentation, because it stays
// flat while the largest contiguous run shrinks.
// ---------------------------------------------------------------------------
static void health_task(void *arg)
{
    while (true) {
        multi_heap_info_t info;
        heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        net_status_t net;
        net_get_status(&net);
        telemetry_t tel;
        telemetry_get(&tel);
        ESP_LOGI(TAG, "uptime=%llus cpu=%u%% temp=%.1fC free=%u min_free=%u largest_block=%u "
                 "tasks=%u tightest=%s/%uB wifi=%s ip=%s rssi=%d drops=%u",
                 esp_timer_get_time() / 1000000ULL,
                 tel.cpu_valid ? tel.cpu_pct : 0,
                 tel.temp_valid ? tel.temp_c : 0.0f,
                 (unsigned)info.total_free_bytes,
                 (unsigned)tel.min_free_heap,
                 (unsigned)info.largest_free_block,
                 (unsigned)uxTaskGetNumberOfTasks(),
                 tel.tightest_task[0] ? tel.tightest_task : "-",
                 (unsigned)tel.tightest_stack_free,
                 net.connected ? "up" : "down",
                 net.ip[0] ? net.ip : "-",
                 net.rssi,
                 (unsigned)net.disconnects);
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}

extern "C" void app_main(void)
{
    ESP_LOGI(TAG, "Clockwise C3 %s starting", FW_VERSION);

    // The event log first of all, so anything that happens during the rest of
    // startup -- including a failure -- has somewhere to be recorded.
    ESP_ERROR_CHECK(evlog_init());
    evlog_add("Booted, reason: %s", reset_reason_text());

    // Config next: it brings up NVS, and everything after it wants settings.
    ESP_ERROR_CHECK(config_init());

    ESP_ERROR_CHECK(telemetry_init());

    // Before net: the RTC is the timekeeper and SNTP only corrects it, so the
    // clock should already know the time from its own hardware by the time the
    // network is even attempted. That ordering is the whole reason a clock with
    // no WiFi is still a clock.
    ESP_ERROR_CHECK(clockrtc_init());
    ESP_ERROR_CHECK(button_init());

    ESP_ERROR_CHECK(display_init());
    {
        // display_init() itself always brings the OE timer up at the fixed
        // 20 kHz default; apply whatever the debug console's 'f' command
        // last saved, if different, now that config is available.
        clock_config_t boot_cfg;
        config_get(&boot_cfg);
        if (boot_cfg.oe_freq_hz != 0) display_set_oe_freq(boot_cfg.oe_freq_hz);
    }

    // Stack sizes are first guesses. CONFIG_FREERTOS_CHECK_STACKOVERFLOW_CANARY
    // is on so an undersized one says so instead of corrupting a neighbour;
    // tune them with uxTaskGetStackHighWaterMark() once each task does real
    // work rather than by guessing upward.
    // Every subsystem is brought up before ANY task that reads one is started.
    //
    // This ordering is not stylistic. The first version created display_task
    // and health_task here, ahead of radar_init(), and health_task calls
    // radar_get_reading() -- which takes a mutex that radar_init() had not
    // created yet. health_task shares priority 1 with main_task, so the moment
    // net_init() blocked, the scheduler ran health_task and it took a NULL
    // semaphore. First boot on real hardware panicked before reaching the
    // second log line. A getter is only safe to call once its component's
    // init has returned, so no task may start until they all have.

    // Not fatal when it fails: ESP_ERR_INVALID_STATE just means no SSID is
    // stored yet. A clock with no network is still a clock, which is the whole
    // design principle carried over from the ESP8266 build -- the display and
    // the RTC never depend on WiFi being up.
    esp_err_t nerr = net_init();
    if (nerr == ESP_ERR_INVALID_STATE) {
        // No stored network. Open the setup portal, which on success saves the
        // credentials and reboots -- so anything after this line only runs when
        // setup timed out, and the clock carries on as a display-only device
        // rather than sitting on a captive portal forever.
        ESP_LOGW(TAG, "no credentials -- opening setup portal");
        setup_run_portal(SETUP_PORTAL_TIMEOUT_SEC);
    } else if (nerr != ESP_OK) {
        ESP_LOGW(TAG, "net not started: %s", esp_err_to_name(nerr));
    }

    // Lights the display immediately -- display_init() leaves the active-low
    // OE dark.
    ESP_ERROR_CHECK(brightness_init());

    // esp_http_server runs its own internal task(s); http_init() just starts
    // and registers routes rather than handing back something to schedule
    // here. Started after net so its handlers have something to query from
    // the first request.
    ESP_ERROR_CHECK(http_init());

    // No-ops cleanly if no broker is configured yet; its own task polls
    // config for host/port changes and (re)connects when they appear.
    ESP_ERROR_CHECK(mqtt_init());

    // Only now: the two tasks owned directly by main.
    xTaskCreate(display_task, "display", 3072, nullptr, 6, nullptr);
    // 4096, not 3072: with runtime stats reporting it, `health` showed only
    // 680 bytes of headroom -- its one ESP_LOGI has a dozen arguments and
    // formatting them is not free. Measured, not guessed, which is the whole
    // point of tracking the high-water mark.
    xTaskCreate(health_task,  "health",  4096, nullptr, 1, nullptr);

    ESP_LOGI(TAG, "tasks started");
}
