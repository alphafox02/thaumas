/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
/* Unit tests for ira_feed.c: the ring-alert feed's hold, corroboration and thinning rule on synthetic
 * decodes, and the datagram format. */
#include "ira_feed.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TICKS 12500000.0
#define X0    (-1158) /* a synthetic footprint: (X0, 637, -888) in 4 km units */

struct sink {
    struct ira_feed_decode sent[600];
    unsigned count;
};

static void collect(void *context, const struct ira_feed_decode *decode)
{
    struct sink *sink = context;
    assert(sink->count < sizeof sink->sent / sizeof sink->sent[0]);
    sink->sent[sink->count++] = *decode;
}

static struct ira_feed_decode at(double seconds, unsigned sat, unsigned beam, int x, unsigned corrected)
{
    return (struct ira_feed_decode){.sat = sat,
                                    .beam = beam,
                                    .sb = 18,
                                    .corrected = corrected,
                                    .x = x,
                                    .y = 637,
                                    .z = -888,
                                    .freq_hz = 1626270000,
                                    .utc_ns = 1796616707000000000LL + (int64_t)(seconds * 1e9),
                                    .sync_index = 1000000000ULL + (uint64_t)(seconds * TICKS),
                                    .epoch = 3};
}

static struct ira_gate *gate_with(struct sink *sink, double interval)
{
    struct ira_gate *gate = malloc(sizeof *gate);
    assert(gate);
    memset(sink, 0, sizeof *sink);
    ira_gate_init(gate, interval, collect, sink);
    return gate;
}

static void test_clean_decode_is_sent_at_once(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode d = at(0, 9, 10, X0, 0);
    ira_gate_decode(gate, &d);
    assert(sink.count == 1 && sink.sent[0].sat == 9 && sink.sent[0].utc_ns == d.utc_ns);
    assert(gate->counts.held == 0 && gate->held_count == 0);
    free(gate);
}

/* Move time to SECONDS (no decode), as a burst in the band does. */
static void pass(struct ira_gate *gate, double seconds)
{
    struct ira_feed_decode now = at(seconds, 0, 0, 0, 0);
    ira_gate_advance(gate, now.sync_index, now.epoch);
}

static void test_held_then_confirmed_late_with_its_own_time(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode held = at(0, 9, 10, X0, 2), later = at(4, 9, 10, X0 + 11, 0); /* 2*4+3 = 11 */
    ira_gate_decode(gate, &held);
    assert(sink.count == 0 && gate->counts.held == 1 && gate->held_count == 1);
    ira_gate_decode(gate, &later);
    assert(sink.count == 1 && sink.sent[0].utc_ns == later.utc_ns); /* a nearer decode could still come */
    pass(gate, 4.0);
    assert(sink.count == 1 && gate->held_count == 1); /* 4 s after: as near as LATER, not past it */
    pass(gate, 4.01);
    assert(sink.count == 2 && sink.sent[1].utc_ns == held.utc_ns && sink.sent[1].corrected == 2);
    assert(gate->counts.confirmed == 1 && gate->counts.unconfirmed_dropped == 0 && gate->held_count == 0);
    free(gate);
}

static void test_confirmed_by_an_earlier_decode(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode clean = at(0, 9, 10, X0, 0), corrected = at(3, 9, 10, X0 - 9, 1); /* 2*3+3 = 9 */
    ira_gate_decode(gate, &clean);
    ira_gate_decode(gate, &corrected);
    assert(sink.count == 1 && gate->held_count == 1);
    pass(gate, 6.01); /* past the nearest candidate, 3 s away: nothing nearer can come */
    assert(sink.count == 2 && sink.sent[1].corrected == 1);
    assert(gate->counts.held == 1 && gate->counts.confirmed == 1 && gate->held_count == 0);
    free(gate);
}

static void test_two_corrected_decodes_confirm_each_other(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode a = at(0, 9, 10, X0, 1), b = at(1, 9, 10, X0 + 2, 2);
    ira_gate_decode(gate, &a);
    ira_gate_decode(gate, &b);
    pass(gate, 2.01);
    assert(sink.count == 2 && sink.sent[0].utc_ns == a.utc_ns && sink.sent[1].utc_ns == b.utc_ns);
    assert(gate->counts.held == 2 && gate->counts.confirmed == 2);
    free(gate);
}

