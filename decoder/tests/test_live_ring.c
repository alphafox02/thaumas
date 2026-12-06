/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _DEFAULT_SOURCE
#include "ddr_copy.h"
#include "decode_worker.h"
#include "feeder.h"
#include "ladder_history.h"
#include "live_ring.h"
#include "offline_decode.h"
#include "status.h"

#include <arpa/inet.h>
#include <assert.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { RING_BYTES = 512 };

enum commit_fault {
    FAULT_NONE,
    FAULT_EPOCH,
    FAULT_WRITER,
    FAULT_DISABLE,
    FAULT_OWNER,
    FAULT_DISTANCE_HIGH,
    FAULT_DISTANCE_LOW
};

static const uint8_t iq[] = {
    0x1d, 0x1d, 0x02, 0x01, 0x06, 0x00, 0x00, 0x03, 0xe8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x00, 0xfe, 0xff, 0x03, 0x00, 0xfc, 0xff, 0x05, 0x00, 0xfa, 0xff, 0x07, 0x00, 0xf8, 0xff,
};

struct mock {
    _Alignas(uint64_t) uint8_t memory[RING_BYTES];
    uint32_t regs[THAUMAS_EPOCH / 4 + 1];
    unsigned publishes;
    size_t bytes_copied;
    size_t restart_after;
    size_t fault_after;
    enum commit_fault fault;
    bool poison, aligned64, allow_bare_publish;
    uint32_t reset_on_publish_wptr; /* nonzero: a soft reset lands just before the next RPTR write */
};

static struct mock setup(uint32_t pointer)
{
    return (struct mock){.regs = {
                             [THAUMAS_ID / 4] = THAUMAS_DEVICE_ID,
                             [THAUMAS_VERSION / 4] = 4,
                             [THAUMAS_CONTROL / 4] = 5,
                             [THAUMAS_BASE / 4] = THAUMAS_RING_BASE,
                             [THAUMAS_MASK / 4] = RING_BYTES - 1,
                             [THAUMAS_RPTR / 4] = pointer,
                             [THAUMAS_WPTR / 4] = pointer,
                             [THAUMAS_EPOCH / 4] = 2,
                         }};
}

static uint32_t mock_read(void *context, enum thaumas_register reg)
{
    struct mock *mock = context;
    if (reg == THAUMAS_WPTR && mock->bytes_copied >= mock->fault_after) {
        switch (mock->fault) {
        case FAULT_EPOCH:
            ++mock->regs[THAUMAS_EPOCH / 4];
            mock->regs[THAUMAS_RPTR / 4] = mock->regs[THAUMAS_WPTR / 4] = 0;
            break;
        case FAULT_WRITER:
            mock->regs[THAUMAS_STATUS / 4] |= 4;
            break;
        case FAULT_DISABLE:
            mock->regs[THAUMAS_CONTROL / 4] &= ~1u;
            break;
        case FAULT_OWNER:
            mock->regs[THAUMAS_RPTR / 4] += 8;
            break;
        case FAULT_DISTANCE_HIGH:
            mock->regs[THAUMAS_WPTR / 4] = mock->regs[THAUMAS_RPTR / 4] + RING_BYTES + 8;
            break;
        case FAULT_DISTANCE_LOW:
            mock->regs[THAUMAS_WPTR / 4] -= 8;
            break;
        case FAULT_NONE:
            break;
        }
        mock->fault = FAULT_NONE;
    }
    return mock->regs[reg / 4];
}

static void mock_copy(void *context, uint32_t offset, uint8_t *to, size_t length)
{
    struct mock *mock = context;
    uint32_t rptr = mock->regs[THAUMAS_RPTR / 4];
    uint32_t available = mock->regs[THAUMAS_WPTR / 4] - rptr;
    assert(offset + length <= RING_BYTES);
    assert(((offset - rptr) & (RING_BYTES - 1)) + length <= available);
    if (mock->aligned64) {
        assert((offset | length) % sizeof(uint64_t) == 0);
        ddr_copy_aligned64(mock->memory + offset, to, length);
    } else {
        ddr_copy_scalar(mock->memory + offset, to, length);
    }
    mock->bytes_copied += length;
    if (mock->restart_after && mock->bytes_copied >= mock->restart_after) {
        ++mock->regs[THAUMAS_EPOCH / 4];
        mock->regs[THAUMAS_RPTR / 4] = mock->regs[THAUMAS_WPTR / 4] = 0;
        mock->restart_after = 0;
    }
}

static void mock_publish(void *context, uint32_t pointer)
{
    struct mock *mock = context;
    if (mock->reset_on_publish_wptr) {
        /* CTRL reset and the ring setup's RPTR = 0, then our write: the core keeps the newest one. */
        ++mock->regs[THAUMAS_EPOCH / 4];
        mock->regs[THAUMAS_WPTR / 4] = mock->reset_on_publish_wptr;
        mock->regs[THAUMAS_RPTR / 4] = pointer;
        mock->reset_on_publish_wptr = 0;
        ++mock->publishes;
        return;
    }
    uint32_t rptr = mock->regs[THAUMAS_RPTR / 4];
    assert(pointer - rptr <= mock->regs[THAUMAS_WPTR / 4] - rptr);
    assert(mock->allow_bare_publish || mock->bytes_copied >= sizeof iq);
    mock->regs[THAUMAS_RPTR / 4] = pointer;
    if (mock->poison)
        memset(mock->memory, 0, sizeof mock->memory);
    ++mock->publishes;
}

static const struct live_ring_io io = {mock_read, mock_copy, mock_publish};

static void put_iq(struct mock *mock, uint32_t pointer)
{
    for (size_t i = 0; i < sizeof iq; ++i)
        mock->memory[(pointer + (uint32_t)i) & (RING_BYTES - 1)] = iq[i];
}

static void test_wrap_and_copy(void)
{
    const uint32_t starts[] = {RING_BYTES - 40, UINT32_MAX - 7};
    for (size_t n = 0; n < sizeof starts / sizeof starts[0]; ++n) {
        uint32_t start = starts[n];
        struct mock mock = setup(start);
        mock.poison = true;
        put_iq(&mock, start);
        mock.regs[THAUMAS_WPTR / 4] = start + (uint32_t)sizeof iq;
        struct live_ring ring;
        assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
        assert(mock.publishes == 0);
        struct fpga_ring_record result;
        uint32_t skipped;
        struct live_ring_timing timing = {0};
        assert(live_ring_next_timed(&ring, &result, &skipped, &timing) == LIVE_RING_RECORD);
        assert(timing.registers.calls == 2 && timing.copy.calls == 2 && timing.parse.calls == 2 &&
               timing.publish.calls == 1);
        assert(mock.publishes == 1 && skipped == 0 && mock.bytes_copied == sizeof iq);
        assert(ring.rptr == start + (uint32_t)sizeof iq);
        assert(result.data.iq.burst_id == 42 && result.data.iq.sample_count == 4);
        assert(result.data.iq.samples[3].i == 7 && result.data.iq.samples[3].q == -8);
        assert(live_ring_next(&ring, &result, &skipped) == LIVE_RING_WAIT);
    }
}

static void test_batch_wrap_partial_tail_and_loss(bool aligned64)
{
    const uint32_t start = UINT32_MAX - 23;
    struct mock mock = setup(start);
    mock.aligned64 = aligned64;
    struct live_ring ring;
    struct live_ring_batch batch;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t at = start + (uint32_t)(i * sizeof iq);
        put_iq(&mock, at);
        mock.memory[(at + 20) & (RING_BYTES - 1)] = (uint8_t)i;
        if (i == 1)
            mock.memory[(at + 7) & (RING_BYTES - 1)] |= FPGA_RING_LOSS;
    }
    mock.regs[THAUMAS_WPTR / 4] = start + (uint32_t)(2 * sizeof iq + 40);
    struct live_ring_timing timing = {0};
    assert(live_ring_read_batch(&ring, &batch, &timing) == LIVE_RING_RECORD);
    assert(batch.count == 2 && mock.publishes == 1 && timing.publish.calls == 1);
    assert(ring.rptr == (uint32_t)(start + 2 * sizeof iq));
    assert(batch.records[0].record.data.iq.chunk_sequence == 0);
    assert(batch.records[1].record.data.iq.chunk_sequence == 1 && batch.records[1].record.data.iq.loss);
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_WAIT);
    assert(batch.count == 0 && mock.publishes == 1);
    mock.regs[THAUMAS_WPTR / 4] = start + (uint32_t)(3 * sizeof iq);
    mock.poison = true;
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_RECORD);
    assert(batch.count == 1 && mock.publishes == 2);
    assert(batch.records[0].record.data.iq.chunk_sequence == 2);
    assert(batch.records[0].record.data.iq.samples[3].i == 7);
}

