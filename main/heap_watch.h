#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * Follows the free heap every 100 ms and logs, on the log's clock
 * (esp_log_timestamp(), the number in "W (69335887) ..."):
 * - "cycle open": the free heap fell 32 KB below full (the highest level of
 *   the last 10 s). Logged at once.
 * - "new low": in a cycle, each bottom at least 8 KB below the last one
 *   logged, written when the free heap stops falling.
 * - "back to full": the free heap is back within 8 KB of full; the cycle
 *   closes and the next fall starts a new one. A lasting drop of more than
 *   8 KB keeps the cycle open.
 * - "alloc failed": the first failure of a kind (same size, same task) with
 *   free heap and largest block; more of that kind are counted, one line per
 *   10 s; at most 4 new kinds per 10 s, the rest counted as other kinds.
 * Also keeps the lowest free heap since boot and when it was reached.
 */

/*
 * Call right after log_buffer_init(): reads the previous run's values, keeps
 * this run's, and records failed allocations from then on.
 */
void heap_watch_start(void);

/*
 * Call last in app_main: starts the 100 ms checks. Later than
 * heap_watch_start() so the memory the start-up keeps for good (Wi-Fi) is
 * part of "full" and does not open a cycle.
 */
void heap_watch_run(void);

/* Lowest free heap since boot, bytes, and the log time it was seen, ms (within 100 ms). */
void heap_watch_get(uint32_t *min_free, uint32_t *at_ms);

typedef struct {
    uint32_t free;      /* free heap at the last 100 ms check, bytes */
    uint32_t min_free;  /* lowest free heap of that run, bytes */
    uint32_t min_at_ms; /* its log time in that run, ms */
} heap_watch_run_t;

/*
 * Values the previous run kept in LP RAM: kept through every restart except
 * a power-on (crash, watchdog, software restart, brownout, ...). False when
 * there are none.
 */
bool heap_watch_previous_run(heap_watch_run_t *run);
