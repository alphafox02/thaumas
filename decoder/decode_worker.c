/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _GNU_SOURCE

#include "decode_worker.h"
#include "stage_timing.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { BLOCK_RECORDS = 128, DEFAULT_BLOCKS = 8 };

struct work_block {
    struct {
        struct fpga_ring_record record;
        uint32_t skipped;
    } items[BLOCK_RECORDS];
    unsigned count;
    bool epoch;
    uint32_t epoch_value;
};

struct decode_worker {
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t ready, available;
    struct decode_callbacks callbacks;
    void *context;
    void (*depth)(void *context, unsigned depth);
    void *depth_context;
    struct work_block *blocks;
    struct work_block *pending;
    unsigned capacity, low_water; /* a full queue blocks the producer until count <= low_water */
    unsigned head, tail, count, high_water, interval_high;
    bool closing, finalize, joined, service, stage_timing, has_cpu_clock;
    int pinned_cpu;
    clockid_t cpu_clock;
    uint64_t produced, backpressure, wait_cpu_ns, worker_cpu_ns;
    uint64_t wait_wall_ns, max_wait_wall_ns, empty_wait_wall_ns;
};

static uint64_t monotonic_ns(void)
{
    return stage_clock_ns(CLOCK_MONOTONIC);
}

static void *consume(void *data)
{
    struct decode_worker *worker = data;
    uint64_t started = thread_cpu_ns();
    pthread_mutex_lock(&worker->mutex);
    for (;;) {
        if (!worker->count && !worker->closing && !worker->service) {
            uint64_t idle_started = monotonic_ns();
            while (!worker->count && !worker->closing && !worker->service)
                pthread_cond_wait(&worker->ready, &worker->mutex);
            worker->empty_wait_wall_ns += stage_elapsed(idle_started, monotonic_ns());
        }
        if (!worker->count && worker->closing)
            break;

        struct work_block *block = worker->count ? &worker->blocks[worker->head] : NULL;
        worker->service = false;
        pthread_mutex_unlock(&worker->mutex);
        if (block) {
            if (block->epoch) {
                worker->callbacks.epoch(worker->context, block->epoch_value);
            } else {
                for (unsigned i = 0; i < block->count; ++i)
                    worker->callbacks.record(worker->context, &block->items[i].record, block->items[i].skipped);
            }
        }
        if (worker->callbacks.service)
            worker->callbacks.service(worker->context);
        pthread_mutex_lock(&worker->mutex);
        if (block) {
            worker->head = (worker->head + 1) % worker->capacity;
            --worker->count;
        }
        /* With a low-water mark, a blocked producer is woken once per batch, not per block. */
        if (worker->count <= worker->low_water)
            pthread_cond_signal(&worker->available);
    }
    bool finalize = worker->finalize;
    pthread_mutex_unlock(&worker->mutex);
    if (finalize && worker->callbacks.finish)
        worker->callbacks.finish(worker->context);
    if (worker->callbacks.service)
        worker->callbacks.service(worker->context);
    worker->worker_cpu_ns = stage_elapsed(started, thread_cpu_ns());
    return NULL;
}

struct decode_worker *decode_worker_start(const struct decode_callbacks *callbacks, void *context, bool stage_timing,
                                          const struct decode_worker_options *options)
{
    struct decode_worker *worker = calloc(1, sizeof *worker);
    if (!worker)
        return NULL;
    worker->capacity = options && options->blocks ? options->blocks : DEFAULT_BLOCKS;
    worker->low_water = worker->capacity > DEFAULT_BLOCKS ? worker->capacity / 2 : worker->capacity - 1;
    worker->blocks = calloc(worker->capacity, sizeof *worker->blocks);
    if (!worker->blocks) {
        free(worker);
        return NULL;
    }
    worker->pinned_cpu = -1;
    if (options) {
        worker->depth = options->depth;
        worker->depth_context = options->depth_context;
    }
    worker->callbacks = *callbacks;
    worker->context = context;
    worker->stage_timing = stage_timing;
    int status = pthread_mutex_init(&worker->mutex, NULL);
    if (status)
        goto failed;
    status = pthread_cond_init(&worker->ready, NULL);
    if (status)
        goto mutex;
    status = pthread_cond_init(&worker->available, NULL);
    if (status)
        goto ready;
    /* The reader handles termination even while the worker is writing output. */
    sigset_t signals, original;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    status = pthread_sigmask(SIG_BLOCK, &signals, &original);
    if (!status) {
        status = pthread_create(&worker->thread, NULL, consume, worker);
        pthread_sigmask(SIG_SETMASK, &original, NULL);
    }
    if (!status) {
        worker->has_cpu_clock = pthread_getcpuclockid(worker->thread, &worker->cpu_clock) == 0;
        if (options && options->cpu >= 0) {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET((size_t)options->cpu, &set);
            if (pthread_setaffinity_np(worker->thread, sizeof set, &set) == 0)
                worker->pinned_cpu = options->cpu;
        }
        return worker;
    }

    pthread_cond_destroy(&worker->available);
ready:
    pthread_cond_destroy(&worker->ready);
mutex:
    pthread_mutex_destroy(&worker->mutex);
failed:
    free(worker->blocks);
    free(worker);
    errno = status;
    return NULL;
}