static void test_not_corroborating(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode held = at(0, 9, 10, X0, 1);
    ira_gate_decode(gate, &held);
    struct ira_feed_decode beam = at(1, 9, 11, X0, 0);        /* another beam */
    struct ira_feed_decode sat = at(1, 10, 10, X0, 0);        /* another satellite */
    struct ira_feed_decode type = at(1, 9, 10, X0, 0);        /* the satellite's position, not a footprint */
    struct ira_feed_decode far = at(2, 9, 10, X0 + 8, 0);     /* 8 > 2*2+3: contradicts */
    struct ira_feed_decode late = at(10.5, 9, 10, X0 + 1, 0); /* more than 10 s later: no candidate */
    type.satellite = true;
    ira_gate_decode(gate, &beam);
    ira_gate_decode(gate, &sat);
    ira_gate_decode(gate, &type);
    assert(sink.count == 3 && gate->held_count == 1);
    ira_gate_decode(gate, &far);
    ira_gate_decode(gate, &late);
    assert(sink.count == 5 && gate->held_count == 0 && gate->counts.contradicted == 1);
    assert(gate->counts.confirmed == 0 && gate->counts.unconfirmed_dropped == 0);
    /* With no candidate, an epoch change drops it: the sample index restarted. */
    struct ira_feed_decode alone = at(11, 11, 10, X0, 1), epoch = at(11.5, 9, 10, X0, 0);
    epoch.epoch = 4;
    ira_gate_decode(gate, &alone);
    ira_gate_decode(gate, &epoch);
    assert(sink.count == 6 && gate->held_count == 0 && gate->counts.unconfirmed_dropped == 1);
    assert(gate->counts.held == 2 && gate->counts.confirmed == 0);
    free(gate);
}

/* Satellite S's track, 1.5 units a second along x, and decodes of it (satellite positions). */
static struct ira_feed_decode on_track(double seconds, double offset, unsigned corrected)
{
    struct ira_feed_decode d = at(seconds, 30, 7, (int)lround(1700 + 1.5 * seconds + offset), corrected);
    d.satellite = true;
    return d;
}

/* The live case: a decode with a fixed error (6 units, [0,2,2]) lies within 2|dt|+3 of a decode 3.9 s
 * away but not of one 0.1 s away, on the true track. The nearer decides: dropped, wherever the two
 * candidates are, before or after it; the same decode on the track is sent. */
static void test_fixed_offset_near_contradiction_wins(void)
{
    struct sink sink;
    const struct {
        double near_s, far_s, offset;
        bool sent;
    } cases[] = {
        {-0.1, 3.9, 6, false},  /* contradicted before, confirmed after (the live order) */
        {0.1, -3.9, 6, false},  /* confirmed before, contradicted after: no early send */
        {0.1, 3.9, 6, false},   /* both after */
        {-0.1, -3.9, 6, false}, /* both before */
        {-0.1, 3.9, 0, true},   /* on the track: confirmed by both */
    };
    for (unsigned k = 0; k < sizeof cases / sizeof cases[0]; ++k) {
        struct ira_gate *gate = gate_with(&sink, 0);
        double times[3] = {cases[k].near_s, cases[k].far_s, 0};
        /* the three in time order (decodes arrive in sample order) */
        for (int a = 0; a < 3; ++a)
            for (int b = a + 1; b < 3; ++b)
                if (times[b] < times[a]) {
                    double t = times[a];
                    times[a] = times[b];
                    times[b] = t;
                }
        for (int i = 0; i < 3; ++i) {
            struct ira_feed_decode d = times[i] == 0 ? on_track(10, cases[k].offset, 4) : on_track(10 + times[i], 0, 0);
            ira_gate_decode(gate, &d);
        }
        pass(gate, 20);
        assert(gate->held_count == 0 && gate->counts.held == 1);
        assert(gate->counts.confirmed == (cases[k].sent ? 1u : 0u) &&
               gate->counts.contradicted == (cases[k].sent ? 0u : 1u));
        assert(sink.count == (cases[k].sent ? 3u : 2u));
        free(gate);
    }
}

/* Two candidates equally near, one confirming and one contradicting: confirmation wins. */
static void test_equally_near_confirmation_wins(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode before = on_track(9, 0, 0), held = on_track(10, 0, 2), after = on_track(11, 20, 0);
    ira_gate_decode(gate, &before);
    ira_gate_decode(gate, &held);
    ira_gate_decode(gate, &after); /* 20 units off: contradicts, as near as BEFORE */
    pass(gate, 11.01);
    assert(gate->counts.confirmed == 1 && gate->counts.contradicted == 0 && sink.count == 3);
    free(gate);
}

/* A decode with more corrected bits cannot contradict (a recorded case): a correct
 * [2,0,0] decode whose nearest neighbour is a wrong [2,2,2] one 5 units off is still sent (confirmed by
 * the next nearest), and the wrong one is still dropped (contradicted by the correct one). */
