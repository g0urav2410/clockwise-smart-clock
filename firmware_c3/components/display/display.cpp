#include "display.h"
#include "pins.h"

#include <string.h>
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "esp_log.h"
#include "esp_rom_sys.h"

static const char *TAG = "display";

static spi_device_handle_t s_spi = nullptr;

// 20 kHz is above hearing and was already the target on the ESP8266; the
// difference is that here a hardware timer produces it, so WiFi activity cannot
// stretch a pulse. At 20 kHz off the 80 MHz APB clock the counter allows
// 11 bits, and 10 is used so the duty range matches the existing firmware's
// 0-1023 and its measured gamma curves carry over unchanged.
#define OE_FREQ_HZ    20000
#define OE_RES        LEDC_TIMER_10_BIT
#define OE_DUTY_MAX   ((1 << 10) - 1)
// LEDC's duty parameter is documented as valid over [0, 2**duty_resolution]
// inclusive -- one tick beyond OE_DUTY_MAX -- and only that top value is
// genuinely 100% duty with no PWM edge at all. Using OE_DUTY_MAX (1023) for
// "fully dark" leaves a 1/1024 sliver each cycle where OE briefly goes
// active, a real (if faint) glow at 0% brightness rather than true off.
#define OE_DUTY_FULL  (1 << 10)

// The datasheet has data shifting on the rising edge and LE transparent while
// high, so mode 0 with a latch pulse after the frame.
#define SPI_CLOCK_HZ  (10 * 1000 * 1000)

esp_err_t display_init(void)
{
    gpio_config_t out = {};
    out.pin_bit_mask = (1ULL << PIN_DISP_LATCH);
    out.mode = GPIO_MODE_OUTPUT;
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(PIN_DISP_LATCH, 0);

    spi_bus_config_t bus = {};
    bus.mosi_io_num = PIN_DISP_DATA;
    bus.miso_io_num = -1;              // write-only chain
    bus.sclk_io_num = PIN_DISP_CLK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = DISPLAY_FRAME_LEN;
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) { ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err)); return err; }

    spi_device_interface_config_t dev = {};
    dev.clock_speed_hz = SPI_CLOCK_HZ;
    dev.mode = 0;
    dev.spics_io_num = -1;             // latch is pulsed per frame, not per byte
    dev.queue_size = 2;
    // Hardware SPI defaults to MSB-first per byte, which would make bit 7 of
    // frame[0] the first output shifted into the chain -- the opposite of
    // what display_write_frame()'s contract in display.h promises callers
    // ("bit 0 of frame[0] is the first output"). This flag is what actually
    // makes that promise true; without it every caller's bit numbering would
    // be silently reversed within each byte.
    dev.flags = SPI_DEVICE_TXBIT_LSBFIRST;
    err = spi_bus_add_device(SPI2_HOST, &dev, &s_spi);
    if (err != ESP_OK) { ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err)); return err; }

    // The shift registers themselves hold whatever was last latched into
    // them (power-on garbage, or a stale frame from before this boot) --
    // gating OE dark hides that from view but a faint glow was still
    // observed, so clear the registers themselves too, before OE is even
    // configured below.
    uint8_t blank[DISPLAY_FRAME_LEN] = {0};
    display_write_frame(blank);

    ledc_timer_config_t timer = {};
    timer.speed_mode = LEDC_LOW_SPEED_MODE;
    timer.duty_resolution = OE_RES;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = OE_FREQ_HZ;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t ch = {};
    ch.gpio_num = PIN_DISP_OE;
    ch.speed_mode = LEDC_LOW_SPEED_MODE;
    ch.channel = LEDC_CHANNEL_0;
    ch.timer_sel = LEDC_TIMER_0;
    ch.duty = OE_DUTY_FULL;            // OE is active low, so full duty = dark
    ch.hpoint = 0;
    ESP_ERROR_CHECK(ledc_channel_config(&ch));

    ESP_LOGI(TAG, "chain on SPI2 (data=%d clk=%d latch=%d), OE on GPIO%d at %d Hz",
             PIN_DISP_DATA, PIN_DISP_CLK, PIN_DISP_LATCH, PIN_DISP_OE, OE_FREQ_HZ);
    return ESP_OK;
}

