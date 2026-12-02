/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef LADDER_HISTORY_H
#define LADDER_HISTORY_H

/*
 * Live search-ladder history for the exit summary, bounded for months of uptime: the latest
 * LADDER_LATENCY_WINDOW step-down delays (for the percentiles) and the latest LADDER_TIMELINE_SECONDS
 * seconds of the per-second level timeline. The counts and the maximum delay cover the whole run.
 */

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum {
    LADDER_LATENCY_WINDOW = 4096,
    LADDER_TIMELINE_SECONDS = 3600,
};

struct ladder_history {
    uint32_t latency_us[LADDER_LATENCY_WINDOW]; /* delay n is at n % LADDER_LATENCY_WINDOW */
    uint64_t latency_count;
    uint32_t latency_max_us;
    char timeline[LADDER_TIMELINE_SECONDS]; /* second t is at t % LADDER_TIMELINE_SECONDS */
    uint64_t timeline_seconds;
};

static inline void ladder_history_latency(struct ladder_history *h, uint64_t delay_ns)
{
    uint64_t delay_us = delay_ns / 1000;
    uint32_t delay = delay_us > UINT32_MAX ? UINT32_MAX : (uint32_t)delay_us;
    h->latency_us[h->latency_count++ % LADDER_LATENCY_WINDOW] = delay;
    if (delay > h->latency_max_us)
        h->latency_max_us = delay;
}

/* Record LEVEL for every whole second elapsed up to ELAPSED_NS since the ladder started. */
static inline void ladder_history_seconds(struct ladder_history *h, uint64_t elapsed_ns, int level)
{
    while (elapsed_ns >= (h->timeline_seconds + 1) * UINT64_C(1000000000))
        h->timeline[h->timeline_seconds++ % LADDER_TIMELINE_SECONDS] = (char)('0' + level);
}

static int ladder_history_compare(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* The two summary lines (with STEP_DOWNS), after the caller's "COMMAND: " prefix on each. Sorts the
 * latency window in place, so call it once, at exit. */
static inline void ladder_history_write(struct ladder_history *h, const char *command, uint64_t step_downs, FILE *out)
{
    uint64_t total = h->latency_count;
    size_t n = total < LADDER_LATENCY_WINDOW ? (size_t)total : LADDER_LATENCY_WINDOW;
    double p50 = 0, p99 = 0;
    if (n) {
        qsort(h->latency_us, n, sizeof *h->latency_us, ladder_history_compare);
        size_t median = (n - 1) / 2;
        p50 = h->latency_us[median] / 1000.0;
        p99 = h->latency_us[(size_t)((double)(n - 1) * 0.99)] / 1000.0;
    }
    uint64_t seconds = h->timeline_seconds;
    uint64_t first = seconds > LADDER_TIMELINE_SECONDS ? seconds - LADDER_TIMELINE_SECONDS : 0;
    fprintf(out,
            "%s: ladder_step_downs=%" PRIu64 " ladder_step_down_latency_samples=%" PRIu64
            " ladder_step_down_latency_ms_p50=%.1f ladder_step_down_latency_ms_p99=%.1f"
            " ladder_step_down_latency_ms_max=%.1f ladder_step_down_latency_window=%zu"
            " ladder_timeline_first_second=%" PRIu64 "\n",
            command, step_downs, total, p50, p99, h->latency_max_us / 1000.0, n, first);
    fprintf(out, "%s: ladder_timeline_per_second=", command);
    for (uint64_t t = first; t < seconds; ++t)
        fputc(h->timeline[t % LADDER_TIMELINE_SECONDS], out);
    fputc('\n', out);
}

#endif
