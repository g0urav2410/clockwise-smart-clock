#include "evlog.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static char s_lines[EVLOG_LINES][EVLOG_LINE_LEN];
static size_t s_count = 0;
static size_t s_head = 0;
static SemaphoreHandle_t s_lock;

esp_err_t evlog_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    return s_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

static void push(const char *line)
{
    // Dropping a line is strictly better than panicking on a NULL mutex, which
    // is exactly how the first hardware boot died. See main.cpp's ordering note.
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_lines[s_head], line, EVLOG_LINE_LEN);
    s_head = (s_head + 1) % EVLOG_LINES;
    if (s_count < EVLOG_LINES) s_count++;
    xSemaphoreGive(s_lock);
}

void evlog_add(const char *fmt, ...)
{
    char line[EVLOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    push(line);
}

void evlog_add_stamped(const char *fmt, ...)
{
    // Sized so "HH:MM " + body provably fits EVLOG_LINE_LEN, which is what
    // -Werror=format-truncation wants proved rather than argued.
    char body[EVLOG_LINE_LEN - 8];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(body, sizeof(body), fmt, ap);
    va_end(ap);

    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    if (tmv.tm_year + 1900 < 2020) { push(body); return; }   // no real time yet

    char line[EVLOG_LINE_LEN];
    char hhmm[8];
    strftime(hhmm, sizeof(hhmm), "%H:%M", &tmv);
    snprintf(line, sizeof(line), "%s %s", hhmm, body);
    push(line);
}

size_t evlog_get(char out[][EVLOG_LINE_LEN], size_t max)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_count < max ? s_count : max;
    size_t start = (s_head - s_count + EVLOG_LINES) % EVLOG_LINES;
    // Skip the oldest if the caller can't take them all -- the recent ones are
    // the ones being asked about.
    if (s_count > n) start = (start + (s_count - n)) % EVLOG_LINES;
    for (size_t i = 0; i < n; i++) {
        strlcpy(out[i], s_lines[(start + i) % EVLOG_LINES], EVLOG_LINE_LEN);
    }
    xSemaphoreGive(s_lock);
    return n;
}
