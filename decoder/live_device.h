/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef LIVE_DEVICE_H
#define LIVE_DEVICE_H

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>

#include "fpga_ring.h"

struct stage_timing;

struct live_trace_sample {
    uint64_t elapsed_ns, reader_cpu_ns;
    uint32_t wptr, rptr, drops, status;
};

struct live_handlers {
    void (*epoch)(void *context, uint32_t epoch);
    void (*record)(void *context, const struct fpga_ring_record *record, uint32_t skipped);
    void (*service)(void *context);
    void (*finish)(void *context, bool finalize);
    /* Live-edge takeover: the FPGA sample index read just after RPTR = WPTR (see docs/FPGA_INTERFACE.md). */
    void (*takeover)(void *context, uint64_t sample_index);
    /* Optional, about once per second on the reader thread (live --live-trace). */
    void (*trace)(void *context, const struct live_trace_sample *sample);
    /* Optional, at every reader service point (at most every 256 records): the ring backlog. */
    void (*pressure)(void *context, uint32_t backlog_bytes);
    /* Optional: the mapped device after attach (read with live_device_read_register), and NULL
     * before it is unmapped. */
    void (*device)(void *context, void *device);
};

/* Read-only register access for housekeeping threads (offset in bytes). */
uint32_t live_device_read_register(void *device, unsigned offset);
/* The FPGA sample index and CLOCK_REALTIME read together (the midpoint of the read pair), for the
 * PPS clock's anchor; false if no undisturbed read succeeded. */
bool live_device_sample_clock(void *device, uint64_t *sample_index, int64_t *wall_ns);

/* DDR copy for the live reader: per-record volatile 32-bit or 64-bit loads, or plain memcpy of
 * whole published spans into a cached buffer (see live_ring_use_span). */
enum live_copy_mode { LIVE_COPY_SCALAR, LIVE_COPY_ALIGNED64, LIVE_COPY_SPAN };

/* drain_backlog: read the published backlog from the current RPTR (for tests)
 * instead of starting at the live edge. */
int live_capture(unsigned seconds, unsigned slots, bool batch_reader, enum live_copy_mode copy_mode, bool drain_backlog,
                 const struct live_handlers *handlers, void *context, const volatile sig_atomic_t *stop,
                 struct stage_timing *timing);

#endif