static void test_batch_limit_and_resync(void)
{
    const uint32_t start = 32, gap = 16;
    struct mock mock = setup(start);
    struct live_ring ring;
    struct live_ring_batch batch;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    for (unsigned i = 0; i <= LIVE_RING_BATCH_LIMIT; ++i)
        put_iq(&mock, start + gap + (uint32_t)i * (uint32_t)sizeof iq + (i ? gap : 0));
    mock.regs[THAUMAS_WPTR / 4] = start + 2 * gap + (LIVE_RING_BATCH_LIMIT + 1) * sizeof iq;
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_RECORD);
    assert(batch.count == 1 && batch.records[0].skipped == gap);
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_RECORD);
    assert(batch.count == LIVE_RING_BATCH_LIMIT && batch.records[0].skipped == gap);
    for (unsigned i = 1; i < batch.count; ++i)
        assert(batch.records[i].skipped == 0);
    assert(mock.publishes == 2 && ring.rptr == mock.regs[THAUMAS_WPTR / 4]);
}

static void test_batch_faults_before_publish(bool aligned64)
{
    const enum live_ring_result expected[] = {
        [FAULT_EPOCH] = LIVE_RING_EPOCH,           [FAULT_WRITER] = LIVE_RING_WRITER_ERROR,
        [FAULT_DISABLE] = LIVE_RING_DISABLED,      [FAULT_OWNER] = LIVE_RING_CONSUMER_CHANGED,
        [FAULT_DISTANCE_HIGH] = LIVE_RING_OVERRUN, [FAULT_DISTANCE_LOW] = LIVE_RING_OVERRUN,
    };
    for (enum commit_fault fault = FAULT_EPOCH; fault <= FAULT_DISTANCE_LOW; ++fault) {
        struct mock mock = setup(32);
        mock.aligned64 = aligned64;
        mock.fault = fault;
        mock.fault_after = 2 * sizeof iq;
        put_iq(&mock, 32);
        put_iq(&mock, 32 + sizeof iq);
        mock.regs[THAUMAS_WPTR / 4] = 32 + 2 * sizeof iq;
        struct live_ring ring;
        struct live_ring_batch batch = {.count = 8};
        assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
        assert(live_ring_read_batch(&ring, &batch, NULL) == expected[fault]);
        assert(mock.bytes_copied == 2 * sizeof iq && !mock.publishes && !batch.count);
        assert(ring.rptr == (fault == FAULT_EPOCH ? 0u : 32u));
    }
}

static void test_partial_and_resync(void)
{
    const uint32_t start = 32, skipped_prefix = 16;
    struct mock mock = setup(start);
    put_iq(&mock, start + skipped_prefix);
    struct live_ring ring;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    struct fpga_ring_record record;
    uint32_t skipped;
    const unsigned published_lengths[] = {7, 19, skipped_prefix + 20, skipped_prefix + 40};
    for (size_t i = 0; i < sizeof published_lengths / sizeof published_lengths[0]; ++i) {
        mock.regs[THAUMAS_WPTR / 4] = start + published_lengths[i];
        mock.bytes_copied = 0;
        assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_WAIT);
        assert(mock.publishes == 0 && ring.rptr == start);
        if (i == 3)
            assert(mock.bytes_copied == 32);
    }
    mock.regs[THAUMAS_WPTR / 4] = start + skipped_prefix + (uint32_t)sizeof iq;
    mock.bytes_copied = 0;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_RECORD);
    assert(skipped == skipped_prefix && mock.publishes == 1);
}

static void test_faults_do_not_publish(void)
{
    struct mock mock = setup(32);
    struct live_ring ring;
    struct fpga_ring_record record;
    uint32_t skipped;
    mock.regs[THAUMAS_VERSION / 4] = 3;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_CONFIGURATION);
    mock.regs[THAUMAS_VERSION / 4] = 4;
    mock.regs[THAUMAS_STATUS / 4] = 4;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WRITER_ERROR);
    mock.regs[THAUMAS_STATUS / 4] = 0;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    mock.regs[THAUMAS_RPTR / 4] += 8;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_CONSUMER_CHANGED);
    mock.regs[THAUMAS_RPTR / 4] = ring.rptr;
    mock.regs[THAUMAS_WPTR / 4] = ring.rptr + RING_BYTES + 1;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_OVERRUN);
    mock.regs[THAUMAS_WPTR / 4] = ring.rptr + RING_BYTES;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_RESYNC_LIMIT);
    assert(mock.publishes == 0);
}

/* A soft reset between the reader's last epoch check and its RPTR write leaves the old-epoch
 * pointer in RPTR: the reader notices after the write, starts the new epoch at its live edge and
 * writes a valid RPTR at once. */
static void test_publish_racing_soft_reset(bool batch)
{
    struct mock mock = setup(64);
    put_iq(&mock, 64);
    mock.regs[THAUMAS_WPTR / 4] = 64 + sizeof iq;
    struct live_ring ring;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    struct live_ring_batch records;
    struct fpga_ring_record record;
    uint32_t skipped;
    mock.reset_on_publish_wptr = sizeof iq; /* one record already written in the new epoch */
    if (batch)
        assert(live_ring_read_batch(&ring, &records, NULL) == LIVE_RING_RECORD && records.count == 1);
    else
        assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_RECORD);
    assert(mock.regs[THAUMAS_RPTR / 4] == 64 + sizeof iq && mock.regs[THAUMAS_EPOCH / 4] == 3);
    assert(ring.publish_raced_reset);
    assert((batch ? live_ring_read_batch(&ring, &records, NULL) : live_ring_next(&ring, &record, &skipped)) ==
           LIVE_RING_EPOCH);
    assert(ring.epoch == 3 && ring.rptr == sizeof iq && mock.regs[THAUMAS_RPTR / 4] == sizeof iq);
    assert(mock.publishes == 2 && ring.reset_race_recoveries == 1 && !ring.publish_raced_reset);
    put_iq(&mock, sizeof iq);
    mock.regs[THAUMAS_WPTR / 4] = 2 * sizeof iq;
    if (batch)
        assert(live_ring_read_batch(&ring, &records, NULL) == LIVE_RING_RECORD && records.count == 1);
    else
        assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_RECORD);
    assert(ring.rptr == 2 * sizeof iq && mock.regs[THAUMAS_RPTR / 4] == 2 * sizeof iq);
}

static void test_restart_discards_copied_record(void)
{
    struct mock mock = setup(32);
    put_iq(&mock, 32);
    mock.regs[THAUMAS_WPTR / 4] = 32 + sizeof iq;
    mock.restart_after = sizeof iq;
    struct live_ring ring;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    struct fpga_ring_record record;
    uint32_t skipped;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_EPOCH);
    assert(mock.publishes == 0 && ring.epoch == 3 && ring.rptr == 0);
    put_iq(&mock, 0);
    mock.regs[THAUMAS_WPTR / 4] = sizeof iq;
    assert(live_ring_next(&ring, &record, &skipped) == LIVE_RING_RECORD);
    assert(mock.publishes == 1 && ring.rptr == sizeof iq);
}

struct saved_ring {
    const uint8_t *bytes;
    uint32_t size, mask, rptr;
    uint64_t publications;
    bool aligned64;
};

static uint32_t saved_read(void *context, enum thaumas_register reg)
{
    const struct saved_ring *saved = context;
    switch (reg) {
    case THAUMAS_ID:
        return THAUMAS_DEVICE_ID;
    case THAUMAS_VERSION:
        return FPGA_RING_ABI_V4;
    case THAUMAS_CONTROL:
        return 1;
    case THAUMAS_MASK:
        return saved->mask;
    case THAUMAS_WPTR:
        return saved->size;
    case THAUMAS_RPTR:
        return saved->rptr;
    default:
        return 0;
    }
}

