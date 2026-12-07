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

#define FAIL_KINDS     4     /* failure kinds (same size, same task) followed at once */
#define FAIL_REPORT_MS 10000 /* counts of a kind, and of "other": at most one line per 10 s */
#define FAIL_NEW_MAX   4     /* lines for new kinds per FAIL_REPORT_MS */
#define FAIL_FORGET_MS 60000 /* a kind with no failure for this long is new again */

#define HEAP_KEEP_MAGIC 0x48454150u /* "HEAP" */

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
static portMUX_TYPE s_window_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_min_free;
static uint32_t s_at_ms;

/* Failures of one kind since the last check. Filled by the failed-alloc hook. */
typedef struct {
    uint32_t count;
    uint32_t size;
    uint32_t free;
    uint32_t largest;
    uint32_t at_ms;
    char task[configMAX_TASK_NAME_LEN];
} heap_fail_t;

static heap_fail_t s_fail[FAIL_KINDS];
static uint32_t s_fail_other; /* failures that found no free slot */

/* A kind already logged: more of it is only counted. heap_watch_task only. */
typedef struct {
    bool used;
    uint32_t size;
    char task[configMAX_TASK_NAME_LEN];
    uint32_t pending; /* failures not written yet */
    uint32_t seen_ms;
    uint32_t line_ms;
} heap_fail_kind_t;

typedef struct {
    heap_fail_kind_t kind[FAIL_KINDS];
    uint32_t other;
    uint32_t window_ms;
    int new_lines;
} heap_fail_log_t;

static heap_fail_log_t s_fail_log;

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

static int find_fail(size_t size, const char *task)
{
    for (int i = 0; i < FAIL_KINDS; i++) {
        if (s_fail[i].count && s_fail[i].size == size && strncmp(s_fail[i].task, task, sizeof(s_fail[i].task)) == 0) {
            return i;
        }
    }
    return -1;
}

static int find_free_fail(void)
{
    for (int i = 0; i < FAIL_KINDS; i++) {
        if (s_fail[i].count == 0) {
            return i;
        }
    }
    return -1;
}

