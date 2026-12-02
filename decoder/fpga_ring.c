/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#include "fpga_ring.h"

#include <stddef.h>
#include <string.h>

enum {
    HEADER_WORDS = 4,
    HEADER_BYTES = HEADER_WORDS * FPGA_RING_WORD_BYTES,
    MAX_IQ_WORDS = HEADER_WORDS + (FPGA_RING_MAX_SAMPLES + 1) / 2,
    RECORD_VERSION = 1,
    HINT_UPLINK_FLAG = 1,
    HEALTH_FLAGS = 0x17,
};

static uint16_t le16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | (uint16_t)bytes[1] << 8);
}

static uint32_t le32(const uint8_t *bytes)
{
    return (uint32_t)le16(bytes) | (uint32_t)le16(bytes + 2) << 16;
}

static uint64_t le64(const uint8_t *bytes)
{
    return (uint64_t)le32(bytes) | (uint64_t)le32(bytes + 4) << 32;
}

static inline int16_t signed_le16(const uint8_t *bytes)
{
    int32_t value = le16(bytes);
    if (value > INT16_MAX)
        value -= INT32_C(65536);
    return (int16_t)value;
}

static int32_t signed_le32(const uint8_t *bytes)
{
    int64_t value = le32(bytes);
    if (value > INT32_MAX)
        value -= INT64_C(4294967296);
    return (int32_t)value;
}

enum fpga_ring_result fpga_ring_parse(const uint8_t *bytes, size_t available, enum fpga_ring_abi abi,
                                      unsigned slot_count, struct fpga_ring_record *record, size_t *consumed)
{
    if (abi != FPGA_RING_ABI_V4)
        return FPGA_RING_BAD_ABI;
    if (available < FPGA_RING_WORD_BYTES)
        return FPGA_RING_NEED_MORE;
    if (le16(bytes) != 0x1d1d)
        return FPGA_RING_BAD_MAGIC;
    uint8_t type = bytes[2];
    uint8_t version = bytes[3];
    uint16_t length_words = le16(bytes + 4);
    uint8_t slot = bytes[6];
    uint8_t flags = bytes[7];
    bool slot_out_of_range = slot >= slot_count;

    if (version != RECORD_VERSION)
        return FPGA_RING_BAD_VERSION;
    switch (type) {
    case FPGA_RING_IQ:
        if (length_words < HEADER_WORDS || length_words > MAX_IQ_WORDS)
            return FPGA_RING_BAD_LENGTH;
        if (slot_out_of_range)
            return FPGA_RING_BAD_SLOT;
        break;
    case FPGA_RING_HEARTBEAT:
    case FPGA_RING_PPS:
        if (length_words != HEADER_WORDS)
            return FPGA_RING_BAD_LENGTH;
        if (slot || flags)
            return FPGA_RING_BAD_METADATA_HEADER;
        break;
    case FPGA_RING_HINT:
        if (length_words != HEADER_WORDS)
            return FPGA_RING_BAD_LENGTH;
        if (slot_out_of_range)
            return FPGA_RING_BAD_HINT_SLOT;
        break;
    default:
        return FPGA_RING_BAD_TYPE;
    }
    if (available < HEADER_BYTES)
        return FPGA_RING_NEED_MORE;

    uint16_t sample_count = 0;
    if (type == FPGA_RING_IQ) {
        sample_count = le16(bytes + 22);
        if (sample_count > FPGA_RING_MAX_SAMPLES)
            return FPGA_RING_BAD_SAMPLE_COUNT;
        if (length_words != HEADER_WORDS + (sample_count + 1) / 2)
            return FPGA_RING_BAD_LENGTH;
    } else if (type == FPGA_RING_PPS) {
        if (le32(bytes + 20) || le32(bytes + 28))
            return FPGA_RING_BAD_PPS;
    } else if (type == FPGA_RING_HEARTBEAT) {
        if (le32(bytes + 24) & ~(uint32_t)(HEALTH_FLAGS | FPGA_RING_HINT_OVERFLOW))
            return FPGA_RING_BAD_HEARTBEAT;
    } else if (type == FPGA_RING_HINT) {
        if ((flags & ~HINT_UPLINK_FLAG) || le32(bytes + 20) || le32(bytes + 28))
            return FPGA_RING_BAD_HINT;
    }
    size_t length_bytes = (size_t)length_words * FPGA_RING_WORD_BYTES;
    if (available < length_bytes)
        return FPGA_RING_NEED_MORE;

    if (type == FPGA_RING_IQ) {
        /* Every field is set, so the record is not zeroed first; unused sample slots are zeroed. */
        record->type = type;
        record->version = version;
        record->length_words = length_words;
        record->slot = slot;
        record->flags = flags;
        record->data.iq.sample_index = le64(bytes + 8);
        record->data.iq.burst_id = le32(bytes + 16);
        record->data.iq.chunk_sequence = le16(bytes + 20);
        record->data.iq.sample_count = sample_count;
        record->data.iq.frequency_offset = signed_le32(bytes + 24);
        record->data.iq.magnitude_raw = le16(bytes + 28);
        record->data.iq.noise_raw = le16(bytes + 30);
        record->data.iq.loss = (flags & FPGA_RING_LOSS) != 0;
        const uint8_t *sample = bytes + HEADER_BYTES;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        /* The wire carries little-endian int16 I, Q pairs: the in-memory layout on this target. */
        _Static_assert(sizeof(struct fpga_iq_sample) == 4 && offsetof(struct fpga_iq_sample, q) == 2,
                       "IQ sample layout");
        memcpy(record->data.iq.samples, sample, (size_t)sample_count * sizeof(struct fpga_iq_sample));
#else
        for (size_t i = 0; i < sample_count; ++i, sample += 4) {
            record->data.iq.samples[i].i = signed_le16(sample);
            record->data.iq.samples[i].q = signed_le16(sample + 2);
        }
#endif
        memset(record->data.iq.samples + sample_count, 0,
               (FPGA_RING_MAX_SAMPLES - (size_t)sample_count) * sizeof(struct fpga_iq_sample));
        *consumed = length_bytes;
        return FPGA_RING_OK;
    }
    *record = (struct fpga_ring_record){
        .type = type,
        .version = version,
        .length_words = length_words,
        .slot = slot,
        .flags = flags,
    };
    if (type == FPGA_RING_PPS) {
        record->data.pps.adc_sample_index = le64(bytes + 8);
        record->data.pps.edge_count = le32(bytes + 16);
        record->data.pps.capture_epoch = le32(bytes + 24);
    } else if (type == FPGA_RING_HEARTBEAT) {
        record->data.heartbeat.capture_index = le64(bytes + 8);
        record->data.heartbeat.capture_epoch = le32(bytes + 16);
        record->data.heartbeat.ring_drops = le32(bytes + 20);
        record->data.heartbeat.health_flags = le32(bytes + 24);
        record->data.heartbeat.busy_count = le32(bytes + 28);
    } else {
        record->data.hint.score_numerator = le16(bytes + 24);
        record->data.hint.score_denominator = le16(bytes + 26);
        record->data.hint.frame_start_index = le64(bytes + 8);
        record->data.hint.burst_id = le32(bytes + 16);
        record->data.hint.uplink = (flags & HINT_UPLINK_FLAG) != 0;
    }
    *consumed = length_bytes;
    return FPGA_RING_OK;
}
