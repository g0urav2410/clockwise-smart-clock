#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Board health the ESP8266 could not report.
//
// Two of these are new capabilities of the chip rather than new code:
//
//   * **Die temperature.** The C3 has an on-die sensor. The ESP8266 has none,
//     which is why "the ESP felt warm" had to be established by touching it
//     instead of read off.
//   * **CPU load.** MANUAL.md states there is no real CPU-load figure on this
//     chip, and on the ESP8266 that was true -- one loop() with nothing to
//     measure it against, which is why loopHz stood in for it. Here there is a
//     scheduler with an idle task, so load is simply the share of runtime not
//     spent idle. loopHz stops being needed rather than being reimplemented.
//
// Requires CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS.

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float temp_c;             // die temperature
    bool  temp_valid;

    uint8_t cpu_pct;          // 0-100, share of wall time not in the idle task
    bool    cpu_valid;        // false until two samples exist to difference

    uint32_t min_free_heap;   // low-water mark since boot -- the honest worst case
    // The task closest to overflowing its stack, which is the number that
    // actually predicts a crash. Guessing stack sizes upward is the classic
    // first mistake when moving from one loop() to tasks.
    char     tightest_task[16];
    uint32_t tightest_stack_free;
    uint32_t task_count;

    char running_partition[16];   // which OTA slot booted
    bool pending_verify;          // true when a new image has not been marked valid yet
} telemetry_t;

// Starts the temperature sensor and the sampling task.
esp_err_t telemetry_init(void);

void telemetry_get(telemetry_t *out);

#ifdef __cplusplus
}
#endif