static void test_more_corrected_decode_cannot_contradict(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode clean = on_track(9.73, 0, 0), two = on_track(9.82, 0, 4), right = on_track(10, 0, 2),
                           wrong = on_track(10.09, 5, 6);
    ira_gate_decode(gate, &clean);
    ira_gate_decode(gate, &two);
    ira_gate_decode(gate, &right);
    ira_gate_decode(gate, &wrong);
    pass(gate, 20);
    assert(gate->counts.held == 3 && gate->counts.confirmed == 2 && gate->counts.contradicted == 1);
    assert(sink.count == 3);
    for (unsigned i = 0; i < sink.count; ++i)
        assert(sink.sent[i].corrected != 6);
    /* An equal count may contradict: the same wrong decode with 2 bits is dropped against the right one. */
    struct ira_gate *again = gate_with(&sink, 0);
    struct ira_feed_decode wrong2 = on_track(10.09, 5, 2);
    ira_gate_decode(again, &right);
    ira_gate_decode(again, &wrong2);
    pass(again, 20);
    assert(again->counts.contradicted == 2 && again->counts.confirmed == 0); /* each contradicts the other */
    free(again);
    free(gate);
}

static void test_satellite_positions_ignore_the_beam(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode a = at(0, 9, 0, 1785, 1), b = at(2, 9, 5, 1785 + 7, 0);
    a.satellite = b.satellite = true;
    ira_gate_decode(gate, &a);
    ira_gate_decode(gate, &b);
    pass(gate, 2.01);
    assert(sink.count == 2 && gate->counts.confirmed == 1);
    free(gate);
}

static void test_timeout_without_a_decode(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode held = at(0, 9, 10, X0, 1);
    ira_gate_decode(gate, &held);
    ira_gate_advance(gate, held.sync_index + (uint64_t)(10.0 * TICKS), 3); /* exactly 10 s: still held */
    assert(gate->held_count == 1);
    struct ira_feed_decode edge = at(10, 9, 10, X0 + 20, 0); /* 10 s, within 2*10+3: confirms */
    ira_gate_decode(gate, &edge);
    pass(gate, 10.01);
    assert(sink.count == 2 && gate->counts.confirmed == 1);
    struct ira_feed_decode other = at(0, 20, 10, X0, 1); /* another satellite: no candidate */
    ira_gate_decode(gate, &other);
    ira_gate_advance(gate, other.sync_index + (uint64_t)(10.01 * TICKS), 3);
    assert(gate->held_count == 0 && gate->counts.unconfirmed_dropped == 1 && sink.count == 2);
    free(gate);
}

static void test_eviction_drops_the_oldest(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    for (unsigned i = 0; i <= IRA_FEED_HOLD; ++i) {
        struct ira_feed_decode d = at(0.01 * i, i % 128, i / 128, X0, 1);
        ira_gate_decode(gate, &d);
    }
    assert(gate->held_count == IRA_FEED_HOLD && gate->counts.unconfirmed_dropped == 1 && sink.count == 0);
    struct ira_feed_decode first = at(3, 0, 0, X0, 0), second = at(3, 1, 0, X0, 0);
    ira_gate_decode(gate, &first); /* the evicted one: nothing to confirm */
    assert(sink.count == 1 && gate->counts.confirmed == 0);
    ira_gate_decode(gate, &second);
    pass(gate, 3.01);
    assert(sink.count == 3 && sink.sent[2].sat == 1 && sink.sent[2].corrected == 1 && gate->counts.confirmed == 1);
    ira_gate_finish(gate);
    assert(gate->held_count == 0 && gate->counts.unconfirmed_dropped == IRA_FEED_HOLD);
    free(gate);
}

/* A satellite ID seen once, after corrections, among clean decodes of other satellites: never sent. */
static void test_lone_corrected_satellite_is_not_sent(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    for (int i = 0; i < 60; ++i) {
        struct ira_feed_decode d = at(0.5 * i, 48, 45, 269 + i / 2, 0);
        ira_gate_decode(gate, &d);
        if (i == 30) {
            struct ira_feed_decode lone = at(0.5 * i + 0.1, 21, 45, 269 + i / 2, 2);
            ira_gate_decode(gate, &lone);
        }
    }
    ira_gate_finish(gate);
    assert(sink.count == 60);
    for (unsigned i = 0; i < sink.count; ++i)
        assert(sink.sent[i].sat == 48);
    assert(gate->counts.held == 1 && gate->counts.confirmed == 0 && gate->counts.unconfirmed_dropped == 1);
    /* finish starts afresh: earlier decodes no longer corroborate */
    struct ira_feed_decode after = at(30, 48, 45, 299, 1);
    ira_gate_decode(gate, &after);
    assert(sink.count == 60 && gate->held_count == 1);
    free(gate);
}