esp_err_t display_write_frame(const uint8_t frame[DISPLAY_FRAME_LEN])
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;

    spi_transaction_t t = {};
    t.length = DISPLAY_FRAME_LEN * 8;
    t.tx_buffer = frame;
    esp_err_t err = spi_device_polling_transmit(s_spi, &t);
    if (err != ESP_OK) return err;

    // Pulse the latch to move the shift registers to the outputs. The chips
    // need only tens of nanoseconds; a couple of microseconds is generous and
    // still far shorter than a FreeRTOS tick, so no yielding here.
    gpio_set_level(PIN_DISP_LATCH, 1);
    esp_rom_delay_us(2);
    gpio_set_level(PIN_DISP_LATCH, 0);
    return ESP_OK;
}

bool display_set_oe_freq(uint32_t hz)
{
    if (hz < 100 || hz > 40000) return false;
    uint32_t duty = ledc_get_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    ledc_timer_config_t timer = {};
    timer.speed_mode = LEDC_LOW_SPEED_MODE;
    timer.duty_resolution = OE_RES;
    timer.timer_num = LEDC_TIMER_0;
    timer.freq_hz = hz;
    timer.clk_cfg = LEDC_AUTO_CLK;
    if (ledc_timer_config(&timer) != ESP_OK) return false;
    // ledc_timer_config() resets duty to 0 -- put back whatever brightness
    // was actually showing, or this silently blacks out the display.
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    return true;
}

void display_set_brightness(uint16_t per_mille)
{
    if (per_mille > 1000) per_mille = 1000;
    // OE is active low: more light means less duty. per_mille==0 is
    // special-cased to the true full-duty value (see OE_DUTY_FULL) rather
    // than the formula below, which tops out at OE_DUTY_MAX (1023) --
    // genuinely dark, not a near-dark PWM sliver.
    uint32_t duty = (per_mille == 0)
        ? OE_DUTY_FULL
        : OE_DUTY_MAX - (uint32_t)per_mille * OE_DUTY_MAX / 1000;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

// ---------------------------------------------------------------------------
// Manual/bring-up mode. Addresses outputs in the legacy segment-map's
// numbering -- the same one SEGMENT_MAP.md and main.cpp's set_out() use, and
// the same one the ESP8266 build's own manual-mode commands used -- rather
// than this file's raw SPI bit order, by applying the same
// (DISPLAY_OUTPUTS-1-N) mirror set_out() does. Originally this addressed raw
// wire order instead (on the theory that a from-scratch bring-up tool
// shouldn't assume a map exists yet), but the actual use here is checking a
// map that already exists against physical reality, output number for
// output number -- which needs the SAME numbering octave everything else on
// this clock uses, not a second one to mentally convert through.
// ---------------------------------------------------------------------------
static bool s_manual_active = false;
static uint8_t s_manual_frame[DISPLAY_FRAME_LEN];
static int s_manual_pos = -1;   // -1: not a single-output selection (e.g. after add_chip)

static void manual_set_bit(int out)
{
    if (out < 0 || out >= DISPLAY_OUTPUTS) return;
    int mirrored = (DISPLAY_OUTPUTS - 1) - out;
    s_manual_frame[mirrored / 8] |= (uint8_t)(1u << (mirrored % 8));
}

bool display_manual_active(void) { return s_manual_active; }

void display_manual_set_output(int out)
{
    if (out < 0 || out >= DISPLAY_OUTPUTS) return;
    memset(s_manual_frame, 0, sizeof(s_manual_frame));
    manual_set_bit(out);
    s_manual_pos = out;
    s_manual_active = true;
}

void display_manual_add_chip(int chip)
{
    if (chip < 0 || chip >= DISPLAY_CHIPS) return;
    s_manual_active = true;
    s_manual_pos = -1;   // a whole chip lit, not one steppable position
    for (int o = 0; o < 16; o += 2) manual_set_bit(chip * 16 + o);
}

void display_manual_step(int delta)
{
    if (!s_manual_active || s_manual_pos < 0) return;
    int next = s_manual_pos + delta;
    if (next < 0 || next >= DISPLAY_OUTPUTS) return;
    display_manual_set_output(next);
}

void display_manual_clear(void)
{
    memset(s_manual_frame, 0, sizeof(s_manual_frame));
    s_manual_pos = -1;
    s_manual_active = true;
}

void display_manual_resume(void)
{
    s_manual_active = false;
    s_manual_pos = -1;
}

void display_manual_render(uint8_t frame[DISPLAY_FRAME_LEN])
{
    memcpy(frame, s_manual_frame, DISPLAY_FRAME_LEN);
}


