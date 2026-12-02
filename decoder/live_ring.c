/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _POSIX_C_SOURCE 200809L

#include "live_ring.h"
#include "stage_timing.h"

#include <string.h>

enum {
    ENABLE = 1,
    WRITER_ERROR = 1 << 2,
    HEADER_BYTES = 4 * FPGA_RING_WORD_BYTES,
    MAX_V4_RECORD_BYTES = HEADER_BYTES + 4 * FPGA_RING_MAX_SAMPLES,
    MAX_RESYNC = 64 * 1024,
};

static bool matches_abi(const struct live_ring_io *io, void *context)
{
    return io->read(context, THAUMAS_ID) == THAUMAS_DEVICE_ID && io->read(context, THAUMAS_VERSION) == FPGA_RING_ABI_V4;
}

enum live_ring_result live_ring_attach(struct live_ring *ring, const struct live_ring_io *io, void *context,
                                       unsigned slot_count)
{
    if (!matches_abi(io, context) || !slot_count || slot_count > FPGA_RING_SLOT_COUNT ||
        !(io->read(context, THAUMAS_CONTROL) & ENABLE))
        return LIVE_RING_CONFIGURATION;
    uint32_t epoch = io->read(context, THAUMAS_EPOCH);
    uint32_t mask = io->read(context, THAUMAS_MASK);
    uint32_t base = io->read(context, THAUMAS_BASE);
    uint32_t rptr = io->read(context, THAUMAS_RPTR);
    if (mask < MAX_V4_RECORD_BYTES - 1 || mask == UINT32_MAX || (mask & (mask + 1)) || (base & mask) ||
        (rptr % FPGA_RING_WORD_BYTES) || epoch != io->read(context, THAUMAS_EPOCH))
        return LIVE_RING_CONFIGURATION;
    if (io->read(context, THAUMAS_STATUS) & WRITER_ERROR)
        return LIVE_RING_WRITER_ERROR;
    *ring = (struct live_ring){.io = io,
                               .context = context,
                               .base = base,
                               .mask = mask,
                               .rptr = rptr,
                               .epoch = epoch,
                               .slot_count = slot_count};
    return LIVE_RING_WAIT;
}

/* After an RPTR write: a soft reset between our last epoch check and the write (CTRL reset, then
 * RPTR = 0 from the ring setup) may have let our old-epoch pointer replace the reset's. */
static void ring_published(struct live_ring *ring)
{
    if (ring->io->read(ring->context, THAUMAS_EPOCH) != ring->epoch)
        ring->publish_raced_reset = true;
}

static enum live_ring_result check_state(struct live_ring *ring)
{
    const struct live_ring_io *io = ring->io;
    void *context = ring->context;
    uint32_t epoch = io->read(context, THAUMAS_EPOCH);
    if (epoch != ring->epoch) {
        struct live_ring next;
        enum live_ring_result result = live_ring_attach(&next, io, context, ring->slot_count);
        if (result != LIVE_RING_WAIT)
            return result;
        if (next.base != ring->base || next.mask != ring->mask)
            return LIVE_RING_CONFIGURATION;
        /* Keep the span buffer, but nothing copied before the epoch change. A new epoch starts at
         * a record boundary, so a pending startup resynchronisation ends; its count is kept. */
        next.span = ring->span;
        next.span_capacity = ring->span_capacity;
        next.startup_resync_bytes = ring->startup_resync_bytes;
        next.reset_race_recoveries = ring->reset_race_recoveries;
        if (ring->publish_raced_reset) {
            /* RPTR may hold our write from the old epoch, which leaves the core a wrong free space:
             * start this epoch at its live edge and write a valid RPTR at once. */
            next.rptr = io->read(context, THAUMAS_WPTR) & ~(uint32_t)(FPGA_RING_WORD_BYTES - 1);
            io->publish(context, next.rptr);
            next.startup_resync = true;
            ++next.reset_race_recoveries;
            *ring = next;
            ring_published(ring);
            return LIVE_RING_EPOCH;
        }
        *ring = next;
        return LIVE_RING_EPOCH;
    }
    if (io->read(context, THAUMAS_STATUS) & WRITER_ERROR)
        return LIVE_RING_WRITER_ERROR;
    if (!(io->read(context, THAUMAS_CONTROL) & ENABLE))
        return LIVE_RING_DISABLED;
    if (io->read(context, THAUMAS_RPTR) != ring->rptr)
        return LIVE_RING_CONSUMER_CHANGED;
    return LIVE_RING_WAIT;
}

static void finish_timing(struct live_operation_timing *timing, uint64_t started)
{
    if (started) {
        timing->cpu_ns += stage_elapsed(started, thread_cpu_ns());
        ++timing->calls;
    }
}

