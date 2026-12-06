/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef OFFLINE_DECODE_H
#define OFFLINE_DECODE_H

#include "fpga_ring.h"

enum { DOWNLINK_FRAME_BITS = 382, IDA_PAYLOAD_BYTES = 20, SBD_MESSAGE_BYTES = 12 + 2 * 255 };

struct ida_fragment {
    uint32_t header;
    uint8_t payload[IDA_PAYLOAD_BYTES];
    size_t length;
    unsigned sequence;
    unsigned corrected_bits;
    bool continuation;
};

struct recovered_ida {
    struct ida_fragment fragment;
    char bits[DOWNLINK_FRAME_BITS + 1];
    size_t sync_sample;
    double sync_energy;
    int residual_hz;
    unsigned sync_bit_errors;
};

struct ida_origin {
    uint64_t sync_index;
    double carrier_offset_hz;
    double sync_energy;        /* of the recovered frame's sync word (for the feed's relative level) */
    uint16_t magnitude, noise; /* the burst's FPGA magnitude and noise (status files) */
    uint32_t burst_id;
    uint32_t epoch;
    bool uplink;
    uint8_t time_quality; /* enum pps_quality (pps_clock.h); 0, unanchored: no rx_time_ns */
    int64_t rx_time_ns;   /* UTC nanoseconds at sync_index, from the PPS clock */
};

struct pending_sbd {
    struct ida_origin first, last;
    uint8_t data[SBD_MESSAGE_BYTES];
    size_t length, expected_length, last_length;
    unsigned next_sequence;
    unsigned segments;          /* downlink: SBD segments announced by the envelope (1 or 2) */
    bool uplink_header_variant; /* IDA header bit 4 (segment) of the fragments being collected */
    bool awaiting_segment;      /* first of two downlink segments complete, waiting for the second */
    bool active;
};

struct acars_assembler;

struct feeder;
struct status;

struct sbd_reassembly {
    struct pending_sbd pending[64];
    struct acars_assembler *acars_chains; /* multi-block ACARS, allocated on first ETB */
    uint64_t events;
    uint64_t rejected;
    uint64_t overflow;
    uint64_t completed;
    uint64_t uplink_completed;
    uint64_t uplink_envelope_near_misses; /* valid ACARS block at byte 31, envelope bytes differ */
    uint64_t transport_rejected;
    uint64_t expired;
    uint64_t segments_joined;
    uint64_t fragments_after_gap; /* fragments joined to their message more than one slot after the last */
    uint64_t segments_expired;
    uint64_t segment_orphans;
    uint64_t acars_chains_complete;
    uint64_t acars_chains_incomplete;
    uint64_t acars_block_duplicates;
    uint64_t acars_chain_evictions;
    uint64_t acars_formatter_mismatches;
    struct feeder *feeder; /* optional: validated blocks and events are also fed (feeder.h) */
    struct status *status; /* optional: events are also listed in the status files (status.h) */
    bool offline_uplink;   /* decode-sbd --uplink: blocks without an origin are air-to-ground */
};

struct acars_sink {
    void (*enqueue)(void *context, const char *data, size_t length);
    void *context;
};

/* Recover a candidate in the exact-sync downlink profile. */
bool downlink_frame_bits(const struct fpga_iq_sample *samples, size_t count, char bits[DOWNLINK_FRAME_BITS + 1]);

/* Extract systematic bits and require the IDA CRC. */
bool downlink_ida_fragment(const char *bits, struct ida_fragment *fragment);
int print_downlink_ida(const char *bits);
bool recover_downlink_ida(const struct fpga_iq_sample *samples, size_t count, struct recovered_ida *result);
/* For bursts the plain downlink hint search (IDA_HINT_DOWNLINK) has already missed, without
 * repeating it: DOWNLINK_TRACKED runs only the phase-tracked slicer at the hint windows (ladder
 * --hint-track); DOWNLINK_SHIFTED only the alias-recentred part of DOWNLINK_WIDE. */
enum ida_hint_search {
    IDA_HINT_DOWNLINK,
    IDA_HINT_DOWNLINK_WIDE,
    IDA_HINT_UPLINK,
    IDA_HINT_DOWNLINK_TRACKED,
    IDA_HINT_DOWNLINK_SHIFTED
};
bool recover_ida_hints(const struct fpga_iq_sample *samples, size_t count, const size_t *offsets, size_t hint_count,
                       enum ida_hint_search search, struct recovered_ida *result);
bool recover_ida_wide(const struct fpga_iq_sample *samples, size_t count, bool allow_uplink,
                      struct recovered_ida *result, bool *uplink);

/* Decode assembled SBD payloads in transport order. */
int decode_sbd_acars(int count, char *const hex[]);
int decode_synthetic_ida_acars(const uint8_t *message, size_t length, const uint32_t *epoch);
/* Drop transport (SBD) state after a gap; open ACARS chains are kept. */
void clear_sbd_pending(struct sbd_reassembly *state);
/* Emit every open ACARS chain as an incomplete event (epoch change, end of input). */
void flush_acars_chains(struct sbd_reassembly *state, const char *reason);
/* Free all reassembly state; flush first to keep open chains. */
void release_sbd(struct sbd_reassembly *state);
void consume_ida_fragment(struct sbd_reassembly *state, const struct ida_fragment *fragment,
                          const struct ida_origin *origin, uint32_t lo_hz, const struct acars_sink *sink,
                          bool sbd_only);

#endif