static void saved_copy(void *context, uint32_t offset, uint8_t *to, size_t length)
{
    const struct saved_ring *saved = context;
    assert(offset <= saved->size && length <= saved->size - offset);
    if (saved->aligned64) {
        assert((offset | length) % sizeof(uint64_t) == 0);
        ddr_copy_aligned64(saved->bytes + offset, to, length);
    } else {
        ddr_copy_scalar(saved->bytes + offset, to, length);
    }
}

static void saved_publish(void *context, uint32_t pointer)
{
    struct saved_ring *saved = context;
    assert(pointer > saved->rptr && pointer <= saved->size);
    saved->rptr = pointer;
    ++saved->publications;
}

static void assert_record_parity(const struct fpga_ring_record *a, const struct fpga_ring_record *b)
{
    assert(a->type == b->type && a->version == b->version && a->length_words == b->length_words && a->slot == b->slot &&
           a->flags == b->flags);
    switch (a->type) {
    case FPGA_RING_IQ:
        assert(a->data.iq.sample_index == b->data.iq.sample_index && a->data.iq.burst_id == b->data.iq.burst_id &&
               a->data.iq.chunk_sequence == b->data.iq.chunk_sequence &&
               a->data.iq.sample_count == b->data.iq.sample_count &&
               a->data.iq.frequency_offset == b->data.iq.frequency_offset &&
               a->data.iq.magnitude_raw == b->data.iq.magnitude_raw && a->data.iq.noise_raw == b->data.iq.noise_raw &&
               a->data.iq.loss == b->data.iq.loss);
        assert(!memcmp(a->data.iq.samples, b->data.iq.samples, a->data.iq.sample_count * sizeof a->data.iq.samples[0]));
        break;
    case FPGA_RING_PPS:
        assert(a->data.pps.adc_sample_index == b->data.pps.adc_sample_index &&
               a->data.pps.edge_count == b->data.pps.edge_count &&
               a->data.pps.capture_epoch == b->data.pps.capture_epoch);
        break;
    case FPGA_RING_HEARTBEAT:
        assert(a->data.heartbeat.capture_index == b->data.heartbeat.capture_index &&
               a->data.heartbeat.capture_epoch == b->data.heartbeat.capture_epoch &&
               a->data.heartbeat.ring_drops == b->data.heartbeat.ring_drops &&
               a->data.heartbeat.health_flags == b->data.heartbeat.health_flags &&
               a->data.heartbeat.busy_count == b->data.heartbeat.busy_count);
        break;
    case FPGA_RING_HINT:
        assert(a->data.hint.frame_start_index == b->data.hint.frame_start_index &&
               a->data.hint.burst_id == b->data.hint.burst_id &&
               a->data.hint.score_numerator == b->data.hint.score_numerator &&
               a->data.hint.score_denominator == b->data.hint.score_denominator &&
               a->data.hint.uplink == b->data.hint.uplink);
        break;
    default:
        assert(0);
    }
}

