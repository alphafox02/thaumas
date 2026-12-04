/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _POSIX_C_SOURCE   200809L
#define _FILE_OFFSET_BITS 64

#include "ddr_copy.h"
#include "live_device.h"
#include "live_ring.h"
#include "stage_timing.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct mapped_device {
    volatile uint32_t *registers;
    const volatile uint8_t *memory;
};

static uint32_t device_read(void *context, enum thaumas_register reg)
{
    const struct mapped_device *device = context;
    uint32_t value = device->registers[reg / sizeof(uint32_t)];
    atomic_thread_fence(memory_order_seq_cst);
    return value;
}

uint32_t live_device_read_register(void *device, unsigned offset)
{
    return device_read(device, (enum thaumas_register)offset);
}

static int64_t realtime_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

bool live_device_sample_clock(void *device, uint64_t *sample_index, int64_t *wall_ns)
{
    /* A few tries: a read pair interrupted for more than 50 us is not a good anchor. */
    for (int attempt = 0; attempt < 4; ++attempt) {
        int64_t before = realtime_ns();
        uint32_t high = device_read(device, THAUMAS_SAMPLE_IDX_HI);
        uint32_t low = device_read(device, THAUMAS_SAMPLE_IDX_LO);
        uint32_t again = device_read(device, THAUMAS_SAMPLE_IDX_HI);
        int64_t after = realtime_ns();
        if (high != again || after - before > 50000 || after < before)
            continue;
        *sample_index = (uint64_t)high << 32 | low;
        *wall_ns = before + (after - before) / 2;
        return true;
    }
    return false;
}

static void device_copy32(void *context, uint32_t offset, uint8_t *to, size_t length)
{
    const struct mapped_device *device = context;
    ddr_copy_scalar(device->memory + offset, to, length);
}

static void device_copy64(void *context, uint32_t offset, uint8_t *to, size_t length)
{
    const struct mapped_device *device = context;
    ddr_copy_aligned64(device->memory + offset, to, length);
}

static void device_copy_memcpy(void *context, uint32_t offset, uint8_t *to, size_t length)
{
    const struct mapped_device *device = context;
    /* The ring is outside Linux RAM and mapped uncached; memcpy issues burst loads (measured
     * 69 MB/s per span against 35 MB/s for the volatile word loop on the Pluto). Sources are
     * 8-byte aligned ring offsets and lengths are multiples of 8 in span mode. */
    memcpy(to, (const void *)(device->memory + offset), length);
}

static void device_publish(void *context, uint32_t pointer)
{
    struct mapped_device *device = context;
    atomic_thread_fence(memory_order_seq_cst);
    device->registers[THAUMAS_RPTR / sizeof(uint32_t)] = pointer;
    atomic_thread_fence(memory_order_seq_cst);
}

static uint64_t nanoseconds(clockid_t clock)
{
    struct timespec value;
    if (clock_gettime(clock, &value) == -1)
        return 0;
    return (uint64_t)value.tv_sec * UINT64_C(1000000000) + (uint64_t)value.tv_nsec;
}

struct health_snapshot {
    uint32_t status, drops, busy;
};

static struct health_snapshot read_health(struct mapped_device *device)
{
    return (struct health_snapshot){.status = device_read(device, THAUMAS_STATUS),
                                    .drops = device_read(device, THAUMAS_DROPS),
                                    .busy = device_read(device, THAUMAS_BUSY)};
}

static uint64_t operation_cpu(const struct live_operation_timing *op, uint64_t clock_cost)
{
    return stage_cost(op->cpu_ns, op->calls * clock_cost);
}

static void measure_ring(struct stage_timing *timing, uint64_t interval, const struct live_ring_timing *ops)
{
    uint64_t cost = timing->clock_pair_ns;
    unsigned pairs = 1 + ops->parse.calls + 2 * (ops->registers.calls + ops->copy.calls + ops->publish.calls);
    timing->input.cpu_ns += stage_cost(interval, ops->parse.cpu_ns + pairs * cost);
    timing->parse.cpu_ns += operation_cpu(&ops->parse, cost);
    timing->registers_ns += operation_cpu(&ops->registers, cost);
    timing->ddr_copy_ns += operation_cpu(&ops->copy, cost);
    timing->publish_ns += operation_cpu(&ops->publish, cost);
}

