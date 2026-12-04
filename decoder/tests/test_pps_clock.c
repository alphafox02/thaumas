/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
/* Unit tests for pps_clock.c: the paths replay cannot reach with one fixed anchor. */
#include "pps_clock.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define NS 1000000000LL
#define T0 1796328543LL

static const double RATE = 12499990.4;

static uint64_t edge_index(uint64_t base, int k)
{
    return base + (uint64_t)(k * RATE + 0.5);
}

/* An anchor read OFFSET_MS after edge K, with the wall clock AHEAD_MS ahead of GPS. */
static struct pps_anchor anchor_at(uint64_t base, int k, int64_t second, double offset_ms, double ahead_ms)
{
    return (struct pps_anchor){.sample_index = edge_index(base, k) + (uint64_t)(offset_ms / 1000 * RATE),
                               .wall_ns = second * NS + (int64_t)((offset_ms + ahead_ms) * 1e6)};
}

static void feed(struct pps_clock *clock, uint64_t base, int first, int last, uint32_t count0, uint32_t epoch,
                 int64_t second0, double ahead_ms)
{
    for (int k = first; k <= last; ++k) {
        struct pps_anchor a = anchor_at(base, k, second0 + k, 300, ahead_ms);
        pps_clock_edge(clock, edge_index(base, k), count0 + (uint32_t)k, epoch, &a);
    }
}

static void test_locked_time_and_history(void)
{
    struct pps_clock clock;
    pps_clock_init(&clock);
    feed(&clock, 1000, 0, 39, 7, 1, T0, -44);
    assert(clock.stats.labelled == 40 && clock.count == PPS_HISTORY);
    assert(clock.stats.has_offset && clock.stats.offset_ms > -44.01 && clock.stats.offset_ms < -43.99);
    int64_t t = 0;
    /* Half a second after edge 30 */
    uint64_t index = edge_index(1000, 30) + (uint64_t)(RATE / 2);
    assert(pps_clock_time(&clock, index, 1, &t) == PPS_LOCKED);
    assert(t > (T0 + 30) * NS + NS / 2 - 100 && t < (T0 + 30) * NS + NS / 2 + 100);
    /* Before the oldest kept edge (24): 0.5 s back is still locked */
    index = edge_index(1000, 24) - (uint64_t)(RATE / 2);
    assert(pps_clock_time(&clock, index, 1, &t) == PPS_LOCKED);
    assert(t > (T0 + 23) * NS + NS / 2 - 100 && t < (T0 + 23) * NS + NS / 2 + 100);
    /* Wrong epoch, holdover, beyond holdover */
    assert(pps_clock_time(&clock, index, 2, &t) == PPS_UNANCHORED);
    assert(pps_clock_time(&clock, edge_index(1000, 45), 1, &t) == PPS_HOLDOVER);
    assert(pps_clock_time(&clock, edge_index(1000, 39 + 11), 1, &t) == PPS_UNANCHORED);
    assert(pps_clock_state(&clock, edge_index(1000, 40), 1) == PPS_LOCKED);
    assert(pps_clock_state(&clock, edge_index(1000, 44), 1) == PPS_HOLDOVER);
    assert(pps_clock_ppm(&clock) < -0.76 && pps_clock_ppm(&clock) > -0.78);
}

static void test_label_jump_and_unanchored_counting(void)
{
    struct pps_clock clock;
    pps_clock_init(&clock);
    feed(&clock, 0, 0, 3, 100, 1, T0, 10);
    /* No anchor: labelled by count */
    pps_clock_edge(&clock, edge_index(0, 4), 104, 1, NULL);
    assert(clock.stats.labelled == 5 && clock.edges[4].second == T0 + 4);
    /* The clock was stepped by a second: the anchor wins and the clock restarts */
    struct pps_anchor a = anchor_at(0, 5, T0 + 6, 300, 0);
    pps_clock_edge(&clock, edge_index(0, 5), 105, 1, &a);
    assert(clock.stats.label_jumps == 1 && clock.count == 1 && clock.edges[0].second == T0 + 6);
    int64_t t;
    assert(pps_clock_time(&clock, edge_index(0, 5), 1, &t) == PPS_UNANCHORED); /* one edge: no rate yet */
    /* Nothing to count from and no anchor: not labelled */
    struct pps_clock fresh;
    pps_clock_init(&fresh);
    pps_clock_edge(&fresh, 5, 1, 1, NULL);
    assert(fresh.stats.unlabelled == 1 && fresh.count == 0);
}

