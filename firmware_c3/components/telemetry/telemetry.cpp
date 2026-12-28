#include "telemetry.h"

#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "driver/temperature_sensor.h"

static const char *TAG = "telemetry";

static telemetry_t s_data;
static SemaphoreHandle_t s_lock;
static temperature_sensor_handle_t s_temp;

// Sampled every few seconds rather than on demand: reading the sensor and
// walking the task table both cost more than an HTTP handler should spend, and
// the numbers are only interesting as trends anyway.
#define SAMPLE_MS 5000

// ---------------------------------------------------------------------------
// CPU load. uxTaskGetSystemState gives cumulative runtime per task; load is the
// share of the interval that did NOT go to the idle task. Cumulative counters
// mean the first sample can only establish a baseline -- hence cpu_valid.
// ---------------------------------------------------------------------------
static uint32_t s_last_idle_ticks = 0;
static uint32_t s_last_total_ticks = 0;

static void sample_cpu(telemetry_t *out)
{
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    UBaseType_t n = uxTaskGetNumberOfTasks();
    TaskStatus_t *tasks = (TaskStatus_t *)calloc(n, sizeof(TaskStatus_t));
    if (!tasks) return;

    uint32_t total = 0;
    UBaseType_t got = uxTaskGetSystemState(tasks, n, &total);

    uint32_t idle = 0;
    uint32_t tightest = UINT32_MAX;
    const char *tightest_name = "";

    for (UBaseType_t i = 0; i < got; i++) {
        if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) idle += tasks[i].ulRunTimeCounter;
        // usStackHighWaterMark is in words, and is the minimum free the task
        // has ever had -- the worst case, not the current one.
        uint32_t free_bytes = (uint32_t)tasks[i].usStackHighWaterMark * sizeof(StackType_t);
        if (free_bytes < tightest) {
            tightest = free_bytes;
            tightest_name = tasks[i].pcTaskName;
        }
    }

    if (s_last_total_ticks != 0 && total > s_last_total_ticks) {
        uint32_t d_total = total - s_last_total_ticks;
        uint32_t d_idle  = idle  - s_last_idle_ticks;
        if (d_idle > d_total) d_idle = d_total;   // counters can race slightly
        out->cpu_pct = (uint8_t)(100 - (d_idle * 100 / d_total));
        out->cpu_valid = true;
    }
    s_last_total_ticks = total;
    s_last_idle_ticks = idle;

    out->task_count = got;
    if (tightest != UINT32_MAX) {
        out->tightest_stack_free = tightest;
        strlcpy(out->tightest_task, tightest_name, sizeof(out->tightest_task));
    }
    free(tasks);
#else
    out->cpu_valid = false;
    out->task_count = uxTaskGetNumberOfTasks();
#endif
}

static void telemetry_task(void *arg)
{
    while (true) {
        telemetry_t next;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        next = s_data;
        xSemaphoreGive(s_lock);

        float t;
        next.temp_valid = (s_temp && temperature_sensor_get_celsius(s_temp, &t) == ESP_OK);
        if (next.temp_valid) next.temp_c = t;

        sample_cpu(&next);
        next.min_free_heap = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_data = next;
        xSemaphoreGive(s_lock);

        vTaskDelay(pdMS_TO_TICKS(SAMPLE_MS));
    }
}

void telemetry_get(telemetry_t *out)
{
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_data;
    xSemaphoreGive(s_lock);
}

esp_err_t telemetry_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    memset(&s_data, 0, sizeof(s_data));

    // -10..80 C covers a clock on a wall by a wide margin; a narrower range
    // buys accuracy that does not matter here.
    temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    esp_err_t err = temperature_sensor_install(&tcfg, &s_temp);
    if (err == ESP_OK) err = temperature_sensor_enable(s_temp);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "temperature sensor unavailable: %s", esp_err_to_name(err));
        s_temp = nullptr;      // everything else still works
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) strlcpy(s_data.running_partition, running->label, sizeof(s_data.running_partition));
    esp_ota_img_states_t st;
    if (running && esp_ota_get_state_partition(running, &st) == ESP_OK) {
        s_data.pending_verify = (st == ESP_OTA_IMG_PENDING_VERIFY);
    }

    xTaskCreate(telemetry_task, "telemetry", 3072, nullptr, 1, nullptr);
    return ESP_OK;
}