static enum live_ring_result read_available(struct live_ring *ring, uint32_t *available,
                                            struct live_operation_timing *timing)
{
    uint64_t started = timing ? thread_cpu_ns() : 0;
    enum live_ring_result status = check_state(ring);
    if (status == LIVE_RING_WAIT) {
        *available = ring->io->read(ring->context, THAUMAS_WPTR) - ring->rptr;
        if (*available > ring->mask + 1)
            status = LIVE_RING_OVERRUN;
    }
    finish_timing(timing, started);
    return status;
}

static void copy_ring(const struct live_ring *ring, uint32_t pointer, uint8_t *to, size_t length,
                      struct live_operation_timing *timing)
{
    uint64_t started = timing ? thread_cpu_ns() : 0;
    uint32_t offset = pointer & ring->mask;
    size_t first = (size_t)ring->mask + 1 - offset;
    if (first > length)
        first = length;
    ring->io->copy(ring->context, offset, to, first);
    if (first < length)
        ring->io->copy(ring->context, 0, to + first, length - first);
    finish_timing(timing, started);
}

void live_ring_use_span(struct live_ring *ring, uint8_t *buffer, uint32_t capacity)
{
    ring->span = buffer;
    ring->span_capacity = capacity & ~(uint32_t)(FPGA_RING_WORD_BYTES - 1);
    ring->span_length = 0;
}

/* Serve [pointer, pointer + length) from the span cache, refilling it from `pointer` with up to
 * `available` published bytes when it does not already hold them. */
static void copy_span(struct live_ring *ring, uint32_t pointer, uint32_t available, uint8_t *to, size_t length,
                      struct live_operation_timing *timing)
{
    if (length > ring->span_capacity) {
        /* Larger than the cache: copy just this request, bounded like the per-record path. */
        copy_ring(ring, pointer, to, length, timing);
        return;
    }
    uint32_t into = pointer - ring->span_start;
    if (!ring->span_length || into > ring->span_length || length > ring->span_length - into) {
        uint32_t fill = available < ring->span_capacity ? available : ring->span_capacity;
        fill &= ~(uint32_t)(FPGA_RING_WORD_BYTES - 1);
        if (fill < length) /* only for an unaligned tail shorter than one word */
            fill = (uint32_t)length;
        copy_ring(ring, pointer, ring->span, fill, timing);
        ring->span_start = pointer;
        ring->span_length = fill;
        into = 0;
    }
    memcpy(to, ring->span + into, length);
}

static enum fpga_ring_result parse_copy(const struct live_ring *ring, const uint8_t *bytes, size_t length,
                                        struct fpga_ring_record *parsed, size_t *consumed,
                                        struct live_operation_timing *timing)
{
    uint64_t started = timing ? thread_cpu_ns() : 0;
    enum fpga_ring_result result = fpga_ring_parse(bytes, length, FPGA_RING_ABI_V4, ring->slot_count, parsed, consumed);
    finish_timing(timing, started);
    return result;
}

static enum fpga_ring_result copy_record(struct live_ring *ring, uint32_t pointer, uint32_t available,
                                         struct fpga_ring_record *record, size_t *consumed,
                                         struct live_ring_timing *timing)
{
    uint8_t copy[MAX_V4_RECORD_BYTES];
    size_t length = available < HEADER_BYTES ? available : HEADER_BYTES;
    struct live_operation_timing *ddr = timing ? &timing->copy : NULL;
    struct live_operation_timing *parse = timing ? &timing->parse : NULL;
    if (ring->span) {
        copy_span(ring, pointer, available, copy, length, ddr);
    } else {
        copy_ring(ring, pointer, copy, length, ddr);
    }
    enum fpga_ring_result result = parse_copy(ring, copy, length, record, consumed, parse);
    if (result != FPGA_RING_NEED_MORE || length < HEADER_BYTES)
        return result;
    size_t words = copy[4] | (size_t)copy[5] << 8;
    size_t total = words * FPGA_RING_WORD_BYTES;
    if (total > available)
        return FPGA_RING_NEED_MORE;
    if (total > sizeof copy || total <= length)
        return FPGA_RING_BAD_LENGTH;
    if (ring->span)
        copy_span(ring, pointer + (uint32_t)length, available - (uint32_t)length, copy + length, total - length, ddr);
    else
        copy_ring(ring, pointer + (uint32_t)length, copy + length, total - length, ddr);
    return parse_copy(ring, copy, total, record, consumed, parse);
}

