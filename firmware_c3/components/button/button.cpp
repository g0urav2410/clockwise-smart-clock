#include "button.h"
#include "pins.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_wifi.h"

#include "config.h"
#include "evlog.h"

static const char *TAG = "button";

#define TIER_WIFI_RESET_S     3
#define TIER_FACTORY_RESET_S  8
#define TIER_ABORT_S         15

#define POLL_MS  50
#define DEBOUNCE_SAMPLES 3

static volatile int s_held_secs = 0;

int button_held_secs(void) { return s_held_secs; }

static void do_wifi_reset(void)
{
    ESP_LOGW(TAG, "WiFi reset -- clearing saved network");
    evlog_add_stamped("Button: WiFi reset");

    clock_config_t cfg;
    config_get(&cfg);
    cfg.wifi_ssid[0] = '\0';
    cfg.wifi_pass[0] = '\0';
    config_set(&cfg);
    config_flush();

    // Clear the driver's own copy too. On the ESP8266 the SDK kept a shadow
    // copy in its separate flash area that survived this and got re-adopted on
    // the next boot, so the clock rejoined the network it had just been told to
    // forget. The setup portal hit the same thing on this chip's first run --
    // see the note in setup.cpp.
    esp_wifi_disconnect();
    wifi_config_t blank = {};
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_config(WIFI_IF_STA, &blank);
    esp_wifi_restore();

    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void do_factory_reset(void)
{
    ESP_LOGW(TAG, "factory reset -- clearing WiFi and all settings");
    evlog_add_stamped("Button: factory reset");

    esp_wifi_disconnect();
    esp_wifi_restore();
    config_reset();          // defaults, written immediately

    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void button_task(void *arg)
{
    int stable_low = 0;
    bool pressed = false;
    TickType_t press_start = 0;

    while (true) {
        // Active low: idles high through the internal pull-up.
        bool low = (gpio_get_level((gpio_num_t)PIN_BUTTON) == 0);

        if (low) {
            if (stable_low < DEBOUNCE_SAMPLES) stable_low++;
        } else {
            stable_low = 0;
        }
        bool now_pressed = (stable_low >= DEBOUNCE_SAMPLES);

        if (now_pressed && !pressed) {
            pressed = true;
            press_start = xTaskGetTickCount();
            s_held_secs = 0;
        } else if (now_pressed) {
            int secs = (xTaskGetTickCount() - press_start) * portTICK_PERIOD_MS / 1000;
            if (secs > TIER_ABORT_S) secs = TIER_ABORT_S;   // the display stops counting here
            s_held_secs = secs;
        } else if (!now_pressed && pressed) {
            int secs = s_held_secs;
            pressed = false;
            s_held_secs = 0;

            // Acted on release, not on reaching the threshold, so letting go
            // early genuinely cancels. Past the abort tier nothing fires.
            if (secs >= TIER_ABORT_S)            { ESP_LOGI(TAG, "hold cancelled"); }
            else if (secs >= TIER_FACTORY_RESET_S) do_factory_reset();
            else if (secs >= TIER_WIFI_RESET_S)    do_wifi_reset();
        }

        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t button_init(void)
{
    gpio_config_t io = {};
    io.pin_bit_mask = (1ULL << PIN_BUTTON);
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_ENABLE;
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) return err;

    xTaskCreate(button_task, "button", 3072, nullptr, 3, nullptr);
    ESP_LOGI(TAG, "watching GPIO%d (3s wifi / 8s factory / 15s cancel)", PIN_BUTTON);
    return ESP_OK;
}
