/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef FPGA_RING_H
#define FPGA_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The ring ABI version (VERSION register); this decoder reads ABI 4. */
enum fpga_ring_abi {
    FPGA_RING_ABI_V4 = 4,
};

enum {
    FPGA_RING_IQ = 0x02,
    FPGA_RING_PPS = 0x10,
    FPGA_RING_HEARTBEAT = 0x11,
    FPGA_RING_HINT = 0x12,
    FPGA_RING_FIRST = 1,
    FPGA_RING_LAST = 2,
    FPGA_RING_LOSS = 4,
    FPGA_RING_HINT_OVERFLOW = 1 << 5,
    FPGA_RING_SLOT_COUNT = 256, /* the record header's slot field is 8 bits */
    FPGA_RING_MAX_SAMPLES = 32,
    FPGA_RING_WORD_BYTES = 8,
    FPGA_RING_MAX_RECORD_BYTES = UINT16_MAX * FPGA_RING_WORD_BYTES,
};

struct fpga_iq_sample {
    int16_t i;
    int16_t q;
};

struct fpga_ring_record {
    uint8_t type;
    uint8_t version;
    uint16_t length_words;
    uint8_t slot;
    uint8_t flags;
    union {
        struct {
            uint64_t sample_index;
            uint32_t burst_id;
            uint16_t chunk_sequence;
            uint16_t sample_count;
            int32_t frequency_offset; /* in 12.5 MHz / 2^32 units */
            uint16_t magnitude_raw;
            uint16_t noise_raw;
            bool loss;
            struct fpga_iq_sample samples[FPGA_RING_MAX_SAMPLES];
        } iq;
        struct {
            uint64_t adc_sample_index;
            uint32_t edge_count;
            uint32_t capture_epoch;
        } pps;
        struct {
            uint64_t capture_index;
            uint32_t capture_epoch;
            uint32_t ring_drops;
            uint32_t health_flags;
            uint32_t busy_count;
        } heartbeat;
        struct {
            uint64_t frame_start_index;
            uint32_t burst_id;
            uint16_t score_numerator;
            uint16_t score_denominator;
            bool uplink;
        } hint;
    } data;
};

enum fpga_ring_result {
    FPGA_RING_OK,
    FPGA_RING_NEED_MORE,
    FPGA_RING_BAD_ABI,
    FPGA_RING_BAD_MAGIC,
    FPGA_RING_BAD_VERSION,
    FPGA_RING_BAD_TYPE,
    FPGA_RING_BAD_LENGTH,
    FPGA_RING_BAD_SLOT,
    FPGA_RING_BAD_HINT_SLOT,
    FPGA_RING_BAD_SAMPLE_COUNT,
    FPGA_RING_BAD_METADATA_HEADER,
    FPGA_RING_BAD_PPS,
    FPGA_RING_BAD_HEARTBEAT,
    FPGA_RING_BAD_HINT,
};

/* Parse one record from bytes in ring order, with any wrap already copied out.
 * slot_count (at most FPGA_RING_SLOT_COUNT) narrows the slot range for IQ and hint records.
 * ABI identifies the stream layout independently of the record version byte.
 * On success, record and consumed receive the decoded fields and byte length.
 * On failure or partial input, both outputs are left untouched.
 */
enum fpga_ring_result fpga_ring_parse(const uint8_t *bytes, size_t available, enum fpga_ring_abi abi,
                                      unsigned slot_count, struct fpga_ring_record *record, size_t *consumed);

#endif