static int consume(struct live_ring *ring, unsigned seconds, bool batch_reader, const struct live_handlers *handlers,
                   void *context, const volatile sig_atomic_t *stop, struct stage_timing *timing)
{
    struct mapped_device *device = ring->context;
    const struct timespec idle = {.tv_nsec = 1000000};
    uint64_t started = nanoseconds(CLOCK_MONOTONIC);
    uint64_t cpu_started = nanoseconds(CLOCK_PROCESS_CPUTIME_ID);
    if (!started || !cpu_started) {
        fputs("live: unable to read measurement clocks\n", stderr);
        return EXIT_FAILURE;
    }
    uint64_t deadline = started + (uint64_t)seconds * UINT64_C(1000000000);
    uint64_t records = 0, bytes = 0, resync = 0, epochs = 0;
    uint64_t publications = 0;
    unsigned serviced = 0;
    struct health_snapshot before = read_health(device);
    uint32_t wptr_start = device_read(device, THAUMAS_WPTR);
    uint32_t rptr_start = ring->rptr;
    uint32_t initial_epoch = ring->epoch;
    handlers->epoch(context, ring->epoch);
    int status = EXIT_SUCCESS;
    uint64_t next_trace = started + UINT64_C(1000000000);
    while (!*stop) {
        if (!serviced || serviced >= 256) {
            handlers->service(context);
            serviced = 0;
            if (handlers->pressure)
                handlers->pressure(context, device_read(device, THAUMAS_WPTR) - ring->rptr);
            if (handlers->trace) {
                uint64_t now = nanoseconds(CLOCK_MONOTONIC);
                if (now >= next_trace) {
                    next_trace += UINT64_C(1000000000);
                    if (next_trace <= now)
                        next_trace = now + UINT64_C(1000000000);
                    struct live_trace_sample sample = {
                        .elapsed_ns = now - started,
                        .reader_cpu_ns = thread_cpu_ns(),
                        .wptr = device_read(device, THAUMAS_WPTR),
                        .rptr = ring->rptr,
                        .drops = device_read(device, THAUMAS_DROPS),
                        .status = device_read(device, THAUMAS_STATUS),
                    };
                    handlers->trace(context, &sample);
                }
            }
            if (seconds) {
                uint64_t now = nanoseconds(CLOCK_MONOTONIC);
                if (!now) {
                    fputs("live: unable to check capture deadline\n", stderr);
                    status = EXIT_FAILURE;
                    break;
                }
                if (now >= deadline)
                    break;
            }
        }
        struct live_ring_batch batch;
        uint64_t read_started = timing && stage_choose(&timing->input) ? thread_cpu_ns() : 0;
        struct live_ring_timing ops;
        struct live_ring_timing *measured = NULL;
        if (read_started) {
            ops = (struct live_ring_timing){0};
            measured = &ops;
        }
        enum live_ring_result result;
        if (batch_reader)
            result = live_ring_read_batch(ring, &batch, measured);
        else {
            struct live_record_copy *item = &batch.records[0];
            result = live_ring_next_timed(ring, &item->record, &item->skipped, measured);
            batch.count = result == LIVE_RING_RECORD;
        }
        if (read_started)
            measure_ring(timing, stage_elapsed(read_started, thread_cpu_ns()), &ops);
        if (result == LIVE_RING_RECORD) {
            ++publications;
            records += batch.count;
            for (unsigned i = 0; i < batch.count; ++i) {
                const struct live_record_copy *item = &batch.records[i];
                bytes += (uint64_t)item->record.length_words * FPGA_RING_WORD_BYTES;
                resync += item->skipped;
                handlers->record(context, &item->record, item->skipped);
            }
            serviced += batch.count;
        } else if (result == LIVE_RING_WAIT) {
            serviced = 0;
            nanosleep(&idle, NULL);
        } else if (result == LIVE_RING_EPOCH) {
            ++epochs;
            handlers->epoch(context, ring->epoch);
            serviced = 0;
        } else {
            fprintf(stderr, "live: %s\n", live_ring_diagnostic(result));
            status = EXIT_FAILURE;
            break;
        }
    }
    if (timing) {
        /* Parse measurements share the ring-attempt sampling window. */
        timing->parse.calls = timing->input.calls;
        timing->parse.samples = timing->input.samples;
    }
    uint32_t wptr_end = device_read(device, THAUMAS_WPTR);
    uint32_t rptr_end = device_read(device, THAUMAS_RPTR);
    handlers->finish(context, status == EXIT_SUCCESS);
    uint64_t ended = nanoseconds(CLOCK_MONOTONIC);
    uint64_t cpu_ended = nanoseconds(CLOCK_PROCESS_CPUTIME_ID);
    struct health_snapshot after = read_health(device);
    uint32_t end_epoch = device_read(device, THAUMAS_EPOCH);
    uint32_t backlog = wptr_end - rptr_end;
    double elapsed = ended > started ? (double)(ended - started) / 1e9 : 0.0;
    double cpu = cpu_ended >= cpu_started && elapsed > 0 ? (double)(cpu_ended - cpu_started) / 1e7 / elapsed : 0.0;
    fprintf(stderr,
            "live: abi=4 seconds=%.3f cpu_percent=%.1f records=%" PRIu64 " bytes=%" PRIu64
            " bytes_per_second=%.0f backlog_bytes=%" PRIu32 " skipped_bytes=%" PRIu64 " epoch_changes=%" PRIu64
            " epoch_reset_races=%" PRIu64 " status_start=0x%08" PRIx32 " status_end=0x%08" PRIx32 "\n",
            elapsed, cpu, records, bytes, elapsed > 0 ? (double)bytes / elapsed : 0.0, backlog, resync, epochs,
            ring->reset_race_recoveries, before.status, after.status);
    fprintf(stderr,
            "live: wptr_start=%" PRIu32 " rptr_start=%" PRIu32 " backlog_start_bytes=%" PRIu32 " wptr_end=%" PRIu32
            " rptr_end=%" PRIu32 "\n",
            wptr_start, rptr_start, wptr_start - rptr_start, wptr_end, rptr_end);
    fprintf(stderr, "live: ring_batch_limit=%d rptr_publications=%" PRIu64 "\n",
            !batch_reader ? 1
            : ring->span  ? LIVE_RING_SPAN_BATCH_LIMIT
                          : LIVE_RING_BATCH_LIMIT,
            publications);
    fprintf(stderr,
            "live: ring_drops_start=%" PRIu32 " ring_drops_end=%" PRIu32 " busy_start=%" PRIu32 " busy_end=%" PRIu32,
            before.drops, after.drops, before.busy, after.busy);
    if (!epochs && end_epoch == initial_epoch) {
        fprintf(stderr, " ring_drops_delta=%" PRIu32 " busy_delta=%" PRIu32, after.drops - before.drops,
                after.busy - before.busy);
    }
    fputc('\n', stderr);
    return *stop ? 128 + *stop : status;
}