static enum live_ring_result read_records(struct live_ring *ring, struct live_record_copy *records, unsigned limit,
                                          unsigned *committed, struct live_ring_timing *timing)
{
    *committed = 0;
    uint32_t available;
    struct live_operation_timing *registers = timing ? &timing->registers : NULL;
    enum live_ring_result status = read_available(ring, &available, registers);
    if (status != LIVE_RING_WAIT)
        return status;

    uint32_t end = 0, skipped = ring->search_offset;
    unsigned count = 0;
    while (available - end >= skipped + FPGA_RING_WORD_BYTES && count < limit) {
        uint32_t offset = end + skipped;
        size_t consumed;
        enum fpga_ring_result parsed =
            copy_record(ring, ring->rptr + offset, available - offset, &records[count].record, &consumed, timing);
        if (parsed == FPGA_RING_OK) {
            records[count++].skipped = skipped;
            end = offset + (uint32_t)consumed;
            skipped = 0;
        } else if (parsed == FPGA_RING_NEED_MORE || count) {
            /* Commit a good prefix first. Leave a partial or malformed suffix for the next call. */
            break;
        } else {
            if (skipped == MAX_RESYNC || skipped == ring->mask + 1 - FPGA_RING_WORD_BYTES)
                return LIVE_RING_RESYNC_LIMIT;
            skipped += FPGA_RING_WORD_BYTES;
        }
    }
    if (!count) {
        ring->search_offset = skipped;
        return LIVE_RING_WAIT;
    }

    uint32_t latest;
    if (limit > 1) {
        /* Take a new producer snapshot, then check state and ownership before committing it. */
        uint64_t started = registers ? thread_cpu_ns() : 0;
        latest = ring->io->read(ring->context, THAUMAS_WPTR) - ring->rptr;
        status = check_state(ring);
        if (status == LIVE_RING_WAIT && ring->io->read(ring->context, THAUMAS_EPOCH) != ring->epoch) {
            status = check_state(ring);
            if (status == LIVE_RING_WAIT)
                status = LIVE_RING_CONFIGURATION;
        }
        finish_timing(registers, started);
        if (status != LIVE_RING_WAIT)
            return status;
        if (latest > ring->mask + 1 || latest < available)
            return LIVE_RING_OVERRUN;
    } else {
        status = read_available(ring, &latest, registers);
        if (status != LIVE_RING_WAIT)
            return status;
    }
    if (latest < end)
        return LIVE_RING_OVERRUN;

    struct live_operation_timing *publish = timing ? &timing->publish : NULL;
    uint64_t started = publish ? thread_cpu_ns() : 0;
    ring->io->publish(ring->context, ring->rptr + end);
    ring_published(ring);
    finish_timing(publish, started);
    ring->rptr += end;
    ring->search_offset = 0;
    if (ring->startup_resync) {
        ring->startup_resync_bytes += records[0].skipped;
        records[0].skipped = 0;
        ring->startup_resync = false;
    }
    *committed = count;
    return LIVE_RING_RECORD;
}

enum live_ring_result live_ring_take_live_edge(struct live_ring *ring, uint32_t *skipped)
{
    uint32_t available;
    enum live_ring_result status = read_available(ring, &available, NULL);
    if (status != LIVE_RING_WAIT)
        return status;
    available &= ~(uint32_t)(FPGA_RING_WORD_BYTES - 1);
    if (available) {
        ring->io->publish(ring->context, ring->rptr + available);
        ring_published(ring);
        ring->rptr += available;
    }
    *skipped = available;
    ring->search_offset = 0;
    ring->span_length = 0;
    ring->startup_resync = true;
    return LIVE_RING_WAIT;
}

enum live_ring_result live_ring_read_batch(struct live_ring *ring, struct live_ring_batch *batch,
                                           struct live_ring_timing *timing)
{
    return read_records(ring, batch->records, ring->span ? LIVE_RING_SPAN_BATCH_LIMIT : LIVE_RING_BATCH_LIMIT,
                        &batch->count, timing);
}

enum live_ring_result live_ring_next_timed(struct live_ring *ring, struct fpga_ring_record *record, uint32_t *skipped,
                                           struct live_ring_timing *timing)
{
    struct live_record_copy copy;
    unsigned committed;
    enum live_ring_result status = read_records(ring, &copy, 1, &committed, timing);
    if (committed) {
        *record = copy.record;
        *skipped = copy.skipped;
    }
    return status;
}

enum live_ring_result live_ring_next(struct live_ring *ring, struct fpga_ring_record *record, uint32_t *skipped)
{
    return live_ring_next_timed(ring, record, skipped, NULL);
}

const char *live_ring_diagnostic(enum live_ring_result result)
{
    switch (result) {
    case LIVE_RING_CONFIGURATION:
        return "invalid or changed ABI 4 ring configuration";
    case LIVE_RING_DISABLED:
        return "FPGA ring disabled during capture";
    case LIVE_RING_WRITER_ERROR:
        return "FPGA writer error";
    case LIVE_RING_CONSUMER_CHANGED:
        return "RPTR changed by another consumer";
    case LIVE_RING_OVERRUN:
        return "invalid producer/consumer distance";
    case LIVE_RING_RESYNC_LIMIT:
        return "ring resynchronization limit reached";
    default:
        return "unexpected ring state";
    }
}
