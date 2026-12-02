/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef LIVE_RING_H
#define LIVE_RING_H

#include "fpga_ring.h"

#define THAUMAS_REGISTER_BASE UINT32_C(0x43c10000)
#define THAUMAS_RING_BASE     UINT32_C(0x3c000000)
#define THAUMAS_RING_MASK     UINT32_C(0x01ffffff)
#define THAUMAS_DEVICE_ID     UINT32_C(0x1d1d0001)

enum thaumas_register {
    THAUMAS_ID = 0x00,
    THAUMAS_VERSION = 0x04,
    THAUMAS_CONTROL = 0x08,
    THAUMAS_STATUS = 0x0c,
    THAUMAS_BASE = 0x10,
    THAUMAS_MASK = 0x14,
    THAUMAS_WPTR = 0x18,
    THAUMAS_RPTR = 0x1c,
    THAUMAS_SAMPLE_IDX_LO = 0x20,
    THAUMAS_SAMPLE_IDX_HI = 0x24,
    THAUMAS_DROPS = 0x34,
    THAUMAS_BUSY = 0x68,
    THAUMAS_EPOCH = 0x70,
};

struct live_ring_io {
    uint32_t (*read)(void *context, enum thaumas_register reg);
    void (*copy)(void *context, uint32_t offset, uint8_t *to, size_t length);
    void (*publish)(void *context, uint32_t pointer);
};

struct live_ring {
    const struct live_ring_io *io;
    void *context;
    uint32_t base, mask, rptr, epoch, search_offset;
    unsigned slot_count;
    /* Optional span cache (live_ring_use_span): published bytes copied once from RPTR onward.
     * Published bytes never change until consumed, so records are parsed from this copy. */
    uint8_t *span;
    uint32_t span_capacity, span_start, span_length;
    /* After live_ring_take_live_edge the stream may start inside a record: the resynchronisation
     * before the first committed record is counted here instead of as that record's skip. */
    bool startup_resync;
    uint64_t startup_resync_bytes;
    /* The epoch changed right after our last RPTR write, which may then have landed after the reset's
     * RPTR = 0 (the core keeps the newest write): the next epoch starts at its live edge instead. */
    bool publish_raced_reset;
    uint64_t reset_race_recoveries; /* epochs started at the live edge for that reason */
};

struct live_operation_timing {
    uint64_t cpu_ns;
    unsigned calls;
};

struct live_ring_timing {
    struct live_operation_timing registers, copy, parse, publish;
};

enum { LIVE_RING_BATCH_LIMIT = 8, LIVE_RING_SPAN_BATCH_LIMIT = 128 };

struct live_record_copy {
    struct fpga_ring_record record;
    uint32_t skipped;
};

struct live_ring_batch {
    struct live_record_copy records[LIVE_RING_SPAN_BATCH_LIMIT];
    unsigned count;
};

enum live_ring_result {
    LIVE_RING_WAIT,
    LIVE_RING_RECORD,
    LIVE_RING_EPOCH,
    LIVE_RING_CONFIGURATION,
    LIVE_RING_DISABLED,
    LIVE_RING_WRITER_ERROR,
    LIVE_RING_CONSUMER_CHANGED,
    LIVE_RING_OVERRUN,
    LIVE_RING_RESYNC_LIMIT,
};

/* Attach reads configuration and RPTR without writing to the FPGA. */
enum live_ring_result live_ring_attach(struct live_ring *ring, const struct live_ring_io *io, void *context,
                                       unsigned slot_count);

/* Copy published bytes in spans of up to `capacity` (a multiple of 8, at least one maximum record)
 * into `buffer`, parse records from it, and commit up to LIVE_RING_SPAN_BATCH_LIMIT records per
 * RPTR update. The buffer stays owned by the caller and survives epoch changes (emptied). */
void live_ring_use_span(struct live_ring *ring, uint8_t *buffer, uint32_t capacity);

/* Start at the live edge: publish RPTR = WPTR (word-aligned) and report the skipped backlog.
 * Requires a confirmed single consumer, like every RPTR update. */
enum live_ring_result live_ring_take_live_edge(struct live_ring *ring, uint32_t *skipped);

/* A record and skipped-byte count are returned only after an intact copy and commit. */
enum live_ring_result live_ring_next(struct live_ring *ring, struct fpga_ring_record *record, uint32_t *skipped);
enum live_ring_result live_ring_next_timed(struct live_ring *ring, struct fpga_ring_record *record, uint32_t *skipped,
                                           struct live_ring_timing *timing);
/* Only a successfully committed batch has a nonzero count. */
enum live_ring_result live_ring_read_batch(struct live_ring *ring, struct live_ring_batch *batch,
                                           struct live_ring_timing *timing);
const char *live_ring_diagnostic(enum live_ring_result result);

#endif
