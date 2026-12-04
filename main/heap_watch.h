#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Follows the free heap every 100 ms and logs, on the log's clock
 * (esp_log_timestamp(), the number in "W (69335887) ..."):
 * - "new low": a cycle opens when the free heap falls 32 KB below full (the
 *   highest level of the last 10 s). Each bottom at least 8 KB below the last
 *   one logged gets a line, written when the free heap stops falling.
 * - "back to full": the free heap is back within 8 KB of full; the cycle
 *   closes and the next fall starts a new one.
 * - "alloc failed": an allocation failed (size, task, free, largest block).
 * Also keeps the lowest free heap since boot and when it was reached.
 */
void heap_watch_start(void);

/* Lowest free heap since boot, bytes, and the log time it was seen, ms (within 100 ms). */
void heap_watch_get(uint32_t *min_free, uint32_t *at_ms);

typedef struct {
    uint32_t free;      /* free heap at the last 100 ms check, bytes */
    uint32_t min_free;  /* lowest free heap of that run, bytes */
    uint32_t min_at_ms; /* its log time in that run, ms */
} heap_watch_run_t;

/*
 * Values the previous run kept in LP RAM (they survive a crash, a watchdog
 * and a software restart, not a power loss). False when there are none.
 */
bool heap_watch_previous_run(heap_watch_run_t *run);
