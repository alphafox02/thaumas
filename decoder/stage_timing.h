/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef STAGE_TIMING_H
#define STAGE_TIMING_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct stage_sample {
    uint64_t calls, samples, cpu_ns;
};

struct stage_timing {
    struct stage_sample input, parse, record;
    uint64_t search_ns, event_ns, flush_ns, clock_pair_ns;
    uint64_t registers_ns, ddr_copy_ns, publish_ns;
};

struct stage_record_mark {
    uint64_t start, nested;
};

static inline uint64_t stage_clock_ns(clockid_t clock)
{
    struct timespec now;
    if (clock_gettime(clock, &now))
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static inline uint64_t thread_cpu_ns(void)
{
    return stage_clock_ns(CLOCK_THREAD_CPUTIME_ID);
}

static inline uint64_t stage_elapsed(uint64_t start, uint64_t end)
{
    return start && end >= start ? end - start : 0;
}

static inline uint64_t stage_cost(uint64_t elapsed, uint64_t clock_cost)
{
    return elapsed > clock_cost ? elapsed - clock_cost : 0;
}

static inline uint64_t stage_clock_floor(void)
{
    uint64_t shortest = UINT64_MAX;
    for (unsigned i = 0; i < 128; ++i) {
        uint64_t start = thread_cpu_ns();
        uint64_t elapsed = stage_elapsed(start, thread_cpu_ns());
        if (elapsed && elapsed < shortest)
            shortest = elapsed;
    }
    return shortest == UINT64_MAX ? 0 : shortest;
}

static inline bool stage_choose(struct stage_sample *stage)
{
    /* One sample per 128 calls with a moving phase to avoid aliasing chunk patterns. */
    uint64_t at = stage->calls++;
    if ((at + 73 * (at >> 7)) & 127u)
        return false;
    ++stage->samples;
    return true;
}

static inline uint64_t stage_estimate(uint64_t measured, const struct stage_sample *stage)
{
    return stage->samples ? (uint64_t)((double)measured * (double)stage->calls / (double)stage->samples) : 0;
}

static inline struct stage_record_mark stage_record_begin(struct stage_timing *timing)
{
    if (!timing || !stage_choose(&timing->record))
        return (struct stage_record_mark){0};
    return (struct stage_record_mark){.start = thread_cpu_ns(), .nested = timing->search_ns + timing->event_ns};
}

static inline void stage_record_end(struct stage_timing *timing, struct stage_record_mark mark)
{
    if (mark.start) {
        uint64_t elapsed = stage_cost(stage_elapsed(mark.start, thread_cpu_ns()), timing->clock_pair_ns);
        uint64_t nested = timing->search_ns + timing->event_ns - mark.nested;
        if (elapsed > nested)
            timing->record.cpu_ns += elapsed - nested;
    }
}

#endif