static void reserve(struct decode_worker *worker)
{
    pthread_mutex_lock(&worker->mutex);
    if (worker->count == worker->capacity) {
        ++worker->backpressure;
        uint64_t wall_started = monotonic_ns();
        uint64_t started = thread_cpu_ns();
        while (worker->count > worker->low_water)
            pthread_cond_wait(&worker->available, &worker->mutex);
        worker->wait_cpu_ns += stage_elapsed(started, thread_cpu_ns());
        uint64_t elapsed = stage_elapsed(wall_started, monotonic_ns());
        worker->wait_wall_ns += elapsed;
        if (elapsed > worker->max_wait_wall_ns)
            worker->max_wait_wall_ns = elapsed;
    }
    worker->pending = &worker->blocks[worker->tail];
    worker->pending->count = 0;
    worker->pending->epoch = false;
    pthread_mutex_unlock(&worker->mutex);
}

static void publish(struct decode_worker *worker)
{
    if (!worker->pending)
        return;
    pthread_mutex_lock(&worker->mutex);
    worker->pending = NULL;
    worker->tail = (worker->tail + 1) % worker->capacity;
    ++worker->produced;
    if (++worker->count > worker->high_water)
        worker->high_water = worker->count;
    if (worker->count > worker->interval_high)
        worker->interval_high = worker->count;
    unsigned depth = worker->count;
    pthread_cond_signal(&worker->ready);
    pthread_mutex_unlock(&worker->mutex);
    if (worker->depth)
        worker->depth(worker->depth_context, depth);
}

void decode_worker_record(struct decode_worker *worker, const struct fpga_ring_record *record, uint32_t skipped)
{
    if (!worker->pending)
        reserve(worker);
    struct work_block *block = worker->pending;
    unsigned i = block->count++;
    block->items[i].record = *record;
    block->items[i].skipped = skipped;
    if (block->count == BLOCK_RECORDS)
        publish(worker);
}

void decode_worker_epoch(struct decode_worker *worker, uint32_t epoch)
{
    publish(worker);
    reserve(worker);
    worker->pending->epoch = true;
    worker->pending->epoch_value = epoch;
    publish(worker);
}

void decode_worker_service(struct decode_worker *worker)
{
    publish(worker);
    pthread_mutex_lock(&worker->mutex);
    if (!worker->count && !worker->service) {
        worker->service = true;
        pthread_cond_signal(&worker->ready);
    }
    pthread_mutex_unlock(&worker->mutex);
}

void decode_worker_barrier(struct decode_worker *worker)
{
    publish(worker);
    pthread_mutex_lock(&worker->mutex);
    while (worker->count)
        pthread_cond_wait(&worker->available, &worker->mutex);
    pthread_mutex_unlock(&worker->mutex);
}

void decode_worker_sample(struct decode_worker *worker, struct decode_worker_sample *sample)
{
    struct timespec now;
    uint64_t cpu = 0;
    if (worker->has_cpu_clock && clock_gettime(worker->cpu_clock, &now) == 0)
        cpu = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    pthread_mutex_lock(&worker->mutex);
    *sample = (struct decode_worker_sample){
        .cpu_ns = cpu,
        .full_wait_wall_ns = worker->wait_wall_ns,
        .empty_wait_wall_ns = worker->empty_wait_wall_ns,
        .depth = worker->count,
        .interval_high = worker->interval_high,
        .capacity = worker->capacity,
    };
    worker->interval_high = worker->count;
    pthread_mutex_unlock(&worker->mutex);
}

void decode_worker_depth(struct decode_worker *worker, unsigned *depth, unsigned *capacity)
{
    pthread_mutex_lock(&worker->mutex);
    *depth = worker->count;
    *capacity = worker->capacity;
    pthread_mutex_unlock(&worker->mutex);
}

void decode_worker_finish(struct decode_worker *worker, bool finalize)
{
    if (!worker || worker->joined)
        return;
    publish(worker);
    pthread_mutex_lock(&worker->mutex);
    worker->closing = true;
    worker->finalize = finalize;
    pthread_cond_signal(&worker->ready);
    pthread_mutex_unlock(&worker->mutex);
    pthread_join(worker->thread, NULL);
    worker->joined = true;
}

void decode_worker_destroy(struct decode_worker *worker)
{
    if (!worker)
        return;
    decode_worker_finish(worker, false);
    fprintf(stderr,
            "worker: queue_blocks=%" PRIu64 " queue_high_water=%u queue_backpressure=%" PRIu64
            " queue_wait_cpu_ns=%" PRIu64 " worker_cpu_ns=%" PRIu64,
            worker->produced, worker->high_water, worker->backpressure, worker->wait_cpu_ns, worker->worker_cpu_ns);
    if (worker->stage_timing)
        fprintf(stderr, " queue_wait_wall_ns=%" PRIu64 " queue_max_wait_wall_ns=%" PRIu64, worker->wait_wall_ns,
                worker->max_wait_wall_ns);
    fputc('\n', stderr);
    fprintf(stderr,
            "worker_queue: capacity_blocks=%u low_water_blocks=%u worker_cpu=%d full_wait_wall_ns=%" PRIu64
            " empty_wait_wall_ns=%" PRIu64 "\n",
            worker->capacity, worker->low_water, worker->pinned_cpu, worker->wait_wall_ns, worker->empty_wait_wall_ns);
    pthread_cond_destroy(&worker->available);
    pthread_cond_destroy(&worker->ready);
    pthread_mutex_destroy(&worker->mutex);
    free(worker->blocks);
    free(worker);
}