/* Counts a failure of a kind already recorded, or one with no slot left. False: a new kind. */
static bool count_known_fail(size_t size, const char *task)
{
    bool counted = true;
    portENTER_CRITICAL_SAFE(&s_mux);
    const int i = find_fail(size, task);
    if (i >= 0) {
        s_fail[i].count++;
    } else if (find_free_fail() < 0) {
        s_fail_other++;
    } else {
        counted = false;
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
    return counted;
}

/*
 * Runs in the task whose allocation failed, which may have a small stack:
 * only record, heap_watch_task writes the lines. The largest-block query
 * walks the heap with interrupts masked, so it runs once per new kind and
 * check, not for every failure.
 */
static void alloc_failed(size_t size, uint32_t caps, const char *function_name)
{
    (void)function_name; /* the heap_caps function, not the caller */
    const char *task = xPortInIsrContext() ? "isr" : pcTaskGetName(NULL);
    if (count_known_fail(size, task)) {
        return;
    }
    const uint32_t free_now = heap_caps_get_free_size(caps);
    const uint32_t largest = heap_caps_get_largest_free_block(caps);

    portENTER_CRITICAL_SAFE(&s_mux);
    int i = find_fail(size, task);
    if (i >= 0) {
        s_fail[i].count++;
    } else if ((i = find_free_fail()) >= 0) {
        s_fail[i].count = 1;
        s_fail[i].size = size;
        s_fail[i].free = free_now;
        s_fail[i].largest = largest;
        s_fail[i].at_ms = esp_log_timestamp();
        strlcpy(s_fail[i].task, task, sizeof(s_fail[i].task));
    } else {
        s_fail_other++;
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
}

static heap_fail_kind_t *find_kind(heap_fail_log_t *g, const heap_fail_t *f)
{
    for (int i = 0; i < FAIL_KINDS; i++) {
        heap_fail_kind_t *k = &g->kind[i];
        if (k->used && k->size == f->size && strncmp(k->task, f->task, sizeof(k->task)) == 0) {
            return k;
        }
    }
    return NULL;
}

static void flush_kind(heap_fail_kind_t *k, uint32_t now_ms)
{
    if (k->pending) {
        ESP_LOGE(TAG, "alloc failed x%lu more: %lu bytes in task %s", (unsigned long)k->pending,
                 (unsigned long)k->size, k->task);
        k->pending = 0;
    }
    k->line_ms = now_ms;
}

/* A free slot, else the kind quiet longest (its count is written first). */
static heap_fail_kind_t *take_kind_slot(heap_fail_log_t *g, uint32_t now_ms)
{
    heap_fail_kind_t *oldest = &g->kind[0];
    for (int i = 0; i < FAIL_KINDS; i++) {
        if (!g->kind[i].used) {
            return &g->kind[i];
        }
        if (now_ms - g->kind[i].seen_ms > now_ms - oldest->seen_ms) {
            oldest = &g->kind[i];
        }
    }
    flush_kind(oldest, now_ms);
    return oldest;
}

static void log_new_kind(heap_fail_log_t *g, const heap_fail_t *f, uint32_t now_ms)
{
    if (g->new_lines >= FAIL_NEW_MAX) {
        g->other += f->count;
        return;
    }
    ESP_LOGE(TAG, "alloc failed at %lu: %lu bytes in task %s, free %lu, largest block %lu",
             (unsigned long)f->at_ms, (unsigned long)f->size, f->task, (unsigned long)f->free,
             (unsigned long)f->largest);
    g->new_lines++;
    heap_fail_kind_t *k = take_kind_slot(g, now_ms);
    k->used = true;
    k->size = f->size;
    strlcpy(k->task, f->task, sizeof(k->task));
    k->pending = f->count - 1;
    k->seen_ms = now_ms;
    k->line_ms = now_ms;
}

static void report_kinds(heap_fail_log_t *g, uint32_t now_ms)
{
    for (int i = 0; i < FAIL_KINDS; i++) {
        heap_fail_kind_t *k = &g->kind[i];
        if (k->used && k->pending && now_ms - k->line_ms >= FAIL_REPORT_MS) {
            flush_kind(k, now_ms);
        }
        if (k->used && !k->pending && now_ms - k->seen_ms >= FAIL_FORGET_MS) {
            k->used = false;
        }
    }
    if (now_ms - g->window_ms < FAIL_REPORT_MS) {
        return;
    }
    if (g->other) {
        ESP_LOGE(TAG, "alloc failed x%lu of other kinds (not shown)", (unsigned long)g->other);
        g->other = 0;
    }
    g->new_lines = 0;
    g->window_ms = now_ms;
}

/*
 * First failure of a kind (same size, same task): a line at once. More of
 * that kind: counted, one line per FAIL_REPORT_MS. At most FAIL_NEW_MAX new
 * kinds per FAIL_REPORT_MS; the rest are counted as "other kinds".
 */
static void log_alloc_failures(uint32_t now_ms)
{
    heap_fail_t f[FAIL_KINDS];
    uint32_t other;
    portENTER_CRITICAL(&s_mux);
    memcpy(f, s_fail, sizeof(f));
    other = s_fail_other;
    memset(s_fail, 0, sizeof(s_fail));
    s_fail_other = 0;
    portEXIT_CRITICAL(&s_mux);

    heap_fail_log_t *g = &s_fail_log;
    g->other += other;
    for (int i = 0; i < FAIL_KINDS; i++) {
        if (f[i].count == 0) {
            continue;
        }
        heap_fail_kind_t *k = find_kind(g, &f[i]);
        if (k) {
            k->pending += f[i].count;
            k->seen_ms = now_ms;
        } else {
            log_new_kind(g, &f[i], now_ms);
        }
    }
    report_kinds(g, now_ms);
}

/*
 * Lowest free heap since the previous call, then starts again from the free
 * heap now. ESP-IDF keeps the lowest value since boot aside while this is used.
 */
static uint32_t take_window_low(void)
{
    /* One critical section: a dip between the read and the reset would be lost. */
    portENTER_CRITICAL(&s_window_mux);
    const uint32_t low = esp_get_minimum_free_heap_size();
    heap_caps_monitor_local_minimum_free_size_start();
    portEXIT_CRITICAL(&s_window_mux);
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
        c->has_logged = true; /* the open line is the first low logged */
        c->logged = low;
        c->has_bottom = false;
        /* At once: a fall cut short by a crash still leaves a line. */
        ESP_LOGW(TAG, "cycle open at %lu: %lu free (-%lu from full)", (unsigned long)now_ms, (unsigned long)low,
                 (unsigned long)(c->full - low));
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
        log_alloc_failures(now_ms);
        keep_values(free_now);
    }
}

void heap_watch_start(void)
{
    load_previous_run();
    s_min_free = esp_get_minimum_free_heap_size();
    s_at_ms = esp_log_timestamp();
    s_fail_log.window_ms = s_at_ms;
    keep_values(esp_get_free_heap_size());
    heap_caps_register_failed_alloc_callback(alloc_failed);
}

void heap_watch_run(void)
{
    /* Lows of the start-up since heap_watch_start(), stamped now. */
    record_low(esp_get_minimum_free_heap_size(), esp_log_timestamp());
    heap_caps_monitor_local_minimum_free_size_start();
    if (xTaskCreate(heap_watch_task, "heap_watch", 3072, NULL, 1, NULL) != pdPASS) {
        ESP_LOGE(TAG, "heap_watch task not created: minFreeHeap stays at %lu", (unsigned long)s_min_free);
    }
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
