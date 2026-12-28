#include "clockrtc.h"
#include "pins.h"

#include <string.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "evlog.h"

static const char *TAG = "rtc";

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static bool s_present = false;

#define RTC_TIMEOUT_MS 100

static inline int bcd_to_dec(uint8_t b) { return (b >> 4) * 10 + (b & 0x0F); }
static inline uint8_t dec_to_bcd(int d) { return (uint8_t)(((d / 10) << 4) | (d % 10)); }

// The write-protect dance from the datasheet: WRTC1 (0x10 bit 7) then
// WRTC2/WRTC3 (0x0F bits 2 and 7) to unlock, in that order, and the reverse to
// lock again. Skipping it makes writes silently do nothing.
static bool write_enable(void)
{
    uint8_t a[2] = { 0x10, 0x80 };
    uint8_t b[2] = { 0x0F, 0x84 };
    if (i2c_master_transmit(s_dev, a, 2, RTC_TIMEOUT_MS) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    if (i2c_master_transmit(s_dev, b, 2, RTC_TIMEOUT_MS) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    return true;
}

static void write_disable(void)
{
    uint8_t a[2] = { 0x0F, 0x00 };
    uint8_t b[2] = { 0x10, 0x00 };
    i2c_master_transmit(s_dev, a, 2, RTC_TIMEOUT_MS);
    vTaskDelay(pdMS_TO_TICKS(10));
    i2c_master_transmit(s_dev, b, 2, RTC_TIMEOUT_MS);
    vTaskDelay(pdMS_TO_TICKS(10));
}

// When the chip isn't there, stop hammering the bus. The display reads the
// time every beat, so an absent RTC otherwise means a failed I2C transaction
// several times a second -- each one logging three lines from the driver,
// which buries every other message and wastes bus time on a device that is not
// going to answer. Re-probed occasionally so wiring one up later still works
// without a reboot.
#define ABSENT_RETRY_US (30 * 1000000LL)
static int64_t s_last_probe_us = 0;

bool clockrtc_read(struct tm *out)
{
    if (!s_dev) return false;

    int64_t now_us = esp_timer_get_time();
    if (!s_present && s_last_probe_us != 0 && (now_us - s_last_probe_us) < ABSENT_RETRY_US) {
        return false;
    }
    s_last_probe_us = now_us;

    uint8_t reg = 0x00;
    uint8_t r[7];
    if (i2c_master_transmit_receive(s_dev, &reg, 1, r, sizeof(r), RTC_TIMEOUT_MS) != ESP_OK) {
        s_present = false;
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->tm_sec = bcd_to_dec(r[0] & 0x7F);
    out->tm_min = bcd_to_dec(r[1] & 0x7F);

    // Datasheet 4.2: bit7 = 12/24 mode select (0 = 12h), bit5 = AM/PM and only
    // meaningful in 12h mode, D4:D0 = BCD hour 1-12. Masking 0x1F drops both.
    int h12 = bcd_to_dec(r[2] & 0x1F);
    bool pm = (r[2] & 0x20) != 0;
    if (h12 < 1 || h12 > 12) return false;      // same sanity test as the ESP8266
    out->tm_hour = (h12 % 12) + (pm ? 12 : 0);

    out->tm_mday = bcd_to_dec(r[4]);
    out->tm_mon  = bcd_to_dec(r[5]) - 1;        // chip is 1-12, struct tm is 0-11
    out->tm_year = 100 + bcd_to_dec(r[6]);      // chip holds 00-99 meaning 2000+
    out->tm_isdst = -1;

    // Day-of-week is COMPUTED from the date, not read from register 03H --
    // deliberately, and carried over from the ESP8266 build. That register is
    // only rewritten when the firmware sets the time, so if the chip fails to
    // auto-increment it at midnight it stays wrong for days and there is
    // nothing to notice it. The date is self-correcting; this derives from it.
    // (Sakamoto's method; returns 0=Sun..6=Sat, matching tm_wday.)
    {
        static const int t[] = {0,3,2,5,0,3,5,1,4,6,2,4};
        int yr = out->tm_year + 1900;
        int mo1 = out->tm_mon + 1;
        int y = yr;
        if (mo1 < 3) y -= 1;
        out->tm_wday = (y + y/4 - y/100 + y/400 + t[mo1 - 1] + out->tm_mday) % 7;
    }

    s_present = true;
    return true;
}

bool clockrtc_read_raw(uint8_t out[7])
{
    if (!s_dev) return false;
    uint8_t reg = 0x00;
    return i2c_master_transmit_receive(s_dev, &reg, 1, out, 7, RTC_TIMEOUT_MS) == ESP_OK;
}

bool clockrtc_write(const struct tm *in)
{
    if (!s_dev) return false;

    // Always 12-hour mode, bit7 fixed at 0.
    //
    // An earlier version of the ESP8266 firmware OR'd PM into bit7 -- the MODE
    // bit -- instead of bit5, so the chip's hour format flipped depending on
    // whether it happened to be morning or afternoon when the write landed.
    // That left the registers in an inconsistent state and is the likely cause
    // of day-of-week getting stuck. Worth not rediscovering.
    bool pm = (in->tm_hour >= 12);
    int h12 = in->tm_hour % 12;
    if (h12 == 0) h12 = 12;

    if (!write_enable()) return false;

    uint8_t buf[8];
    buf[0] = 0x00;
    buf[1] = dec_to_bcd(in->tm_sec);
    buf[2] = dec_to_bcd(in->tm_min);
    buf[3] = (uint8_t)(dec_to_bcd(h12) | (pm ? 0x20 : 0x00));
    buf[4] = (uint8_t)(in->tm_wday & 0x07);
    buf[5] = dec_to_bcd(in->tm_mday);
    buf[6] = dec_to_bcd(in->tm_mon + 1);
    buf[7] = dec_to_bcd((in->tm_year + 1900) % 100);
    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), RTC_TIMEOUT_MS);

    write_disable();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "write failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

bool clockrtc_sync_to_system(void)
{
    struct tm t;
    if (!clockrtc_read(&t)) return false;

    // The chip holds local time, so mktime -- which interprets a struct tm as
    // local -- is the correct inverse here, given TZ is already set from config.
    time_t epoch = mktime(&t);
    if (epoch <= 0) return false;

    struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    ESP_LOGI(TAG, "system clock set from RTC: %04d-%02d-%02d %02d:%02d:%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    return true;
}

bool clockrtc_present(void) { return s_present; }

esp_err_t clockrtc_init(void)
{
    // A missing device is a normal, reportable condition here, not something
    // the I2C driver should narrate three lines at a time. We report it once
    // ourselves and back off; its errors add nothing.
    esp_log_level_set("i2c.master", ESP_LOG_NONE);

    i2c_master_bus_config_t bus = {};
    bus.i2c_port = I2C_NUM_0;
    bus.sda_io_num = PIN_I2C_SDA;
    bus.scl_io_num = PIN_I2C_SCL;
    bus.clk_source = I2C_CLK_SRC_DEFAULT;
    bus.glitch_ignore_cnt = 7;
    bus.flags.enable_internal_pullup = true;   // external pull-ups are still expected
    esp_err_t err = i2c_new_master_bus(&bus, &s_bus);
    if (err != ESP_OK) { ESP_LOGE(TAG, "i2c bus: %s", esp_err_to_name(err)); return err; }

    i2c_device_config_t dev = {};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = I2C_ADDR_RTC;
    dev.scl_speed_hz = 100000;
    err = i2c_master_bus_add_device(s_bus, &dev, &s_dev);
    if (err != ESP_OK) { ESP_LOGE(TAG, "i2c device: %s", esp_err_to_name(err)); return err; }

    // A missing RTC is not fatal: the clock still runs off SNTP, it just loses
    // time across a power cut. Saying so once is better than failing to boot.
    struct tm t;
    if (clockrtc_read(&t)) {
        ESP_LOGI(TAG, "found, reads %04d-%02d-%02d %02d:%02d:%02d",
                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
        clockrtc_sync_to_system();
    } else {
        ESP_LOGW(TAG, "no response at 0x%02X -- running on network time only", I2C_ADDR_RTC);
        evlog_add("RTC not responding");
    }
    return ESP_OK;
}