static void test_saved_parity(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long length = ftell(file);
    assert(length > 0 && length <= (1 << 30) && !fseek(file, 0, SEEK_SET));
    uint8_t *bytes = malloc((size_t)length);
    assert(bytes && fread(bytes, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    uint32_t capacity = RING_BYTES;
    while (capacity < (uint32_t)length)
        capacity *= 2;
    struct saved_ring baseline = {.bytes = bytes, .size = (uint32_t)length, .mask = capacity - 1};
    struct saved_ring batched = baseline;
    batched.aligned64 = true;
    struct live_ring single, multiple;
    const struct live_ring_io saved_io = {saved_read, saved_copy, saved_publish};
    assert(live_ring_attach(&single, &saved_io, &baseline, 64) == LIVE_RING_WAIT);
    assert(live_ring_attach(&multiple, &saved_io, &batched, 64) == LIVE_RING_WAIT);

    unsigned resync = 0, losses = 0;
    struct live_ring_batch batch;
    enum live_ring_result status;
    while ((status = live_ring_read_batch(&multiple, &batch, NULL)) == LIVE_RING_RECORD) {
        assert(batch.count && batch.count <= LIVE_RING_BATCH_LIMIT);
        for (unsigned i = 0; i < batch.count; ++i) {
            const struct live_record_copy *item = &batch.records[i];
            struct fpga_ring_record expected;
            uint32_t skipped;
            assert(live_ring_next(&single, &expected, &skipped) == LIVE_RING_RECORD);
            assert(skipped == item->skipped);
            assert_record_parity(&expected, &item->record);
            resync += skipped;
            losses += expected.type == FPGA_RING_IQ && expected.data.iq.loss;
        }
        assert(single.rptr == multiple.rptr);
    }
    struct fpga_ring_record tail;
    uint32_t skipped;
    assert(status == LIVE_RING_WAIT && !batch.count);
    assert(live_ring_next(&single, &tail, &skipped) == LIVE_RING_WAIT);
    assert(single.rptr == multiple.rptr && single.search_offset == multiple.search_offset);
    printf("%s: %llu records, %llu 64-bit batch publications, %u resync bytes, %u IQ losses, %u tail bytes\n", path,
           (unsigned long long)baseline.publications, (unsigned long long)batched.publications, resync, losses,
           batched.size - batched.rptr);
    free(bytes);
}

struct worker_test {
    unsigned seen, epoch, finished;
};

static void check_worker_record(void *context, const struct fpga_ring_record *record, uint32_t skipped)
{
    struct worker_test *test = context;
    assert(record->data.iq.burst_id == test->seen);
    assert(record->data.iq.loss == (test->seen % 7 == 0));
    assert(skipped == test->seen % 3);
    assert(test->epoch == (test->seen < 301 ? 5 : 6));
    ++test->seen;
}

static void check_worker_epoch(void *context, uint32_t epoch)
{
    struct worker_test *test = context;
    assert(epoch == (test->seen == 0 ? 5 : 6));
    assert(test->seen == 0 || test->seen == 301);
    test->epoch = epoch;
}

static void finish_worker_test(void *context)
{
    struct worker_test *test = context;
    assert(test->seen == 1501);
    ++test->finished;
}

static void test_worker_order_and_shutdown(void)
{
    /* The default queue, a deep queue with a half-depth low-water mark, and a minimal one; pinning to
     * CPU 0 exists on every host. Ordering, barriers and shutdown must be identical. */
    const struct decode_worker_options variants[] = {
        {.blocks = 0, .cpu = -1}, {.blocks = 37, .cpu = 0}, {.blocks = 9, .cpu = -1}};
    for (unsigned v = 0; v < 2 * (sizeof variants / sizeof variants[0]); ++v) {
        unsigned finalize = v & 1;
        struct worker_test test = {0};
        const struct decode_callbacks callbacks = {
            .record = check_worker_record, .epoch = check_worker_epoch, .finish = finish_worker_test};
        struct decode_worker *worker = decode_worker_start(&callbacks, &test, finalize != 0, &variants[v / 2]);
        assert(worker);
        struct decode_worker_sample sample;
        decode_worker_sample(worker, &sample);
        assert(sample.capacity == (variants[v / 2].blocks ? variants[v / 2].blocks : 8));
        decode_worker_epoch(worker, 5);
        for (unsigned i = 0; i < 1501; ++i) {
            if (i == 301)
                decode_worker_epoch(worker, 6);
            if (i == 700) {
                decode_worker_barrier(worker);
                assert(test.seen == 700);
            }
            struct fpga_ring_record record = {.type = FPGA_RING_IQ, .data.iq = {.burst_id = i, .loss = i % 7 == 0}};
            decode_worker_record(worker, &record, i % 3);
        }
        decode_worker_finish(worker, finalize != 0);
        assert(test.seen == 1501 && test.finished == finalize);
        decode_worker_destroy(worker);
    }
}

/* Span cache (live_ring_use_span): the same records as the per-record reader, fewer RPTR updates. */
struct read_log {
    struct live_record_copy records[32];
    unsigned count, publishes, results;
    uint32_t rptr;
};

static void read_layout(uint8_t *span, uint32_t capacity, uint32_t start, bool staged, struct read_log *log)
{
    const uint32_t gap = 16;
    struct mock mock = setup(start);
    uint32_t at = start, end;
    for (unsigned i = 0; i < 8; ++i) {
        if (i == 3)
            at += gap; /* resynchronisation gap */
        put_iq(&mock, at);
        mock.memory[(at + 20) & (RING_BYTES - 1)] = (uint8_t)i;
        mock.memory[(at + 16) & (RING_BYTES - 1)] = (uint8_t)(40 + i);
        if (i == 5)
            mock.memory[(at + 7) & (RING_BYTES - 1)] |= FPGA_RING_LOSS;
        at += (uint32_t)sizeof iq;
    }
    end = at;
    struct live_ring ring;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    if (span)
        live_ring_use_span(&ring, span, capacity);
    /* Optionally publish in stages, the first ending inside a record. */
    const uint32_t stages[] = {start + 2 * (uint32_t)sizeof iq + 20, start + 5 * (uint32_t)sizeof iq, end};
    *log = (struct read_log){0};
    for (size_t k = staged ? 0 : 2; k < 3; ++k) {
        mock.regs[THAUMAS_WPTR / 4] = stages[k];
        struct live_ring_batch batch;
        enum live_ring_result result;
        while ((result = live_ring_read_batch(&ring, &batch, NULL)) == LIVE_RING_RECORD) {
            ++log->results;
            for (unsigned i = 0; i < batch.count; ++i)
                log->records[log->count++] = batch.records[i];
        }
        assert(result == LIVE_RING_WAIT && batch.count == 0);
    }
    log->publishes = mock.publishes;
    log->rptr = ring.rptr;
    assert(ring.rptr == end);
}

static void test_span_matches_record_reader(void)
{
    static uint8_t span[4096];
    const uint32_t starts[] = {32, RING_BYTES - 40, UINT32_MAX - 23};
    const uint32_t capacities[] = {sizeof span, 64, 200};
    for (size_t n = 0; n < sizeof starts / sizeof starts[0]; ++n) {
        for (int staged = 0; staged < 2; ++staged) {
            struct read_log plain, cached;
            read_layout(NULL, 0, starts[n], staged, &plain);
            assert(plain.count == 8);
            for (size_t c = 0; c < sizeof capacities / sizeof capacities[0]; ++c) {
                read_layout(span, capacities[c], starts[n], staged, &cached);
                assert(cached.count == plain.count && cached.rptr == plain.rptr);
                assert(cached.publishes <= plain.publishes);
                for (unsigned i = 0; i < plain.count; ++i) {
                    const struct live_record_copy *a = &plain.records[i], *b = &cached.records[i];
                    assert(a->skipped == b->skipped);
                    assert(a->record.type == b->record.type && a->record.flags == b->record.flags);
                    assert(a->record.data.iq.burst_id == b->record.data.iq.burst_id);
                    assert(a->record.data.iq.chunk_sequence == b->record.data.iq.chunk_sequence);
                    assert(a->record.data.iq.loss == b->record.data.iq.loss);
                    assert(a->record.data.iq.sample_count == b->record.data.iq.sample_count);
                    assert(!memcmp(a->record.data.iq.samples, b->record.data.iq.samples,
                                   a->record.data.iq.sample_count * sizeof a->record.data.iq.samples[0]));
                }
                assert(cached.records[3].skipped == 16 && cached.records[5].record.data.iq.loss);
            }
            /* Unstaged, a large span commits the 3 records before the gap, then the 5 after it. */
            if (!staged) {
                read_layout(span, sizeof span, starts[n], false, &cached);
                assert(cached.publishes == 2 && plain.publishes == 2);
            }
        }
    }
}

static void test_span_faults_and_restart(void)
{
    static uint8_t span[1024];
    const enum live_ring_result expected[] = {
        [FAULT_EPOCH] = LIVE_RING_EPOCH,           [FAULT_WRITER] = LIVE_RING_WRITER_ERROR,
        [FAULT_DISABLE] = LIVE_RING_DISABLED,      [FAULT_OWNER] = LIVE_RING_CONSUMER_CHANGED,
        [FAULT_DISTANCE_HIGH] = LIVE_RING_OVERRUN, [FAULT_DISTANCE_LOW] = LIVE_RING_OVERRUN,
    };
    for (enum commit_fault fault = FAULT_EPOCH; fault <= FAULT_DISTANCE_LOW; ++fault) {
        struct mock mock = setup(32);
        mock.fault = fault;
        mock.fault_after = 2 * sizeof iq;
        put_iq(&mock, 32);
        put_iq(&mock, 32 + sizeof iq);
        mock.regs[THAUMAS_WPTR / 4] = 32 + 2 * sizeof iq;
        struct live_ring ring;
        struct live_ring_batch batch = {.count = 8};
        assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
        live_ring_use_span(&ring, span, sizeof span);
        assert(live_ring_read_batch(&ring, &batch, NULL) == expected[fault]);
        assert(mock.bytes_copied == 2 * sizeof iq && !mock.publishes && !batch.count);
        assert(ring.rptr == (fault == FAULT_EPOCH ? 0u : 32u));
        assert(ring.span == span && (fault != FAULT_EPOCH || ring.span_length == 0));
    }

    /* A restart while copying discards every cached byte: the next record comes from new data. */
    struct mock mock = setup(32);
    put_iq(&mock, 32);
    mock.regs[THAUMAS_WPTR / 4] = 32 + sizeof iq;
    mock.restart_after = sizeof iq;
    struct live_ring ring;
    struct live_ring_batch batch;
    assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
    live_ring_use_span(&ring, span, sizeof span);
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_EPOCH);
    assert(mock.publishes == 0 && ring.epoch == 3 && ring.rptr == 0 && ring.span == span && !ring.span_length);
    put_iq(&mock, 0);
    mock.memory[16] = 43; /* a different burst ID than the stale copy */
    mock.regs[THAUMAS_WPTR / 4] = sizeof iq;
    assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_RECORD);
    assert(batch.count == 1 && batch.records[0].record.data.iq.burst_id == 43 && mock.publishes == 1);
}

/* A span buffer smaller than a full IQ record (160 B) must never be overrun: requests larger than
 * the capacity fall back to a bounded per-record copy. The buffer is genuinely 64 bytes, followed
 * directly by canary bytes. */
static void put_full_iq(struct mock *mock, uint32_t pointer, uint8_t sequence)
{
    uint8_t record[32 + 4 * FPGA_RING_MAX_SAMPLES];
    memcpy(record, iq, 32);
    record[4] = (uint8_t)(sizeof record / 8); /* length in words */
    record[5] = 0;
    record[20] = sequence;
    record[22] = FPGA_RING_MAX_SAMPLES; /* sample count */
    for (size_t i = 32; i < sizeof record; ++i)
        record[i] = (uint8_t)(i * 13 + sequence);
    for (size_t i = 0; i < sizeof record; ++i)
        mock->memory[(pointer + (uint32_t)i) & (RING_BYTES - 1)] = record[i];
}

static void test_span_smaller_than_record(void)
{
    const size_t record = 32 + 4 * FPGA_RING_MAX_SAMPLES;
    const uint32_t starts[] = {32, RING_BYTES - 80};
    for (size_t n = 0; n < sizeof starts / sizeof starts[0]; ++n) {
        struct {
            uint8_t span[64];
            uint8_t canary[256];
        } guarded;
        memset(guarded.canary, 0xcc, sizeof guarded.canary);
        struct live_record_copy plain[2], cached[2];
        for (int use_span = 0; use_span < 2; ++use_span) {
            struct mock mock = setup(starts[n]);
            put_full_iq(&mock, starts[n], 1);
            put_full_iq(&mock, starts[n] + (uint32_t)record, 2);
            mock.regs[THAUMAS_WPTR / 4] = starts[n] + 2 * (uint32_t)record;
            struct live_ring ring;
            assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
            if (use_span)
                live_ring_use_span(&ring, guarded.span, sizeof guarded.span);
            struct live_ring_batch batch;
            assert(live_ring_read_batch(&ring, &batch, NULL) == LIVE_RING_RECORD);
            assert(batch.count == 2 && ring.rptr == starts[n] + 2 * (uint32_t)record);
            memcpy(use_span ? cached : plain, batch.records, sizeof plain);
        }
        for (size_t i = 0; i < sizeof guarded.canary; ++i)
            assert(guarded.canary[i] == 0xcc);
        for (int i = 0; i < 2; ++i) {
            assert(cached[i].record.data.iq.sample_count == FPGA_RING_MAX_SAMPLES);
            assert(cached[i].record.data.iq.chunk_sequence == plain[i].record.data.iq.chunk_sequence);
            assert(!memcmp(cached[i].record.data.iq.samples, plain[i].record.data.iq.samples,
                           sizeof plain[i].record.data.iq.samples));
        }
    }
}

