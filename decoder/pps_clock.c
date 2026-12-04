/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _POSIX_C_SOURCE 200809L

#include "pps_clock.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define NS_PER_SECOND 1000000000LL

void pps_clock_init(struct pps_clock *clock)
{
    memset(clock, 0, sizeof *clock);
}

static void restart(struct pps_clock *clock)
{
    clock->count = 0;
    clock->rate = 0;
}

/* An edge COUNT steps after PREV must be COUNT nominal seconds later, within the tolerance. */
static bool whole_seconds(uint64_t ticks, uint32_t seconds)
{
    double expected = seconds * PPS_NOMINAL_RATE;
    return fabs((double)ticks - expected) <= expected * PPS_RATE_TOLERANCE_PPM * 1e-6 + PPS_JITTER_TICKS;
}

static bool interval_ok(const struct pps_edge *prev, uint64_t index, uint32_t count)
{
    uint32_t steps = count - prev->count;
    if (!steps || steps > 3600 || index <= prev->index)
        return false;
    return whole_seconds(index - prev->index, steps);
}

/* Pulses that never came: the edge is a whole number of seconds after PREV, more than its count
 * says (the FPGA counts only edges it saw). Returns how many are missing, or 0. */
static uint32_t missed_edges(const struct pps_edge *prev, uint64_t index, uint32_t count)
{
    uint32_t steps = count - prev->count;
    if (!steps || steps > 3600 || index <= prev->index)
        return 0;
    double seconds = (double)(index - prev->index) / PPS_NOMINAL_RATE;
    if (seconds > 3600.5)
        return 0;
    uint32_t whole = (uint32_t)llround(seconds);
    return whole > steps && whole_seconds(index - prev->index, whole) ? whole - steps : 0;
}

/* The UTC second ANCHOR names for the edge at INDEX, if it is within the guard of a whole second. */
static bool anchor_second(struct pps_clock *clock, uint64_t index, const struct pps_anchor *anchor, int64_t *second)
{
    double rate = clock->count >= 2 ? clock->rate : PPS_NOMINAL_RATE;
    double ticks = anchor->sample_index >= index ? (double)(anchor->sample_index - index)
                                                 : -(double)(index - anchor->sample_index);
    int64_t edge_ns = anchor->wall_ns - llround(ticks * (1e9 / rate));
    int64_t nearest = (edge_ns + NS_PER_SECOND / 2) / NS_PER_SECOND;
    int64_t offset = edge_ns - nearest * NS_PER_SECOND;
    if (offset > PPS_LABEL_GUARD_NS || offset < -PPS_LABEL_GUARD_NS)
        return false;
    *second = nearest;
    clock->stats.offset_ms = (double)offset / 1e6;
    clock->stats.has_offset = true;
    return true;
}

void pps_clock_edge(struct pps_clock *clock, uint64_t index, uint32_t count, uint32_t epoch,
                    const struct pps_anchor *anchor)
{
    struct pps_stats *stats = &clock->stats;
    ++stats->edges;
    if (!clock->has_epoch || epoch != clock->epoch) {
        if (clock->has_epoch && clock->count)
            ++stats->epoch_resets;
        restart(clock);
        clock->epoch = epoch;
        clock->has_epoch = true;
    }
    const struct pps_edge *last = clock->count ? &clock->edges[clock->count - 1] : NULL;
    if (last && !interval_ok(last, index, count)) {
        uint32_t missed = missed_edges(last, index, count);
        if (missed) {
            ++stats->gaps;
            stats->missed_edges += missed;
        } else {
            ++stats->rate_rejects;
        }
        restart(clock);
        last = NULL;
    }
    int64_t second = 0;
    bool anchored = false;
    if (anchor) {
        anchored = anchor_second(clock, index, anchor, &second);
        stats->ambiguous += !anchored;
    }
    if (last) {
        int64_t counted = last->second + (uint32_t)(count - last->count);
        if (anchored && second != counted) {
            ++stats->label_jumps;
            restart(clock);
        } else {
            second = counted;
            anchored = true;
        }
    }
    if (!anchored) {
        ++stats->unlabelled;
        return;
    }
    if (clock->count == PPS_HISTORY) {
        memmove(clock->edges, clock->edges + 1, (PPS_HISTORY - 1) * sizeof clock->edges[0]);
        --clock->count;
    }
    clock->edges[clock->count++] = (struct pps_edge){.index = index, .count = count, .second = second};
    ++stats->labelled;
    if (clock->count >= 2) {
        const struct pps_edge *oldest = &clock->edges[0], *newest = &clock->edges[clock->count - 1];
        clock->rate = (double)(newest->index - oldest->index) / (double)(uint32_t)(newest->count - oldest->count);
    }
}