static void test_epoch_wrap_and_gaps(void)
{
    struct pps_clock clock;
    pps_clock_init(&clock);
    /* Edge count wraps through zero */
    feed(&clock, 0, 0, 5, UINT32_MAX - 2, 1, T0, 0);
    assert(clock.stats.labelled == 6 && clock.stats.rate_rejects == 0 && clock.edges[5].count == 2);
    /* A missed record (count +2, two seconds) is fine */
    struct pps_anchor a = anchor_at(0, 7, T0 + 7, 300, 0);
    pps_clock_edge(&clock, edge_index(0, 7), 4, 1, &a);
    assert(clock.stats.rate_rejects == 0 && clock.edges[clock.count - 1].second == T0 + 7);
    /* Same count again, or the index going back: restart */
    pps_clock_edge(&clock, edge_index(0, 8), 4, 1, NULL);
    assert(clock.stats.rate_rejects == 1 && clock.count == 0 && clock.stats.unlabelled == 1);
    assert(clock.stats.gaps == 0 && clock.stats.missed_edges == 0);
    /* Epoch change: restart, then relabel from the anchor (indices restart too) */
    feed(&clock, 0, 0, 2, 50, 1, T0, 0);
    feed(&clock, 0, 0, 2, 60, 2, T0 + 100, 0);
    assert(clock.stats.epoch_resets == 1 && clock.count == 3 && clock.edges[0].second == T0 + 100);
}

static void test_missed_pulses(void)
{
    struct pps_clock clock;
    pps_clock_init(&clock);
    feed(&clock, 0, 0, 4, 10, 1, T0, 0);
    /* 13 pulses never came: the next edge is 14 s on but its count only one more. Restart, counted
     * as a gap; the anchor relabels it and the clock locks again from the next edge. */
    struct pps_anchor a = anchor_at(0, 18, T0 + 18, 300, 0);
    pps_clock_edge(&clock, edge_index(0, 18), 15, 1, &a);
    assert(clock.stats.gaps == 1 && clock.stats.missed_edges == 13 && clock.stats.rate_rejects == 0);
    assert(clock.count == 1 && clock.edges[0].second == T0 + 18);
    a = anchor_at(0, 19, T0 + 19, 300, 0);
    pps_clock_edge(&clock, edge_index(0, 19), 16, 1, &a);
    int64_t t;
    assert(pps_clock_time(&clock, edge_index(0, 19) + 1000, 1, &t) == PPS_LOCKED);
    /* Not whole seconds: a rate reject, not a gap */
    pps_clock_edge(&clock, edge_index(0, 20) + (uint64_t)(RATE / 2), 17, 1, NULL);
    assert(clock.stats.gaps == 1 && clock.stats.rate_rejects == 1);
}

static void test_format(void)
{
    char text[40];
    pps_format_utc(T0 * NS + 5, text, sizeof text);
    assert(strcmp(text, "2026-12-03T20:09:03.000000005Z") == 0);
    pps_format_utc(-1, text, sizeof text);
    assert(strcmp(text, "1969-12-31T23:59:59.999999999Z") == 0);
    assert(strcmp(pps_quality_name(PPS_LOCKED), "pps_locked") == 0);
}

int main(void)
{
    test_locked_time_and_history();
    test_label_jump_and_unanchored_counting();
    test_epoch_wrap_and_gaps();
    test_missed_pulses();
    test_format();
    puts("test-pps-clock: ok");
    return 0;
}
