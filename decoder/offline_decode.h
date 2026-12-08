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

/* Ring-alert diagnostics: the IRA header of a downlink-UW burst, read at
 * the FPGA's downlink frame-start hints with the plain search's filter, sync fit and slicer.
 * Only the sync and the header are sliced; the paging after them is never read. */
enum { IRA_FRAME_SYMBOLS = 12 + 48 }; /* UW and header */
struct ira_header {
    unsigned sat, beam, rai, unk, sb;
    int x, y, z;           /* ECEF, 4 km units */
    bool satellite;        /* |xyz| > 1700 units: the satellite's position, else its beam's footprint */
    unsigned corrected[3]; /* bits corrected per codeword, the parity bit included */
};
struct ira_candidate {
    char bits[2 * IRA_FRAME_SYMBOLS + 1];
    size_t symbols;     /* sliced: IRA_FRAME_SYMBOLS, or fewer where the capture ends */
    size_t sync_sample; /* first UW sample, as in struct recovered_ida */
    double sync_energy;
    int residual_hz;
    unsigned sync_bit_errors;
    const char *reject; /* NULL: valid; else "truncated", "bch", "parity", "rai", "position", "corrections" */
    struct ira_header header;
    double phase;         /* the read's phase step, rad/symbol (residual_hz unrounded) */
    double filter_center; /* the centre of the filter it was read through, rad/symbol (0: plain) */
    /* Valid reads: the carrier measured over the whole frame, not the UW alone (recover_ira). No
     * symbol after the header is decided: the fourth power removes the modulation. */
    bool has_frame_frequency;
    double frame_residual_hz; /* as residual_hz: the offset from the burst's channel */
    double frame_sigma_hz;    /* its standard deviation (calibrated, see ira_frame_frequency) */
    double frame_crlb_hz;     /* the Cramer-Rao bound at the frame's own SNR, before calibration */
    size_t frame_symbols;     /* symbols the estimate spans, from the first UW symbol */
    bool frame_ambiguous;     /* two header-span peaks were close: both were tried on the frame */
};
/* NULL and HEADER filled when all three codewords pass; else the reason. BITS: UW-first frame bits. */
const char *decode_ira_header(const char *bits, size_t symbols, struct ira_header *header);
/* False without a sync; otherwise the valid read with the fewest corrected bits (at most two in a
 * codeword, the code's own limit; "corrections" guards that limit), else the read that got furthest
 * through the checks (its reject says why). */
bool recover_ira(const struct fpga_iq_sample *samples, size_t count, const size_t *offsets, size_t hint_count,
                 struct ira_candidate *result);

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
