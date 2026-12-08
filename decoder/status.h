/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef STATUS_H
#define STATUS_H

/* Status files for the board's web page. The hot threads only publish
 * counter snapshots (seqlock) and push fixed-size records into single-producer rings; a housekeeping
 * thread (CPU0, nice 10) formats and replaces the files once a second, atomically (temp + rename):
 *   /tmp/iri_status.txt   one gr-iridium-style line with extras after "||"
 *   /tmp/iri_status.json  the same values as one JSON object
 *   /tmp/iri_frames.txt   the last 300 IDA fragments, one line each
 *   /tmp/iri_acars.txt    the last 100 ACARS events, one line each
 * Nothing grows and nothing goes to the SD card. */

#include <stdbool.h>
#include <stdint.h>

struct feeder;

/* Cumulative counters, published by the decode thread (no lock; a seqlock the writer never waits on). */
struct status_counters {
    uint64_t bursts_started, bursts_searched, bursts_hinted, hints, ida, acars;
    int ladder_level;
    /* PPS time (pps_clock.h): -1 before any PPS record, else enum pps_quality now; the measured
     * rate offset in parts per billion, and the system clock minus PPS in microseconds
     * (STATUS_NO_OFFSET: no anchor yet). Shown only once PPS records arrive. */
    int pps_state;
    int64_t pps_ppb, pps_offset_us;
    /* Ring alerts (--ira-output, --feed-ira), shown only when on: headers valid and rejected, and
     * bursts in the band not read (no sync at the hint, or no downlink hint). With --feed-ira also the
     * feed's counters (struct ira_feed_counts). */
    bool ira, ira_feed;
    uint64_t ira_valid, ira_rejected, ira_no_sync, ira_unhinted;
    uint64_t ira_sent, ira_held, ira_confirmed, ira_unconfirmed_dropped, ira_thinned, ira_send_errors, ira_no_time,
        ira_decode_time, ira_contradicted;
};
#define STATUS_NO_OFFSET INT64_MIN

struct status_fragment {
    double wall_time; /* UTC seconds at decode */
    double freq_hz;
    bool uplink;
    uint16_t magnitude, noise; /* the burst's IQ record w3 fields: magnitude (signed) and noise, Q8.8 log2 */
    uint32_t header;
    uint8_t length;
    uint8_t payload[20];
};

struct status_event {
    double wall_time;
    bool uplink, incomplete;
    char tail[8], label[4], block, flight[8];
    char text[200];   /* truncated, parity stripped, control characters as '.' */
    char summary[64]; /* e.g. the ARINC 622 message type, or "" */
};

/* Board registers the housekeeping thread reads once a second (read-only). */
struct status_registers {
    uint32_t (*read)(void *context, unsigned offset);
    void *context;
    unsigned wptr, rptr, drops, busy; /* register offsets */
    uint32_t ring_bytes;
};

struct status;

struct status *status_start(const char *directory, int cpu);
void status_set_registers(struct status *status, const struct status_registers *registers);
/* Per-endpoint feed counters in both status files, read once a second (feeder_snapshot). Attach after
 * feeder_start; the feeder must stay allocated until status_stop or a detach with NULL. */
void status_set_feeder(struct status *status, const struct feeder *feeder);
/* Decode thread. */
void status_publish(struct status *status, const struct status_counters *counters);
void status_fragment(struct status *status, const struct status_fragment *fragment);
void status_event(struct status *status, const struct status_event *event);
/* Reader thread: the worker queue depth after each publish (keeps the peak per interval). */
void status_queue_depth(struct status *status, unsigned depth);
void status_stop(struct status *status, const char *command);

#endif
