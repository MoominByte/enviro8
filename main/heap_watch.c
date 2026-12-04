#include "heap_watch.h"

#include <stdbool.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define HEAP_WATCH_PERIOD_MS 100
#define HEAP_FULL_SAMPLES    100         /* full = highest free heap of the last 10 s */
#define HEAP_CYCLE_BYTES     (32 * 1024) /* this far below full opens a cycle */
#define HEAP_STEP_BYTES      (8 * 1024)  /* a new low must be this far below the last one logged */
#define HEAP_BACK_BYTES      (8 * 1024)  /* back within this of full closes the cycle */

#define HEAP_KEEP_MAGIC      0x48454150u /* "HEAP" */

static const char *TAG = "heap";

/* In LP RAM, not zeroed at boot: the previous run's last values survive a crash. */
typedef struct {
    uint32_t magic;
    uint32_t free;
    uint32_t min_free;
    uint32_t min_at_ms;
    uint32_t check;
} heap_keep_t;

static RTC_NOINIT_ATTR heap_keep_t s_keep;
static heap_watch_run_t s_prev_run;
static bool s_has_prev_run;

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_min_free;
static uint32_t s_at_ms;

typedef struct {
    uint32_t count; /* failures since the last line */
    uint32_t size;
    uint32_t free;
    uint32_t largest;
    uint32_t at_ms;
    char task[configMAX_TASK_NAME_LEN];
} heap_alloc_fail_t;

static heap_alloc_fail_t s_fail;

typedef struct {
    uint32_t level[HEAP_FULL_SAMPLES];
    int next;
    int used;
    bool open;
    uint32_t full; /* frozen while the cycle is open */
    uint32_t lowest;
    uint32_t start_ms;
    bool has_bottom; /* a new low waits for the memory to stop falling */
    uint32_t bottom;
    uint32_t bottom_ms;
    bool has_logged;
    uint32_t logged; /* last new low logged in this cycle */
} heap_cycle_t;

static heap_cycle_t s_cycle;

/*
 * Runs in the task whose allocation failed, which may have a small stack:
 * only record, heap_watch_task writes the line.
 */