static enum pps_quality quality_at(const struct pps_clock *clock, uint64_t index, uint32_t epoch,
                                   const struct pps_edge **edge, double *seconds)
{
    if (clock->count < 2 || !clock->has_epoch || epoch != clock->epoch)
        return PPS_UNANCHORED;
    /* The newest edge at or before INDEX; for a time before the oldest edge, the oldest. */
    const struct pps_edge *e = &clock->edges[0];
    for (unsigned i = clock->count; i-- > 0;) {
        if (clock->edges[i].index <= index) {
            e = &clock->edges[i];
            break;
        }
    }
    *edge = e;
    *seconds = (double)(int64_t)(index - e->index) / clock->rate;
    double age = fabs(*seconds);
    return age <= PPS_LOCKED_SECONDS ? PPS_LOCKED : age <= PPS_HOLDOVER_SECONDS ? PPS_HOLDOVER : PPS_UNANCHORED;
}

enum pps_quality pps_clock_time(const struct pps_clock *clock, uint64_t index, uint32_t epoch, int64_t *utc_ns)
{
    const struct pps_edge *edge;
    double seconds;
    enum pps_quality quality = quality_at(clock, index, epoch, &edge, &seconds);
    if (quality != PPS_UNANCHORED)
        *utc_ns = edge->second * NS_PER_SECOND + llround(seconds * 1e9);
    return quality;
}

enum pps_quality pps_clock_stamp(struct pps_clock *clock, uint64_t index, uint32_t epoch, int64_t *utc_ns)
{
    enum pps_quality quality = pps_clock_time(clock, index, epoch, utc_ns);
    ++clock->stats.stamped[quality];
    return quality;
}

enum pps_quality pps_clock_state(const struct pps_clock *clock, uint64_t index, uint32_t epoch)
{
    if (!clock->count)
        return PPS_UNANCHORED;
    const struct pps_edge *newest = &clock->edges[clock->count - 1];
    return pps_clock_time(clock, index > newest->index ? index : newest->index, epoch, &(int64_t){0});
}

double pps_clock_ppm(const struct pps_clock *clock)
{
    return clock->count >= 2 ? (clock->rate / PPS_NOMINAL_RATE - 1) * 1e6 : 0;
}

const char *pps_quality_name(enum pps_quality quality)
{
    switch (quality) {
    case PPS_LOCKED:
        return "pps_locked";
    case PPS_HOLDOVER:
        return "holdover";
    case PPS_UNANCHORED:
    default:
        return "unanchored";
    }
}

void pps_format_utc(int64_t utc_ns, char *out, unsigned size)
{
    time_t second = (time_t)(utc_ns / NS_PER_SECOND);
    long fraction = (long)(utc_ns % NS_PER_SECOND);
    if (fraction < 0) {
        fraction += NS_PER_SECOND;
        --second;
    }
    struct tm tm;
    if (!gmtime_r(&second, &tm)) {
        snprintf(out, size, "invalid");
        return;
    }
    snprintf(out, size, "%04d-%02d-%02dT%02d:%02d:%02d.%09ldZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, fraction);
}