int live_capture(unsigned seconds, unsigned slots, bool batch_reader, enum live_copy_mode copy_mode, bool drain_backlog,
                 const struct live_handlers *handlers, void *context, const volatile sig_atomic_t *stop,
                 struct stage_timing *timing)
{
    enum { SPAN_BYTES = 256 * 1024 };
    const struct live_ring_io io = {device_read,
                                    copy_mode == LIVE_COPY_SPAN        ? device_copy_memcpy
                                    : copy_mode == LIVE_COPY_ALIGNED64 ? device_copy64
                                                                       : device_copy32,
                                    device_publish};
    int lock = open("/tmp/thaumas-decoder-ring.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0) {
        perror("live: ring lock");
        return EXIT_FAILURE;
    }
    int status = EXIT_FAILURE;
    if (flock(lock, LOCK_EX | LOCK_NB) == -1) {
        perror("live: ring in use");
        goto close_lock;
    }

    int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        perror("live: /dev/mem");
        goto close_lock;
    }
    const size_t register_bytes = 4096;
    void *registers = mmap(NULL, register_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, THAUMAS_REGISTER_BASE);
    if (registers == MAP_FAILED) {
        perror("live: map registers");
        goto close_mem;
    }

    struct mapped_device device = {.registers = registers};
    struct live_ring ring;
    enum live_ring_result result = live_ring_attach(&ring, &io, &device, slots);
    if (result != LIVE_RING_WAIT) {
        fprintf(stderr, "live: %s (id=0x%08" PRIx32 " version=%" PRIu32 ")\n", live_ring_diagnostic(result),
                device_read(&device, THAUMAS_ID), device_read(&device, THAUMAS_VERSION));
        goto unmap_registers;
    }
    if (ring.base != THAUMAS_RING_BASE || ring.mask != THAUMAS_RING_MASK) {
        fputs("live: register values differ from the reserved DDR board profile\n", stderr);
        goto unmap_registers;
    }
    size_t ring_bytes = (size_t)ring.mask + 1;
    void *memory = mmap(NULL, ring_bytes, PROT_READ, MAP_SHARED, fd, ring.base);
    if (memory == MAP_FAILED) {
        perror("live: map reserved DDR");
        goto unmap_registers;
    }
    device.memory = memory;
    uint8_t *span = NULL;
    if (copy_mode == LIVE_COPY_SPAN) {
        span = aligned_alloc(64, SPAN_BYTES);
        if (!span) {
            perror("live: span buffer");
            munmap(memory, ring_bytes);
            goto unmap_registers;
        }
        live_ring_use_span(&ring, span, SPAN_BYTES);
        fprintf(stderr, "live: ring_copy=memcpy_span span_bytes=%d\n", SPAN_BYTES);
    } else {
        fprintf(stderr, "live: ring_copy_bits=%u\n", copy_mode == LIVE_COPY_ALIGNED64 ? 64u : 32u);
    }
    uint32_t takeover_skipped = 0;
    if (!drain_backlog) {
        result = live_ring_take_live_edge(&ring, &takeover_skipped);
        if (result != LIVE_RING_WAIT) {
            fprintf(stderr, "live: live-edge takeover: %s\n", live_ring_diagnostic(result));
            free(span);
            munmap(memory, ring_bytes);
            goto unmap_registers;
        }
    }
    uint64_t takeover_index = 0;
    if (!drain_backlog) {
        /* Reader rule (docs/FPGA_INTERFACE.md): after a full ring, up to 8 KiB of older records may
         * appear first; bursts older than this index are leading. */
        uint32_t high, low;
        do {
            high = device_read(&device, THAUMAS_SAMPLE_IDX_HI);
            low = device_read(&device, THAUMAS_SAMPLE_IDX_LO);
        } while (high != device_read(&device, THAUMAS_SAMPLE_IDX_HI));
        takeover_index = (uint64_t)high << 32 | low;
        if (handlers->takeover)
            handlers->takeover(context, takeover_index);
    }
    fprintf(stderr,
            "live: takeover_live_edge=%d takeover_skipped_bytes=%" PRIu32 " takeover_sample_index=%" PRIu64 "\n",
            !drain_backlog, takeover_skipped, takeover_index);
    if (handlers->device)
        handlers->device(context, &device);
    status = consume(&ring, seconds, batch_reader, handlers, context, stop, timing);
    if (handlers->device)
        handlers->device(context, NULL);
    /* Startup skips are reported apart from FPGA drops and in-stream resynchronisation. */
    fprintf(stderr, "live: takeover_live_edge=%d takeover_skipped_bytes=%" PRIu32 " startup_resync_bytes=%" PRIu64 "\n",
            !drain_backlog, takeover_skipped, ring.startup_resync_bytes);
    free(span);
    munmap(memory, ring_bytes);

unmap_registers:
    munmap(registers, register_bytes);
close_mem:
    close(fd);
close_lock:
    close(lock);
    return status;
}
