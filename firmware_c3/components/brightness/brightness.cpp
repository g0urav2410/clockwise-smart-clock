#include "brightness.h"

#include <math.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "config.h"
#include "display.h"

static const char *TAG = "brightness";

#ifndef PI
#define PI 3.14159265358979323846f
#endif

static inline float radians_f(float d) { return d * PI / 180.0f; }
static inline float degrees_f(float r) { return r * 180.0f / PI; }
static inline int   clamp_i(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float clamp_f(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// The PWM is driven through display_set_brightness(), which takes 0-1000. The
// ESP8266 worked in 0-1023 duty; the scale differs, the curve doesn't.
#define LEVEL_MAX 1000

static volatile uint8_t s_current_pct = 0;

// esp_timer microseconds of the last floor write that arrived over MQTT, or 0
// when nothing has driven the floor since boot.
//
// Not persisted, deliberately: after a reboot the floor is untrusted until
// Home Assistant speaks again, which is the safe direction to be wrong in.
static volatile int64_t s_floor_write_us = 0;

// 0 in the blob means "unset", not "never expire" -- see config.h.
static inline uint32_t floor_stale_minutes(const clock_config_t *cfg)
{
    return cfg->min_stale_min ? cfg->min_stale_min : 30;
}

void brightness_note_floor_write(void) { s_floor_write_us = esp_timer_get_time(); }

bool brightness_floor_following(void) { return s_floor_write_us != 0; }

bool brightness_floor_stale(void)
{
    clock_config_t cfg;
    config_get(&cfg);
    if (!cfg.min_enabled) return false;
    // Never written since boot counts as stale, not as a permanent floor.
    // Treating 0 as "set by hand, never expires" was the ESP8266's original
    // rule and it made the reboot case exactly backwards: the clock forgot it
    // had been following the room and froze at whatever Home Assistant last
    // said. There is no by-hand case to protect -- a fixed floor is what the
    // schedule's night level and sun mode's sun_night_pct already are.
    if (s_floor_write_us == 0) return true;
    int64_t age_us = esp_timer_get_time() - s_floor_write_us;
    return age_us > (int64_t)floor_stale_minutes(&cfg) * 60 * 1000000LL;
}
static volatile int s_preview_pct = -1;      // <0 = no preview active
static uint16_t s_level = 0;                 // what's actually on the PWM now

// ---------------------------------------------------------------------------
// Solar position. Pure maths, ported unchanged in intent from the ESP8266
// build -- it describes the sky, not the chip.
// ---------------------------------------------------------------------------
static int day_of_year(int yr, int mo, int dd)
{
    static const int cum[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    int n = cum[clamp_i(mo, 1, 12) - 1] + dd;
    bool leap = (yr % 4 == 0 && yr % 100 != 0) || (yr % 400 == 0);
    if (leap && mo > 2) n++;
    return n;
}

// The system clock already knows today's correct UTC offset for the configured
// POSIX rule, DST included -- newlib resolves it against the current date.
static float tz_offset_hours(void)
{
    time_t now = time(nullptr);
    struct tm utc;
    gmtime_r(&now, &utc);
    utc.tm_isdst = -1;
    time_t as_if_local = mktime(&utc);
    return (float)(now - as_if_local) / 3600.0f;
}

// `morning`, when given, reports whether this moment is before solar noon --
// free here, since true solar time is computed on the way to the elevation.
// Needed because dawn and dusk have separate twilight floors, and elevation
// alone can't tell them apart: the same height happens twice a day.
static float solar_elevation(const clock_config_t *cfg, int yr, int mo, int dd,
                             int h24, int minute, bool *morning)
{
    const float tz = tz_offset_hours();
    const int   N  = day_of_year(yr, mo, dd);
    const float hour = h24 + minute / 60.0f;

    const float g = 2.0f * PI / 365.0f * (N - 1 + (hour - 12.0f) / 24.0f);
    const float eqtime = 229.18f * (0.000075f + 0.001868f * cosf(g)
                       - 0.032077f * sinf(g) - 0.014615f * cosf(2*g)
                       - 0.040849f * sinf(2*g));
    const float decl = 0.006918f - 0.399912f * cosf(g) + 0.070257f * sinf(g)
                     - 0.006758f * cosf(2*g) + 0.000907f * sinf(2*g)
                     - 0.002697f * cosf(3*g) + 0.00148f * sinf(3*g);

    const float time_offset = eqtime + 4.0f * cfg->lon - 60.0f * tz;
    const float tst = hour * 60.0f + time_offset;
    if (morning) *morning = (tst < 720.0f);   // 720 min true solar time = noon
    const float ha = radians_f(tst / 4.0f - 180.0f);
    const float la = radians_f(cfg->lat);

    float cosz = sinf(la) * sinf(decl) + cosf(la) * cosf(decl) * cosf(ha);
    cosz = clamp_f(cosz, -1.0f, 1.0f);
    return degrees_f(asinf(cosz));
}

// Highest the sun gets on this specific day. The hour term drops out at solar
// noon (ha=0), so only the declination is needed.
static float solar_peak_elevation(const clock_config_t *cfg, int yr, int mo, int dd)
{
    const int N = day_of_year(yr, mo, dd);
    const float g = 2.0f * PI / 365.0f * (N - 1);
    const float decl = 0.006918f - 0.399912f * cosf(g) + 0.070257f * sinf(g)
                     - 0.006758f * cosf(2*g) + 0.000907f * sinf(2*g)
                     - 0.002697f * cosf(3*g) + 0.00148f * sinf(3*g);
    const float la = radians_f(cfg->lat);
    float cosz = sinf(la) * sinf(decl) + cosf(la) * cosf(decl);
    cosz = clamp_f(cosz, -1.0f, 1.0f);
    return degrees_f(asinf(cosz));
}

// Brightness that follows the sun: dark at night, easing up through dawn,
// brightest around midday, easing back down at dusk.
//
// The ramp scales against *this day's own peak*, in sine space, not against a
// fixed degree ceiling. sun_high_deg used to be that ceiling, which is wrong
// except around one time of year: in midsummer the sun clears it quickly and
// sits flat at maximum for ten hours, while in midwinter at higher latitudes
// it may never reach it. It is still stored and served for
// compatibility, and is deliberately unused here.
static int sun_pct(const clock_config_t *cfg, int yr, int mo, int dd, int h24, int minute)
{
    bool morning = false;
    const float elev = solar_elevation(cfg, yr, mo, dd, h24, minute, &morning);
    // The sun is symmetric; the use of the clock isn't -- you're awake in the
    // evening and asleep before dawn -- so each end has its own floor.
    const float low = morning ? cfg->sun_dawn_deg : cfg->sun_dusk_deg;
    if (elev <= low) return cfg->sun_night_pct;

    const float peak = solar_peak_elevation(cfg, yr, mo, dd);
    // Ramp from the twilight floor to the peak, not from the horizon.
    // Dividing by sin(peak) alone looks right but breaks below the horizon:
    // sin of a negative elevation is negative, so everything after sunset
    // clamped to zero and the dusk setting could never do anything.
    const float s_low  = sinf(radians_f(low));
    const float s_peak = sinf(radians_f(peak));
    float t = (s_peak > s_low + 0.001f)
                ? (sinf(radians_f(elev)) - s_low) / (s_peak - s_low)
                : 1.0f;
    t = clamp_f(t, 0.0f, 1.0f);
    return cfg->sun_night_pct + (int)lroundf((cfg->sun_full_pct - cfg->sun_night_pct) * t);
}

// Scheduled brightness, ramping across the day/night boundaries rather than
// snapping. Working in minutes-since-boundary (mod a day) makes the midnight
// wrap fall out for free.
static int schedule_pct(const clock_config_t *cfg, int h24, int minute)
{
    const int now = h24 * 60 + minute;
    const int since_start = (now - cfg->night_start * 60 + 1440) % 1440;
    const int since_end   = (now - cfg->night_end   * 60 + 1440) % 1440;
    const int t = clamp_i(cfg->transition_min, 0, 240);

    if (t > 0 && since_start < t)   // ramping down into night
        return cfg->full_pct + (cfg->night_pct - cfg->full_pct) * since_start / t;
    if (t > 0 && since_end < t)     // ramping back up into day
        return cfg->night_pct + (cfg->full_pct - cfg->night_pct) * since_end / t;
    return (since_start < since_end) ? cfg->night_pct : cfg->full_pct;
}

// ---------------------------------------------------------------------------
// Perceptual curve. Equal steps in percent are not equal steps in apparent
// brightness, so percent is mapped through gamma (or the CIE curve at
// gamma 0) before it reaches the PWM.
//
// There is no dutyFloor here. That existed because the ESP8266's software PWM
// lost the bottom of its range to interrupt jitter; LEDC generates this in
// hardware, so a low duty is simply a low duty.
// ---------------------------------------------------------------------------
static uint16_t level_for_pct(const clock_config_t *cfg, int pct)
{
    if (pct <= 0) return 0;
    if (pct >= 100) return LEVEL_MAX;

    float lum;
    if (cfg->gamma_x100 == 0) {
        // CIE 1931: Y = ((L+16)/116)^3 above L=8, linear below the knee.
        const float L = (float)pct;
        lum = (L > 8.0f) ? powf((L + 16.0f) / 116.0f, 3.0f) : L / 903.3f;
    } else {
        const float g = clamp_i(cfg->gamma_x100, 100, 300) / 100.0f;
        lum = powf(pct / 100.0f, g);
    }
    return (uint16_t)clamp_i((int)lroundf(lum * LEVEL_MAX), 1, LEVEL_MAX);
}

uint16_t brightness_level_for_pct(int pct)
{
    clock_config_t cfg;
    config_get(&cfg);
    return level_for_pct(&cfg, pct);
}

// ---------------------------------------------------------------------------
// What the active mode wants right now.
// Returns false when there is no valid time yet and the mode needs one.
// ---------------------------------------------------------------------------
static bool mode_target_pct(const clock_config_t *cfg, int *out)
{
    if (cfg->mode == CLOCK_MODE_MANUAL) { *out = cfg->manual_pct; return true; }

    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    // Before the first SNTP sync the system clock sits in 1970, which would
    // put a scheduled clock into whatever "night" happened to be then. Fall
    // back to the day level: too bright is recoverable, dark looks broken.
    if (tmv.tm_year + 1900 < 2020) { *out = cfg->full_pct; return false; }

    int want = (cfg->mode == CLOCK_MODE_SUN)
                 ? sun_pct(cfg, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min)
                 : schedule_pct(cfg, tmv.tm_hour, tmv.tm_min);
    // The minimum-brightness floor, applied at the one point both automatic
    // modes funnel through so neither needs to know it exists. Lifts only --
    // a mode asking for more than the floor is left alone. Manual returned
    // above, before this, deliberately: see config.h.
    if (cfg->min_enabled && !brightness_floor_stale() && want < (int)cfg->min_pct)
        want = cfg->min_pct;
    *out = want;
    return true;
}

bool brightness_sun_elevation(float *deg)
{
    clock_config_t cfg;
    config_get(&cfg);
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year + 1900 < 2020) return false;
    *deg = solar_elevation(&cfg, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                           tmv.tm_hour, tmv.tm_min, nullptr);
    return true;
}

bool brightness_sun_pct(int *pct)
{
    clock_config_t cfg;
    config_get(&cfg);
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year + 1900 < 2020) return false;
    *pct = sun_pct(&cfg, tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                   tmv.tm_hour, tmv.tm_min);
    return true;
}

uint8_t brightness_get_pct(void) { return s_current_pct; }

// Each dragged-slider value arrives as a discrete network round-trip, not a
// continuous stream -- snapping to it instantly made every arrival visible
// as a hard step on the real LEDs. See brightness_task's preview branch for
// how this is smoothed (a continuous per-tick chase, not a fixed fade
// duration -- an earlier fixed-duration version is why this comment still
// exists here rather than being deleted outright).
void brightness_preview(int pct)
{
    s_preview_pct = (pct < 0) ? -1 : clamp_i(pct, 0, 100);
}

void brightness_cancel_preview(void) { brightness_preview(-1); }

// ---------------------------------------------------------------------------
// The task. Ticks fast enough for a fade to look smooth; the work per tick is
// a little floating-point and one PWM register write, and only when the level
// actually moved. 20ms (50Hz), matching the ESP8266 build's stepFade()
// throttle -- was 40ms/25Hz, half the ESP8266's rate, which is why its live
// slider drag felt smoother despite otherwise-identical logic. Plenty of
// headroom on this chip for the extra ticks.
#define TICK_MS 20

static void apply_level(uint16_t level)
{
    if (level == s_level) return;   // don't touch the PWM for no reason
    s_level = level;
    display_set_brightness(level);
}

static void brightness_task(void *arg)
{
    TickType_t next = xTaskGetTickCount();

    while (true) {
        clock_config_t cfg;
        config_get(&cfg);

        int target_pct;
        int preview = s_preview_pct;
        if (preview >= 0) {
            target_pct = preview;
        } else {
            mode_target_pct(&cfg, &target_pct);
        }
        target_pct = clamp_i(target_pct, 0, 100);
        s_current_pct = (uint8_t)target_pct;

        // Fade in level space, not percent: percent is far too coarse a step
        // at the dim end for the ramp to look continuous.
        uint16_t want = level_for_pct(&cfg, target_pct);
        if (want != s_level) {
            if (preview >= 0) {
                // Continuous exponential chase, not a discrete step count
                // toward a fixed target. The earlier version picked a fade
                // duration per update and divided it into TICK_MS-sized
                // steps -- but on a fast/local network the measured gap
                // between updates was often near the clamp floor (60ms),
                // which is only 1-2 ticks: `steps` floored to 1 and the
                // level jumped to the target almost immediately anyway,
                // reproducing the exact stutter the fade was meant to fix.
                // Moving a fixed fraction of the remaining distance every
                // tick has no such floor -- it reads as a smooth follow
                // whether updates arrive every 30ms or every 300ms, because
                // it's simply re-aimed at whatever the latest target is on
                // every tick rather than committing to a step plan.
                int delta = (int)want - (int)s_level;
                int step = delta / 4;   // ~25% of remaining distance per tick
                if (step == 0) step = (delta > 0) ? 1 : -1;
                apply_level((uint16_t)clamp_i((int)s_level + step, 0, LEVEL_MAX));
            } else {
                uint16_t fade_ms = cfg.fade_ms;
                if (fade_ms < TICK_MS) {
                    apply_level(want);
                } else {
                    int steps = fade_ms / TICK_MS;
                    if (steps < 1) steps = 1;
                    int delta = (int)want - (int)s_level;
                    int step = delta / steps;
                    if (step == 0) step = (delta > 0) ? 1 : -1;
                    int next_level = (int)s_level + step;
                    // Don't overshoot on the last step.
                    if ((delta > 0 && next_level > want) || (delta < 0 && next_level < want))
                        next_level = want;
                    apply_level((uint16_t)clamp_i(next_level, 0, LEVEL_MAX));
                }
            }
        }

        vTaskDelayUntil(&next, pdMS_TO_TICKS(TICK_MS));
    }
}

esp_err_t brightness_init(void)
{
    clock_config_t cfg;
    config_get(&cfg);

    // Light it up before the task's first tick. display_init() leaves the
    // active-low OE at full duty, i.e. dark, so without this the clock is
    // black for however long startup takes -- and was black indefinitely
    // before this component existed.
    int pct;
    mode_target_pct(&cfg, &pct);
    s_current_pct = (uint8_t)clamp_i(pct, 0, 100);
    apply_level(level_for_pct(&cfg, s_current_pct));

    xTaskCreate(brightness_task, "brightness", 3072, nullptr, 5, nullptr);
    ESP_LOGI(TAG, "started at %u%% (mode=%u)", s_current_pct, cfg.mode);
    return ESP_OK;
}