static void alloc_failed(size_t size, uint32_t caps, const char *function_name)
{
    (void)function_name; /* the heap_caps function, not the caller */
    const uint32_t free_now = heap_caps_get_free_size(caps);
    const uint32_t largest = heap_caps_get_largest_free_block(caps);
    const char *task = xPortInIsrContext() ? "isr" : pcTaskGetName(NULL);

    portENTER_CRITICAL_SAFE(&s_mux);
    if (s_fail.count == 0) {
        s_fail.size = size;
        s_fail.free = free_now;
        s_fail.largest = largest;
        s_fail.at_ms = esp_log_timestamp();
        strlcpy(s_fail.task, task, sizeof(s_fail.task));
    }
    s_fail.count++;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

static void log_alloc_failures(void)
{
    heap_alloc_fail_t f;
    portENTER_CRITICAL(&s_mux);
    f = s_fail;
    s_fail.count = 0;
    portEXIT_CRITICAL(&s_mux);
    if (f.count == 0) {
        return;
    }
    ESP_LOGE(TAG, "alloc failed at %lu: %lu bytes in task %s, free %lu, largest block %lu (%lu failures)",
             (unsigned long)f.at_ms, (unsigned long)f.size, f.task, (unsigned long)f.free,
             (unsigned long)f.largest, (unsigned long)f.count);
}

/*
 * Lowest free heap since the previous call, then starts again from the free
 * heap now. ESP-IDF keeps the lowest value since boot aside while this is used.
 */
static uint32_t take_window_low(void)
{
    const uint32_t low = esp_get_minimum_free_heap_size();
    heap_caps_monitor_local_minimum_free_size_start();
    return low;
}

static void record_low(uint32_t low, uint32_t now_ms)
{
    if (low >= s_min_free) {
        return;
    }
    portENTER_CRITICAL(&s_mux);
    s_min_free = low;
    s_at_ms = now_ms;
    portEXIT_CRITICAL(&s_mux);
}

static uint32_t push_level(heap_cycle_t *c, uint32_t free_now)
{
    c->level[c->next] = free_now;
    c->next = (c->next + 1) % HEAP_FULL_SAMPLES;
    if (c->used < HEAP_FULL_SAMPLES) {
        c->used++;
    }
    uint32_t full = 0;
    for (int i = 0; i < c->used; i++) {
        full = c->level[i] > full ? c->level[i] : full;
    }
    return full;
}

static void log_bottom(heap_cycle_t *c)
{
    ESP_LOGW(TAG, "new low at %lu: %lu free (-%lu from full)", (unsigned long)c->bottom_ms,
             (unsigned long)c->bottom, (unsigned long)(c->full - c->bottom));
    c->has_logged = true;
    c->logged = c->bottom;
    c->has_bottom = false;
}

static void follow_bottom(heap_cycle_t *c, uint32_t low, uint32_t now_ms)
{
    if (c->has_bottom) {
        if (low < c->bottom) {
            c->bottom = low;
            c->bottom_ms = now_ms;
        } else {
            log_bottom(c); /* stopped falling: that was the bottom */
        }
    } else if (!c->has_logged || low + HEAP_STEP_BYTES <= c->logged) {
        c->has_bottom = true;
        c->bottom = low;
        c->bottom_ms = now_ms;
    }
}

static void follow_cycle(heap_cycle_t *c, uint32_t low, uint32_t free_now, uint32_t now_ms)
{
    if (!c->open) {
        c->full = push_level(c, free_now);
        if (c->full < low + HEAP_CYCLE_BYTES) {
            return;
        }
        c->open = true;
        c->lowest = low;
        c->start_ms = now_ms;
        c->has_logged = false;
        c->has_bottom = false;
    }
    if (low < c->lowest) {
        c->lowest = low;
    }
    follow_bottom(c, low, now_ms);
    if (free_now + HEAP_BACK_BYTES >= c->full) {
        if (c->has_bottom) {
            log_bottom(c);
        }
        ESP_LOGW(TAG, "back to full after %lu ms, lowest %lu, now %lu", (unsigned long)(now_ms - c->start_ms),
                 (unsigned long)c->lowest, (unsigned long)free_now);
        c->open = false;
        c->used = 0;
        c->next = 0;
        c->full = push_level(c, free_now);
    }
}

static uint32_t keep_check(const heap_keep_t *k)
{
    return k->magic ^ k->free ^ k->min_free ^ k->min_at_ms ^ 0xA5A5A5A5u;
}

static void keep_values(uint32_t free_now)
{
    s_keep.magic = HEAP_KEEP_MAGIC;
    s_keep.free = free_now;
    s_keep.min_free = s_min_free;
    s_keep.min_at_ms = s_at_ms;
    s_keep.check = keep_check(&s_keep);
}

/* After a power-on LP RAM holds noise; otherwise the check word covers the rest. */
static void load_previous_run(void)
{
    s_has_prev_run = esp_reset_reason() != ESP_RST_POWERON && s_keep.magic == HEAP_KEEP_MAGIC
                     && s_keep.check == keep_check(&s_keep);
    if (s_has_prev_run) {
        s_prev_run.free = s_keep.free;
        s_prev_run.min_free = s_keep.min_free;
        s_prev_run.min_at_ms = s_keep.min_at_ms;
    }
}

static void heap_watch_task(void *arg)
{
    (void)arg;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(HEAP_WATCH_PERIOD_MS));
        /* A dip shorter than the period still lowers the window's low point. */
        const uint32_t low = take_window_low();
        const uint32_t free_now = esp_get_free_heap_size();
        const uint32_t now_ms = esp_log_timestamp();
        record_low(low, now_ms);
        follow_cycle(&s_cycle, low, free_now, now_ms);
        log_alloc_failures();
        keep_values(free_now);
    }
}

void heap_watch_start(void)
{
    load_previous_run();
    s_min_free = esp_get_minimum_free_heap_size();
    s_at_ms = esp_log_timestamp();
    keep_values(esp_get_free_heap_size());
    heap_caps_register_failed_alloc_callback(alloc_failed);
    heap_caps_monitor_local_minimum_free_size_start();
    xTaskCreate(heap_watch_task, "heap_watch", 3072, NULL, 1, NULL);
}

void heap_watch_get(uint32_t *min_free, uint32_t *at_ms)
{
    portENTER_CRITICAL(&s_mux);
    *min_free = s_min_free;
    *at_ms = s_at_ms;
    portEXIT_CRITICAL(&s_mux);
}

bool heap_watch_previous_run(heap_watch_run_t *run)
{
    if (s_has_prev_run) {
        *run = s_prev_run;
    }
    return s_has_prev_run;
}
