/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef PPS_CLOCK_H
#define PPS_CLOCK_H

/*
 * Sample index to UTC from the FPGA's PPS records (ring type 0x10): label each edge with its UTC
 * second from a trusted wall clock, measure the sample rate between edges, and place every burst
 * between edges at that measured rate.
 *
 * The wall clock only names the second. An anchor is one (sample index, wall time) pair read
 * together; the edge's wall time is the anchor's minus the sample distance, rounded to the nearest
 * second, and used only when it lies within PPS_LABEL_GUARD_NS of that second. Later edges are
 * labelled by their edge count, and a fresh anchor that disagrees restarts the clock.
 *
 * Without labelled edges, or past the holdover limit, a time is unanchored and callers give none.
 * The state is one thread's (the decode thread's).
 */

#include <stdbool.h>
#include <stdint.h>

#define PPS_NOMINAL_RATE       12500000.0  /* ADC ticks per second */
#define PPS_RATE_TOLERANCE_PPM 50.0        /* per edge interval, plus PPS_JITTER_TICKS */
#define PPS_JITTER_TICKS       4           /* edge jitter allowance (1 tick measured) */
#define PPS_LABEL_GUARD_NS     300000000LL /* the anchor must place the edge within 0.3 s of a second */
#define PPS_LOCKED_SECONDS     2.0         /* a time within this of an edge: locked */
#define PPS_HOLDOVER_SECONDS   10.0        /* beyond locked, up to this: holdover */
#define PPS_HISTORY            16          /* edges kept; the rate is measured across them */

enum pps_quality { PPS_UNANCHORED, PPS_LOCKED, PPS_HOLDOVER };

struct pps_anchor {
    uint64_t sample_index;
    int64_t wall_ns; /* UTC nanoseconds when sample_index was current */
};

struct pps_edge {
    uint64_t index;
    uint32_t count;
    int64_t second; /* UTC second at the edge */
};

struct pps_stats {
    uint64_t edges;        /* PPS records seen */
    uint64_t labelled;     /* edges added to the clock */
    uint64_t unlabelled;   /* no anchor and nothing to count from */
    uint64_t ambiguous;    /* anchor too far from a whole second */
    uint64_t label_jumps;  /* anchor disagreed with the edge count: restarted */
    uint64_t rate_rejects; /* interval outside tolerance, or count or index not advancing: restarted */
    uint64_t gaps;         /* pulses missing (whole seconds, count short of them): restarted */
    uint64_t missed_edges; /* pulses missing across those gaps */
    uint64_t epoch_resets; /* capture epoch changed: restarted */
    uint64_t stamped[3];   /* times given, by enum pps_quality */
    double offset_ms;      /* last anchor: wall clock minus PPS (negative: wall clock behind) */
    bool has_offset;
};

struct pps_clock {
    struct pps_edge edges[PPS_HISTORY]; /* oldest first */
    unsigned count;
    uint32_t epoch;
    bool has_epoch;
    double rate; /* ticks per second across the kept edges; valid when count >= 2 */
    struct pps_stats stats;
};

void pps_clock_init(struct pps_clock *clock);
/* One PPS record. ANCHOR is NULL when no trusted wall clock is available. */
void pps_clock_edge(struct pps_clock *clock, uint64_t index, uint32_t count, uint32_t epoch,
                    const struct pps_anchor *anchor);
/* UTC nanoseconds of sample INDEX in EPOCH, or PPS_UNANCHORED (UTC_NS untouched). */
enum pps_quality pps_clock_time(const struct pps_clock *clock, uint64_t index, uint32_t epoch, int64_t *utc_ns);
/* Count the stamp in the statistics (pps_clock_time is const for callers that only look). */
enum pps_quality pps_clock_stamp(struct pps_clock *clock, uint64_t index, uint32_t epoch, int64_t *utc_ns);
/* The current state for the status line: locked or holdover relative to the newest edge seen and
 * INDEX (the newest sample index the caller knows), else unanchored. */
enum pps_quality pps_clock_state(const struct pps_clock *clock, uint64_t index, uint32_t epoch);
/* Measured rate offset from nominal in ppm; 0 without a rate. */
double pps_clock_ppm(const struct pps_clock *clock);
const char *pps_quality_name(enum pps_quality quality); /* "unanchored", "pps_locked", "holdover" */
/* ISO 8601 UTC with nanoseconds: 2026-12-03T20:09:03.123456789Z (needs 31 bytes). */
void pps_format_utc(int64_t utc_ns, char *out, unsigned size);

#endif