static void test_thinning(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 5);
    for (int i = 0; i <= 12; ++i) {
        struct ira_feed_decode beam10 = at(i, 9, 10, X0, 0), beam11 = at(i, 9, 11, X0, 0);
        struct ira_feed_decode satellite = at(i, 9, (unsigned)i % 64, 1785, 0); /* any beam: one key */
        satellite.satellite = true;
        ira_gate_decode(gate, &beam10);
        ira_gate_decode(gate, &beam11);
        ira_gate_decode(gate, &satellite);
    }
    /* each key at 0, 5 and 10 s */
    assert(sink.count == 9 && gate->counts.thinned == 30);
    /* A held decode confirmed late is thinned on its own time like any other (here after CONFIRM). */
    struct ira_feed_decode held = at(13, 9, 12, X0, 1), confirm = at(14, 9, 12, X0, 0);
    ira_gate_decode(gate, &held);
    ira_gate_decode(gate, &confirm);
    pass(gate, 14.01);
    assert(sink.count == 10 && sink.sent[9].corrected == 0 && gate->counts.confirmed == 1 &&
           gate->counts.thinned == 31);
    free(gate);
}

static void test_format(void)
{
    struct ira_feed_decode d = at(0, 9, 10, X0, 1);
    d.utc_ns = 1796616707180017999LL;
    d.freq_hz = 1626266325.4;
    d.level_db = -24.1;
    char out[1024];
    size_t length = 0;
    assert(ira_feed_format(&d, "MY\"ST", out, sizeof out, &length));
    const char *expected =
        "{\"iridium\":{\"app\":{\"name\":\"thaumas-decoder\",\"ver\":\"0.1\"},\"station\":\"MY\\\"ST\","
        "\"t\":{\"sec\":1796616707,\"usec\":180017},\"freq\":1626266325,\"sig_level\":-24.10,\"ira\":{\"sat\":9,"
        "\"beam\":10,\"position_type\":\"footprint\",\"lat\":-33.897,\"lon\":151.185,\"xyz_km\":[-4632,2548,-3552],"
        "\"sb\":18,\"corrected_bits\":1,\"time_quality\":\"decode_time\"}}}\n";
    if (strcmp(out, expected) != 0) {
        fprintf(stderr, "got      %s\nexpected %s\n", out, expected);
        assert(0);
    }
    assert(length == strlen(expected));
    assert(ira_feed_format(&d, NULL, out, sizeof out, &length) && !strstr(out, "station"));
    d.satellite = true;
    assert(ira_feed_format(&d, "", out, sizeof out, &length) && strstr(out, "\"position_type\":\"satellite\""));
    assert(!ira_feed_format(&d, NULL, out, 100, &length)); /* too small: refused, never cut */
    d.freq_sigma_hz = 2.04;                                /* with a frequency uncertainty: the last member of "ira" */
    assert(ira_feed_format(&d, NULL, out, sizeof out, &length) &&
           strstr(out, ",\"corrected_bits\":1,\"time_quality\":\"decode_time\",\"freq_sigma_hz\":2.0}}}\n"));
    static const char *const names[] = {"decode_time", "system_clock", "pps_locked", "holdover"};
    for (unsigned q = 0; q < 4; ++q) {
        char want[64];
        d.time_quality = (enum ira_time_quality)q;
        snprintf(want, sizeof want, "\"time_quality\":\"%s\"", names[q]);
        assert(ira_feed_format(&d, NULL, out, sizeof out, &length) && strstr(out, want));
    }
}

static void test_decode_time_counted(void)
{
    struct sink sink;
    struct ira_gate *gate = gate_with(&sink, 0);
    struct ira_feed_decode timed = at(0, 9, 10, X0, 0), untimed = at(1, 9, 10, X0, 0);
    timed.time_quality = IRA_TIME_SYSTEM_CLOCK;
    ira_gate_decode(gate, &timed);
    ira_gate_decode(gate, &untimed);
    assert(sink.count == 2 && gate->counts.decode_time == 1);
    free(gate);
}

int main(void)
{
    test_clean_decode_is_sent_at_once();
    test_decode_time_counted();
    test_held_then_confirmed_late_with_its_own_time();
    test_confirmed_by_an_earlier_decode();
    test_two_corrected_decodes_confirm_each_other();
    test_not_corroborating();
    test_fixed_offset_near_contradiction_wins();
    test_equally_near_confirmation_wins();
    test_more_corrected_decode_cannot_contradict();
    test_satellite_positions_ignore_the_beam();
    test_timeout_without_a_decode();
    test_eviction_drops_the_oldest();
    test_lone_corrected_satellite_is_not_sent();
    test_thinning();
    test_format();
    puts("ira_feed: all tests passed");
    return 0;
}