/* Live-edge takeover: RPTR jumps to WPTR, the record straddling WPTR is resynchronised as startup
 * (not as an in-stream skip), and the first new record follows. Checked at both wraps, with and
 * without the span cache, against a drain of the same ring. */
static void test_live_edge_takeover(void)
{
    static uint8_t span[1024];
    const uint32_t record = sizeof iq, half = 24, gap = 16;
    const uint32_t edges[] = {200, RING_BYTES - 8, UINT32_MAX - 15};
    for (size_t n = 0; n < sizeof edges / sizeof edges[0]; ++n) {
        for (int use_span = 0; use_span < 2; ++use_span) {
            for (int drain = 0; drain < 2; ++drain) {
                const uint32_t edge = edges[n], start = edge - half - 2 * record;
                struct mock mock = setup(start);
                mock.allow_bare_publish = true;
                /* Backlog: two stale records, then one straddling the takeover WPTR. */
                for (unsigned i = 0; i < 3; ++i) {
                    uint32_t at = start + i * record;
                    put_iq(&mock, at);
                    mock.memory[(at + 16) & (RING_BYTES - 1)] = (uint8_t)(10 + i);
                }
                const uint32_t first_new = edge + half, later = first_new + record + gap;
                put_iq(&mock, first_new);
                mock.memory[(first_new + 16) & (RING_BYTES - 1)] = 77;
                put_iq(&mock, later);
                mock.memory[(later + 16) & (RING_BYTES - 1)] = 78;
                mock.regs[THAUMAS_WPTR / 4] = edge;
                struct live_ring ring;
                assert(live_ring_attach(&ring, &io, &mock, 64) == LIVE_RING_WAIT);
                if (use_span)
                    live_ring_use_span(&ring, span, sizeof span);
                if (!drain) {
                    uint32_t skipped = 0;
                    assert(live_ring_take_live_edge(&ring, &skipped) == LIVE_RING_WAIT);
                    assert(skipped == half + 2 * record && ring.rptr == edge);
                    assert(mock.regs[THAUMAS_RPTR / 4] == edge && mock.publishes == 1);
                }
                mock.regs[THAUMAS_WPTR / 4] = later + record;
                struct live_ring_batch batch;
                struct live_record_copy got[8];
                unsigned count = 0;
                enum live_ring_result result;
                while ((result = live_ring_read_batch(&ring, &batch, NULL)) == LIVE_RING_RECORD)
                    for (unsigned i = 0; i < batch.count; ++i)
                        got[count++] = batch.records[i];
                assert(result == LIVE_RING_WAIT && ring.rptr == later + record);
                if (drain) {
                    /* All three backlog records, the first new one, then the later one after a gap. */
                    assert(count == 5 && got[0].record.data.iq.burst_id == 10 && got[2].record.data.iq.burst_id == 12);
                    assert(got[3].record.data.iq.burst_id == 77 && got[3].skipped == 0);
                    assert(ring.startup_resync_bytes == 0 && !ring.startup_resync);
                } else {
                    /* The straddling record's tail is startup resynchronisation; the gap later is not. */
                    assert(count == 2 && got[0].record.data.iq.burst_id == 77 && got[0].skipped == 0);
                    assert(ring.startup_resync_bytes == half && !ring.startup_resync);
                }
                assert(got[count - 1].record.data.iq.burst_id == 78 && got[count - 1].skipped == gap);
            }
        }
    }
}

/* A TCP peer that closes (FIN) between two lines: the second line must count as a send error and
 * a drop, not as sent. */
