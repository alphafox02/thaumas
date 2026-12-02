/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef DECODE_WORKER_H
#define DECODE_WORKER_H

#include "fpga_ring.h"

struct decode_worker;

struct decode_callbacks {
    void (*record)(void *, const struct fpga_ring_record *, uint32_t skipped);
    void (*epoch)(void *, uint32_t epoch);
    void (*service)(void *);
    void (*finish)(void *);
};

struct decode_worker_options {
    unsigned blocks; /* queue depth in blocks of 128 records; 0 = the default 8 */
    int cpu;         /* pin the worker to this CPU; -1 = no pinning */
    /* Optional: called by the producer after each published block with the queue depth. */
    void (*depth)(void *context, unsigned depth);
    void *depth_context;
};

/* Per-interval view of the hand-off (decode_worker_sample resets the interval maximum). */
struct decode_worker_sample {
    uint64_t cpu_ns, full_wait_wall_ns, empty_wait_wall_ns;
    unsigned depth, interval_high, capacity;
};

/* Producer operations are called by one thread. Callbacks run only on the worker. */
struct decode_worker *decode_worker_start(const struct decode_callbacks *callbacks, void *context, bool stage_timing,
                                          const struct decode_worker_options *options);
void decode_worker_sample(struct decode_worker *worker, struct decode_worker_sample *sample);
/* Current queue depth and capacity, in blocks (cheap; for the producer's pressure decisions). */
void decode_worker_depth(struct decode_worker *worker, unsigned *depth, unsigned *capacity);
void decode_worker_record(struct decode_worker *worker, const struct fpga_ring_record *record, uint32_t skipped);
void decode_worker_epoch(struct decode_worker *worker, uint32_t epoch);
void decode_worker_service(struct decode_worker *worker);
/* A barrier returns ownership of callback state until the producer submits again. */
void decode_worker_barrier(struct decode_worker *worker);
void decode_worker_finish(struct decode_worker *worker, bool finalize);
void decode_worker_destroy(struct decode_worker *worker);

#endif
