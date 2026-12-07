/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef IRA_FEED_H
#define IRA_FEED_H

/* Ring-alert (IRA) local feed: one JSON object per UDP datagram to a local endpoint of its own
 * (--feed-ira), never to the ACARS feeds. Header fields only; the paging section is never read.
 * Everything here runs on the decode thread: sends are non-blocking and a failed one is dropped and
 * counted, with no queue and no retries.
 *
 * A decode with no corrected bits is sent at once. One that needed corrections is held until another
 * valid decode corroborates it, and is then sent late with its own time; otherwise it is dropped and
 * counted. Corroboration is symmetric, before or after, from a decode corrected or not:
 *   - within IRA_FEED_CONFIRM_SECONDS of it,
 *   - the same satellite and position type, and the same beam for a footprint,
 *   - its position within 2 |dt| + 3 units of 4 km.
 * Time is the burst's sample index (12.5 MHz ticks) in its capture epoch; an epoch change drops what
 * is held. --feed-ira-interval thins what is sent: at most one message per interval per satellite
 * (satellite positions) or per satellite and beam (footprints). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define IRA_FEED_CONFIRM_SECONDS 10.0
enum { IRA_FEED_HOLD = 256, IRA_FEED_RECENT = 256 };

/* One valid decode (decode_ira_header accepted it). */
struct ira_feed_decode {
    unsigned sat, beam, sb;
    unsigned corrected; /* bits corrected over the three codewords */
    bool satellite;     /* position type: the satellite, else its beam's footprint */
    int x, y, z;        /* ECEF, 4 km units */
    double freq_hz, level_db;
    double freq_sigma_hz; /* standard deviation of freq_hz; 0: unknown (left out) */
    int64_t utc_ns;       /* the burst's UTC: the PPS time of the sync, else the system clock at decode */
    uint64_t sync_index;  /* ADC ticks (12.5 MHz) in EPOCH: the time axis of the hold and the thinning */
    uint32_t epoch;
};

struct ira_feed_counts {
    uint64_t sent;                /* datagrams the socket took */
    uint64_t held;                /* corrected decodes, each later confirmed, dropped, or still held */
    uint64_t confirmed;           /* held decodes corroborated (then sent, thinned or dropped for time) */
    uint64_t unconfirmed_dropped; /* held decodes never corroborated: timeout, eviction, epoch, end */
    uint64_t thinned;             /* left out by --feed-ira-interval */
    uint64_t send_errors;         /* sends that failed (EAGAIN included): dropped */
    uint64_t no_time;             /* not sent: the system clock was not synced */
};

/* The hold, corroboration and thinning rule without the network: EMIT gets each decode to send, in
 * order (held decodes before the one that confirmed them). */
struct ira_gate {
    void (*emit)(void *context, const struct ira_feed_decode *decode);
    void *context;
    double interval_s; /* 0: no thinning */
    struct ira_feed_decode held[IRA_FEED_HOLD];
    unsigned held_count;
    struct ira_feed_decode recent[IRA_FEED_RECENT]; /* the last valid decodes, a ring */
    unsigned recent_next, recent_count;
    bool has_epoch;
    uint32_t epoch;
    double last_sent[128][65]; /* thinning: [sat][beam] for footprints, [sat][64] for the satellite; <0 none */
    struct ira_feed_counts counts;
};

void ira_gate_init(struct ira_gate *gate, double interval_s,
                   void (*emit)(void *context, const struct ira_feed_decode *decode), void *context);
void ira_gate_decode(struct ira_gate *gate, const struct ira_feed_decode *decode);
/* Time passes without a decode: drop what has waited too long (and everything held at an epoch change). */
void ira_gate_advance(struct ira_gate *gate, uint64_t sync_index, uint32_t epoch);
/* End of input: whatever is still held is dropped, and the next decode starts afresh. */
void ira_gate_finish(struct ira_gate *gate);

struct ira_feed_config {
    const char *endpoint;  /* "udp:HOST:PORT" */
    const char *station;   /* NULL: no station */
    const char *sync_file; /* if set, it must exist for the clock to count as synced */
    double interval_s;
};

struct ira_feed;
/* Resolves the address and opens the socket; NULL (with a line on LOG) if either fails. */
struct ira_feed *ira_feed_start(const struct ira_feed_config *config, FILE *log);
void ira_feed_decode(struct ira_feed *feed, const struct ira_feed_decode *decode);
void ira_feed_advance(struct ira_feed *feed, uint64_t sync_index, uint32_t epoch);
/* Drops what is held, then copies the counters. */
void ira_feed_finish(struct ira_feed *feed);
struct ira_feed_counts ira_feed_counts(const struct ira_feed *feed);
void ira_feed_free(struct ira_feed *feed);
/* The datagram for DECODE, newline included; false if it does not fit. */
bool ira_feed_format(const struct ira_feed_decode *decode, const char *station, char *out, size_t size, size_t *length);

#endif