static void test_feeder_detects_peer_close(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    assert(listener >= 0);
    assert(bind(listener, (struct sockaddr *)&address, sizeof address) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    struct feeder_config config = {.count = 1, .cpu = -1};
    config.endpoints[0].kind = FEED_TOOLKIT_TCP;
    strcpy(config.endpoints[0].host, "127.0.0.1");
    config.endpoints[0].port = ntohs(address.sin_port);
    struct feeder *feeder = feeder_start(&config);
    assert(feeder);
    struct feed_block block = {.block_end = true,
                               .mode = '2',
                               .block_id = 'A',
                               .ack = '!',
                               .tail = "N1",
                               .label = "H1",
                               .text = "X",
                               .text_length = 1,
                               .freq_hz = 1.62e9};
    feeder_block(feeder, &block);
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    assert(poll(&ready, 1, 10000) == 1);
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    char line[2048];
    size_t got = 0;
    while (!memchr(line, '\n', got)) {
        ready = (struct pollfd){.fd = peer, .events = POLLIN};
        assert(poll(&ready, 1, 10000) == 1);
        ssize_t n = recv(peer, line + got, sizeof line - got, 0);
        assert(n > 0);
        got += (size_t)n;
    }
    const struct timespec settle = {.tv_nsec = 200000000};
    nanosleep(&settle, NULL);
    struct feed_stats stats;
    uint64_t queue_dropped = 1;
    assert(feeder_snapshot(feeder, &stats, 1, &queue_dropped) == 1);
    assert(stats.connected == 1 && stats.sent == 1 && stats.dropped == 0 && queue_dropped == 0);
    assert(strcmp(stats.kind, "tcp") == 0 && strncmp(stats.target, "127.0.0.1:", 10) == 0);
    close(peer);
    close(listener);
    nanosleep(&settle, NULL);
    block.block_id = 'B';
    feeder_block(feeder, &block);
    nanosleep(&settle, NULL);
    assert(feeder_snapshot(feeder, &stats, 1, NULL) == 1);
    assert(stats.connected == 0 && stats.sent == 1 && stats.dropped == 1 && stats.errors == 1);
    char *text = NULL;
    size_t length = 0;
    FILE *summary = open_memstream(&text, &length);
    assert(summary);
    feeder_stop(feeder, "test", summary);
    feeder_free(feeder);
    fclose(summary);
    if (!strstr(text, "feed_sent=1 feed_send_errors=1 feed_reconnects=0 feed_dropped=1 ")) {
        fprintf(stderr, "feeder peer close: %s", text);
        abort();
    }
    free(text);
}

static int accept_within(int listener, int ms)
{
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    if (poll(&ready, 1, ms) != 1)
        return -1;
    return accept(listener, NULL, NULL);
}

static bool wait_for_stats(struct feeder *feeder, struct feed_stats *stats, int connected, uint64_t errors, int ms)
{
    const struct timespec step = {.tv_nsec = 50000000};
    for (int waited = 0; waited <= ms; waited += 50) {
        assert(feeder_snapshot(feeder, stats, 1, NULL) == 1);
        if (stats->connected == connected && stats->errors == errors)
            return true;
        nanosleep(&step, NULL);
    }
    return false;
}

static struct feeder *tcp_feeder_retry(uint16_t port, FILE *log, unsigned retry_seconds)
{
    struct feeder_config config = {.count = 1, .cpu = -1, .log = log, .retry_seconds = retry_seconds};
    config.endpoints[0].kind = FEED_TOOLKIT_TCP;
    strcpy(config.endpoints[0].host, "127.0.0.1");
    config.endpoints[0].port = port;
    struct feeder *feeder = feeder_start(&config);
    assert(feeder);
    return feeder;
}

static struct feeder *tcp_feeder(uint16_t port, FILE *log)
{
    return tcp_feeder_retry(port, log, 0);
}

/* The feeder connects at start without waiting for a block, notices a peer close while idle, and
 * reconnects on its own timer (10 s after the last attempt), each logged once. */
static void test_feeder_connects_and_reconnects_while_idle(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    assert(listener >= 0);
    assert(bind(listener, (struct sockaddr *)&address, sizeof address) == 0 && listen(listener, 2) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    char *log = NULL;
    size_t log_length = 0;
    FILE *log_stream = open_memstream(&log, &log_length);
    assert(log_stream);
    struct feeder *feeder = tcp_feeder(ntohs(address.sin_port), log_stream);
    int peer = accept_within(listener, 3000);
    assert(peer >= 0);
    struct feed_stats stats;
    assert(wait_for_stats(feeder, &stats, 1, 0, 2000));
    close(peer);
    assert(wait_for_stats(feeder, &stats, 0, 1, 3000)); /* noticed at the next tick, no block lost */
    peer = accept_within(listener, 12000);
    assert(peer >= 0);
    assert(wait_for_stats(feeder, &stats, 1, 1, 2000));
    assert(stats.reconnects == 1 && stats.dropped == 0 && stats.sent == 0);
    char *summary_text = NULL;
    size_t length = 0;
    FILE *summary = open_memstream(&summary_text, &length);
    assert(summary);
    feeder_stop(feeder, "test", summary);
    feeder_free(feeder);
    fclose(summary);
    fclose(log_stream);
    char expected[128];
    snprintf(expected, sizeof expected, "feed: tcp:127.0.0.1:%u connected\n", (unsigned)ntohs(address.sin_port));
    if (!strstr(log, expected) || !strstr(log, " connection lost (closed by the peer); retrying every 10 s") ||
        !strstr(log, " down (lost: closed by the peer; 0 failed attempts; 0 blocks dropped meanwhile)\n") ||
        !strstr(summary_text, "feed_connect_failures=0\n")) {
        fprintf(stderr, "feeder idle reconnect:\n%s%s", log, summary_text);
        abort();
    }
    free(log);
    free(summary_text);
    close(peer);
    close(listener);
}

/* A refused first connect is logged once with its reason; blocks meanwhile are dropped at once; the
 * timer connects once the peer listens, and the recovery line counts the drops. */
static void test_feeder_logs_refused_connect(void)
{
    int probe = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    assert(probe >= 0 && setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);
    assert(bind(probe, (struct sockaddr *)&address, sizeof address) == 0);
    assert(getsockname(probe, (struct sockaddr *)&address, &size) == 0);
    /* Bound, not listening: connects are refused until listen(). */
    char *log = NULL;
    size_t log_length = 0;
    FILE *log_stream = open_memstream(&log, &log_length);
    assert(log_stream);
    struct feeder *feeder = tcp_feeder(ntohs(address.sin_port), log_stream);
    struct feed_stats stats;
    const struct timespec settle = {.tv_nsec = 300000000};
    nanosleep(&settle, NULL);
    struct feed_block block = {.block_end = true,
                               .mode = '2',
                               .block_id = 'A',
                               .ack = '!',
                               .tail = "N1",
                               .label = "H1",
                               .text = "X",
                               .text_length = 1,
                               .freq_hz = 1.62e9};
    feeder_block(feeder, &block);
    feeder_block(feeder, &block);
    nanosleep(&settle, NULL);
    assert(feeder_snapshot(feeder, &stats, 1, NULL) == 1);
    assert(stats.connected == 0 && stats.dropped == 2 && stats.sent == 0);
    assert(listen(probe, 1) == 0);
    int peer = accept_within(probe, 12000);
    assert(peer >= 0);
    assert(wait_for_stats(feeder, &stats, 1, 0, 2000));
    assert(stats.reconnects == 0); /* the first connection */
    char *summary_text = NULL;
    size_t length = 0;
    FILE *summary = open_memstream(&summary_text, &length);
    assert(summary);
    feeder_stop(feeder, "test", summary);
    feeder_free(feeder);
    fclose(summary);
    fclose(log_stream);
    char first_connect[64]; /* the plain line is only for a first connect without failures */
    snprintf(first_connect, sizeof first_connect, ":%u connected\n", (unsigned)ntohs(address.sin_port));
    if (!strstr(log, " connect failed (connect: Connection refused); retrying every 10 s, blocks are dropped") ||
        !strstr(log, " down (1 failed attempt, first: connect: Connection refused; 2 blocks dropped meanwhile)\n") ||
        strstr(log, first_connect) ||
        !strstr(summary_text, "feed_dropped=2 feed_held_no_time=0 feed_connect_failures=1\n")) {
        fprintf(stderr, "feeder refused connect:\n%s%s", log, summary_text);
        abort();
    }
    free(log);
    free(summary_text);
    close(peer);
    close(probe);
}

/* A connection lost, then a reconnect refused: the line when it is back names the loss and the first
 * failed reconnect's own reason (1 s retries here, 10 s on a board). */
static void test_feeder_logs_lost_then_refused(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    assert(listener >= 0 && setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);
    assert(bind(listener, (struct sockaddr *)&address, sizeof address) == 0 && listen(listener, 2) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    char *log = NULL;
    size_t log_length = 0;
    FILE *log_stream = open_memstream(&log, &log_length);
    assert(log_stream);
    struct feeder *feeder = tcp_feeder_retry(ntohs(address.sin_port), log_stream, 1);
    int peer = accept_within(listener, 3000);
    assert(peer >= 0);
    struct feed_stats stats;
    assert(wait_for_stats(feeder, &stats, 1, 0, 2000));
    /* Close the connection and stop listening: the port stays bound, so reconnects are refused. */
    close(peer);
    close(listener);
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    assert(probe >= 0 && setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0);
    assert(bind(probe, (struct sockaddr *)&address, sizeof address) == 0);
    assert(wait_for_stats(feeder, &stats, 0, 1, 3000));
    const struct timespec refused = {.tv_sec = 2, .tv_nsec = 500000000}; /* at least one retry */
    nanosleep(&refused, NULL);
    assert(listen(probe, 1) == 0);
    peer = accept_within(probe, 5000);
    assert(peer >= 0);
    assert(wait_for_stats(feeder, &stats, 1, 1, 2000));
    assert(stats.reconnects == 1 && stats.dropped == 0 && stats.sent == 0);
    char *summary_text = NULL;
    size_t length = 0;
    FILE *summary = open_memstream(&summary_text, &length);
    assert(summary);
    feeder_stop(feeder, "test", summary);
    feeder_free(feeder);
    fclose(summary);
    fclose(log_stream);
    if (!strstr(log, " connection lost (closed by the peer); retrying every 1 s, blocks are dropped") ||
        strstr(log, " reconnect failed ") || !strstr(log, " down (lost: closed by the peer; ") ||
        !strstr(log, ", first: connect: Connection refused; 0 blocks dropped meanwhile)\n") ||
        strstr(summary_text, "feed_connect_failures=0\n")) {
        fprintf(stderr, "feeder lost then refused:\n%s%s", log, summary_text);
        abort();
    }
    free(log);
    free(summary_text);
    close(peer);
    close(probe);
}

struct slow_peer {
    int listener;
    volatile bool stop;
};

/* Accepts one connection and reads 1 KiB every 50 ms: sends keep making progress, slowly. */
static void *slow_peer_run(void *data)
{
    struct slow_peer *peer = data;
    struct pollfd ready = {.fd = peer->listener, .events = POLLIN};
    assert(poll(&ready, 1, 10000) == 1);
    int fd = accept(peer->listener, NULL, NULL);
    assert(fd >= 0);
    char scratch[1024];
    const struct timespec pause = {.tv_nsec = 50000000};
    while (!peer->stop) {
        if (recv(fd, scratch, sizeof scratch, MSG_DONTWAIT) == 0)
            break;
        nanosleep(&pause, NULL);
    }
    close(fd);
    return NULL;
}

/* A slow peer cannot hold the exit: the queue drains for FEED_STOP_DRAIN_MS, the rest is dropped. */
static void test_feeder_stop_deadline(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int small = 4096;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    assert(listener >= 0 && setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &small, sizeof small) == 0);
    assert(bind(listener, (struct sockaddr *)&address, sizeof address) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    struct slow_peer peer = {.listener = listener};
    pthread_t thread;
    assert(pthread_create(&thread, NULL, slow_peer_run, &peer) == 0);
    enum { MESSAGES = 200, TEXT = 16384 };
    struct feeder_config config = {.count = 1, .cpu = -1, .queue = MESSAGES};
    config.endpoints[0].kind = FEED_TOOLKIT_TCP;
    strcpy(config.endpoints[0].host, "127.0.0.1");
    config.endpoints[0].port = ntohs(address.sin_port);
    struct feeder *feeder = feeder_start(&config);
    assert(feeder);
    static char text[TEXT];
    memset(text, 'X', sizeof text);
    struct feed_block block = {.block_end = true,
                               .mode = '2',
                               .block_id = 'A',
                               .ack = '!',
                               .tail = "N1",
                               .label = "H1",
                               .text = text,
                               .text_length = sizeof text,
                               .freq_hz = 1.62e9};
    for (unsigned i = 0; i < MESSAGES; ++i)
        feeder_block(feeder, &block);
    struct timespec started, ended;
    clock_gettime(CLOCK_MONOTONIC, &started);
    char *summary_text = NULL;
    size_t length = 0;
    FILE *summary = open_memstream(&summary_text, &length);
    assert(summary);
    feeder_stop(feeder, "test", summary);
    clock_gettime(CLOCK_MONOTONIC, &ended);
    struct feed_stats stats;
    assert(feeder_snapshot(feeder, &stats, 1, NULL) == 1);
    feeder_free(feeder);
    fclose(summary);
    double seconds = (double)(ended.tv_sec - started.tv_sec) + (double)(ended.tv_nsec - started.tv_nsec) / 1e9;
    if (seconds > FEED_STOP_DRAIN_MS / 1000.0 + 2.5 || stats.dropped == 0 || stats.sent + stats.dropped != MESSAGES) {
        fprintf(stderr, "feeder stop deadline: %.1f s, sent %" PRIu64 " dropped %" PRIu64 "\n%s", seconds, stats.sent,
                stats.dropped, summary_text);
        abort();
    }
    free(summary_text);
    peer.stop = true;
    assert(pthread_join(thread, NULL) == 0);
    close(listener);
}

struct status_mock {
    uint32_t wptr, rptr;
    unsigned drops_reads;
};

/* Right after each WPTR read the producer writes 4 KiB and the reader consumes everything, so RPTR
 * read after WPTR would be past it. The drop counter restarts at the third read (a soft reset):
 * 100, 103, 2, 2, ... */
static uint32_t status_mock_read(void *context, unsigned offset)
{
    struct status_mock *m = context;
    static const uint32_t drops[] = {100, 103, 2};
    switch (offset) {
    case 0x18: {
        uint32_t wptr = m->wptr;
        m->wptr += 4096;
        m->rptr = m->wptr;
        return wptr;
    }
    case 0x1c:
        return m->rptr;
    case 0x34:
        return drops[m->drops_reads < 3 ? m->drops_reads++ : 2];
    default:
        return 7; /* busy: unchanged */
    }
}

/* Status files: a consistent backlog while the reader moves, ring drops summed across a counter
 * restart, and temporary files never followed through a symbolic link. */
static void test_status_registers_and_files(void)
{
    const char *tmp = getenv("TMPDIR");
    char directory[256], path[300], target[300];
    snprintf(directory, sizeof directory, "%s/status-test-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    assert(mkdtemp(directory));
    snprintf(target, sizeof target, "%s/target", directory);
    FILE *f = fopen(target, "w");
    assert(f && fputs("keep\n", f) >= 0 && fclose(f) == 0);
    snprintf(path, sizeof path, "%s/iri_frames.txt.tmp", directory);
    assert(symlink(target, path) == 0);
    struct status *status = status_start(directory, -1);
    assert(status);
    struct status_mock mock = {.wptr = 100000, .rptr = 100000};
    const struct status_registers registers = {.read = status_mock_read,
                                               .context = &mock,
                                               .wptr = 0x18,
                                               .rptr = 0x1c,
                                               .drops = 0x34,
                                               .busy = 0x68,
                                               .ring_bytes = 32 * 1024 * 1024};
    status_set_registers(status, &registers);
    const struct timespec wait = {.tv_sec = 2, .tv_nsec = 300000000};
    nanosleep(&wait, NULL);
    status_stop(status, "test");
    assert(mock.drops_reads == 3);
    snprintf(path, sizeof path, "%s/iri_status.json", directory);
    char json[4096] = "";
    f = fopen(path, "r");
    assert(f && fread(json, 1, sizeof json - 1, f) > 0 && fclose(f) == 0);
    if (!strstr(json, "\"d\":5,") || !strstr(json, "\"backlog_pct\":0.0,")) {
        fprintf(stderr, "status registers: %s\n", json);
        abort();
    }
    char kept[16] = "";
    f = fopen(target, "r");
    assert(f && fgets(kept, sizeof kept, f) && fclose(f) == 0 && strcmp(kept, "keep\n") == 0);
    const char *names[] = {"iri_status.txt", "iri_status.json", "iri_acars.txt", "iri_frames.txt.tmp", "target"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        snprintf(path, sizeof path, "%s/%s", directory, names[i]);
        assert(unlink(path) == 0);
    }
    assert(rmdir(directory) == 0);
}

/* Feed sockets: dead-peer detection options. */
static void test_feeder_tcp_socket_options(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(feeder_tune_tcp_socket(fd));
    struct {
        int level, name, want;
    } options[] = {
        {IPPROTO_TCP, TCP_NODELAY, 1},
        {IPPROTO_TCP, TCP_USER_TIMEOUT, FEED_TCP_USER_TIMEOUT_MS},
        {SOL_SOCKET, SO_KEEPALIVE, 1},
        {IPPROTO_TCP, TCP_KEEPIDLE, FEED_KEEPALIVE_IDLE_S},
        {IPPROTO_TCP, TCP_KEEPINTVL, FEED_KEEPALIVE_INTERVAL_S},
        {IPPROTO_TCP, TCP_KEEPCNT, FEED_KEEPALIVE_COUNT},
    };
    for (size_t i = 0; i < sizeof options / sizeof options[0]; ++i) {
        int value = -1;
        socklen_t size = sizeof value;
        assert(getsockopt(fd, options[i].level, options[i].name, &value, &size) == 0);
        if (options[i].name == TCP_NODELAY || options[i].name == SO_KEEPALIVE)
            value = value != 0;
        if (value != options[i].want) {
            fprintf(stderr, "feed socket option %zu: %d, want %d\n", i, value, options[i].want);
            abort();
        }
    }
    struct timeval timeout = {0};
    socklen_t size = sizeof timeout;
    assert(getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, &size) == 0 && timeout.tv_sec == 2);
    static_assert(FEED_TCP_USER_TIMEOUT_MS == 30000 && FEED_KEEPALIVE_IDLE_S == 60 && FEED_KEEPALIVE_INTERVAL_S == 10 &&
                      FEED_KEEPALIVE_COUNT == 3,
                  "feed socket options");
    close(fd);
}

/* The exit summary stays bounded over a month of uptime: the latest hour of timeline, the latest
 * 4096 step-down delays for the percentiles, and whole-run counts and maximum. */
static void test_ladder_history_bounded(void)
{
    static struct ladder_history history;
    const uint64_t second = UINT64_C(1000000000), month = UINT64_C(30) * 86400;
    ladder_history_latency(&history, 900 * UINT64_C(1000000)); /* the run's maximum, long out of the window */
    for (uint64_t i = 1; i < 100000; ++i)
        ladder_history_latency(&history, (i < 100000 - LADDER_LATENCY_WINDOW ? 50 : i % 2 ? 2 : 4) * UINT64_C(1000000));
    ladder_history_seconds(&history, month * second - 1, 2);   /* 2591999 whole seconds at level 2 */
    ladder_history_seconds(&history, month * second + 999, 0); /* the last one at level 0 */
    char *text = NULL;
    size_t size = 0;
    FILE *out = open_memstream(&text, &size);
    assert(out);
    ladder_history_write(&history, "live", 7, out);
    assert(fclose(out) == 0);
    const char *want = "live: ladder_step_downs=7 ladder_step_down_latency_samples=100000"
                       " ladder_step_down_latency_ms_p50=2.0 ladder_step_down_latency_ms_p99=4.0"
                       " ladder_step_down_latency_ms_max=900.0 ladder_step_down_latency_window=4096"
                       " ladder_timeline_first_second=2588400\nlive: ladder_timeline_per_second=";
    assert(strncmp(text, want, strlen(want)) == 0);
    const char *timeline = text + strlen(want);
    assert(strlen(timeline) == LADDER_TIMELINE_SECONDS + 1 && timeline[LADDER_TIMELINE_SECONDS] == '\n');
    for (unsigned i = 0; i + 1 < LADDER_TIMELINE_SECONDS; ++i)
        assert(timeline[i] == '2');
    assert(timeline[LADDER_TIMELINE_SECONDS - 1] == '0');
    free(text);

    /* A short run prints its whole timeline from second 0. */
    static struct ladder_history short_run;
    ladder_history_seconds(&short_run, 3 * second, 1);
    out = open_memstream(&text, &size);
    assert(out);
    ladder_history_write(&short_run, "live", 0, out);
    assert(fclose(out) == 0);
    assert(strstr(text, " ladder_step_down_latency_samples=0 ") && strstr(text, " ladder_timeline_first_second=0\n") &&
           strstr(text, "ladder_timeline_per_second=111\n"));
    free(text);
}

/* A downlink fragment of MESSAGE (bytes FIRST to FIRST + LENGTH), SLOTS slots after BASE. */
static void feed_piece(struct sbd_reassembly *state, const uint8_t *message, size_t first, size_t length, uint64_t base,
                       uint64_t slots, double carrier_hz, bool more)
{
    unsigned sequence = (unsigned)(first / IDA_PAYLOAD_BYTES) & 7u;
    struct ida_fragment fragment = {
        .header = 0x20000u | (more ? 1u : 0u) << 16 | sequence << 12 | (uint32_t)length << 4,
        .length = length,
        .sequence = sequence,
        .continuation = more,
    };
    memcpy(fragment.payload, message + first, length);
    struct ida_origin origin = {.sync_index = base + slots * 1125000, .epoch = 7, .carrier_offset_hz = carrier_hz};
    consume_ida_fragment(state, &fragment, &origin, 0, NULL, true);
}

/* Downlink SBD envelope announcing DATA bytes, then a byte pattern. */
static size_t make_sbd(uint8_t *message, uint8_t data, uint8_t fill)
{
    const uint8_t envelope[] = {0x76, 0x08, 0x26, 0, 0, 1, 0, 0, 0, 0x10, data, 1};
    memcpy(message, envelope, sizeof envelope);
    memset(message + sizeof envelope, fill, data);
    return sizeof envelope + data;
}

static void test_fragment_spacing(void)
{
    const uint64_t second = 12500000;
    uint8_t one[SBD_MESSAGE_BYTES], two[SBD_MESSAGE_BYTES], long_message[SBD_MESSAGE_BYTES];
    size_t one_length = make_sbd(one, 28, 0x41), two_length = make_sbd(two, 28, 0x42);
    struct sbd_reassembly state = {0};
    int stdout_copy = dup(STDOUT_FILENO);
    assert(stdout_copy >= 0 && freopen("/dev/null", "w", stdout)); /* sbd_only prints the messages */

    /* Two messages start in one slot on one carrier: a second piece equally close to both is ambiguous. */
    feed_piece(&state, one, 0, 20, 10 * second, 0, 0, true);
    feed_piece(&state, two, 0, 20, 10 * second, 0, 500, true);
    feed_piece(&state, one, 20, one_length - 20, 10 * second, 2, 0, false);
    assert(state.transport_rejected == 1 && state.completed == 0);

    /* Pieces 16 slots apart join; 17 slots apart the message has expired. */
    feed_piece(&state, one, 0, 20, 20 * second, 0, 0, true);
    feed_piece(&state, one, 20, one_length - 20, 20 * second, 16, 0, false);
    assert(state.completed == 1 && state.fragments_after_gap == 1);
    feed_piece(&state, two, 0, 20, 30 * second, 0, 0, true);
    feed_piece(&state, two, 20, two_length - 20, 30 * second, 17, 0, false);
    assert(state.completed == 1 && state.expired == 1);

    /* A long message waits for its ninth piece (sequence 0 again) when another message starts on
     * its carrier 3 slots later: the start opens its own message, and both complete. */
    size_t long_length = make_sbd(long_message, 160, 0x43);
    for (size_t at = 0; at < 8 * (size_t)IDA_PAYLOAD_BYTES; at += IDA_PAYLOAD_BYTES)
        feed_piece(&state, long_message, at, 20, 40 * second, at / IDA_PAYLOAD_BYTES, 0, true);
    feed_piece(&state, one, 0, 20, 40 * second, 10, 0, true);
    feed_piece(&state, long_message, 160, long_length - 160, 40 * second, 11, 0, false);
    feed_piece(&state, one, 20, one_length - 20, 40 * second, 12, 0, false);
    assert(state.completed == 3 && state.transport_rejected == 1 && state.fragments_after_gap == 3);

    /* Crossed messages of different lengths: each last piece goes to the message it fits, not the closer one. */
    uint8_t short_message[SBD_MESSAGE_BYTES];
    size_t short_length = make_sbd(short_message, 20, 0x44);
    feed_piece(&state, one, 0, 20, 50 * second, 0, 0, true);
    feed_piece(&state, short_message, 0, 20, 50 * second, 1, 0, true);
    feed_piece(&state, one, 20, one_length - 20, 50 * second, 2, 0, false);
    feed_piece(&state, short_message, 20, short_length - 20, 50 * second, 3, 0, false);
    assert(state.completed == 5 && state.transport_rejected == 1);
    release_sbd(&state);

    /* A full table: a message waiting over a slot makes room for a new one; fresher ones do not. */
    struct sbd_reassembly full = {0};
    const size_t slots = sizeof full.pending / sizeof full.pending[0];
    for (size_t i = 0; i < slots; ++i)
        feed_piece(&full, one, 0, 20, 60 * second, 0, 5000.0 * (double)i, true);
    feed_piece(&full, two, 0, 20, 60 * second, 1, -5000, true);
    assert(full.overflow == 1 && full.expired == 0);
    feed_piece(&full, two, 0, 20, 60 * second, 2, -5000, true);
    assert(full.overflow == 1 && full.expired == 1);
    feed_piece(&full, two, 20, two_length - 20, 60 * second, 4, -5000, false);
    assert(full.completed == 1);

    fflush(stdout);
    assert(dup2(stdout_copy, STDOUT_FILENO) == STDOUT_FILENO && close(stdout_copy) == 0);
    release_sbd(&full);
}

int main(int argc, char **argv)
{
    test_wrap_and_copy();
    test_partial_and_resync();
    test_faults_do_not_publish();
    test_restart_discards_copied_record();
    test_publish_racing_soft_reset(false);
    test_publish_racing_soft_reset(true);
    test_span_matches_record_reader();
    test_span_faults_and_restart();
    test_span_smaller_than_record();
    test_live_edge_takeover();
    test_batch_wrap_partial_tail_and_loss(false);
    test_batch_wrap_partial_tail_and_loss(true);
    test_batch_limit_and_resync();
    test_batch_faults_before_publish(false);
    test_batch_faults_before_publish(true);
    test_worker_order_and_shutdown();
    test_feeder_detects_peer_close();
    test_feeder_connects_and_reconnects_while_idle();
    test_feeder_logs_refused_connect();
    test_feeder_logs_lost_then_refused();
    test_feeder_tcp_socket_options();
    test_feeder_stop_deadline();
    test_status_registers_and_files();
    test_ladder_history_bounded();
    test_fragment_spacing();
    for (int i = 1; i < argc; ++i)
        test_saved_parity(argv[i]);
    puts("live ring mock tests passed");
    return 0;
}
