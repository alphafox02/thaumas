/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _GNU_SOURCE

#include "decode_worker.h"
#include "feeder.h"
#include "ira_feed.h"
#include "status.h"
#include "fpga_ring.h"
#include "ladder_history.h"
#include "live_device.h"
#include "live_ring.h"
#include "offline_decode.h"
#include "pps_clock.h"
#include "stage_timing.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    ADC_TICKS_PER_SAMPLE = 50,
    MAX_RESYNC_BYTES = 64 * 1024,
    READ_BYTES = 8192,
    MAX_FRAME_BURST_SAMPLES = 32768,
    MAX_BURST_HINTS = 16,
    ADC_TICKS_PER_SECOND = 12500000,
    BOUNDED_HOLD_TICKS = 500000,   /* 40 ms in capture time. */
    BOUNDED_ORDER_TICKS = 2000000, /* At most 160 ms to order overlapping bursts. */
    BOUNDED_PENDING = 128,
    EARLY_HINTS_PER_SLOT = 4,
    DEFAULT_FALLBACK_RATE = 120000,
    DEFAULT_FALLBACK_LIMIT = 4096,
    MIN_IDA_SAMPLES = DOWNLINK_FRAME_BITS / 2 * 10 + 1,
};
#define LADDER_BUDGET_CPU_NS UINT64_C(850000000) /* worker CPU per wall second for ladder levels 2-3 */

struct burst_state {
    bool active;
    bool seen_first;
    bool window_tail;
    bool has_sample_index;
    bool degraded;
    uint32_t burst_id;
    uint16_t next_sequence;
    uint64_t next_sample_index;
};

struct hint_offsets {
    size_t count;
    size_t samples[MAX_BURST_HINTS];
};

struct burst_samples {
    size_t count;
    struct hint_offsets downlink_hints, uplink_hints;
    bool overflow;
    uint64_t first_index;
    int32_t frequency_offset;
    uint16_t magnitude, noise; /* FPGA w3 fields of the first chunk (status files) */
};

struct frame_input {
    struct burst_samples input;
    /* MAX_FRAME_BURST_SAMPLES; handed to the held burst at LAST and replaced from the pool. */
    struct fpga_iq_sample *samples;
};

enum replay_output {
    REPLAY_RECORDS,
    REPLAY_SUMMARY,
    REPLAY_FRAMES,
    REPLAY_SYNTHETIC_ACARS,
    REPLAY_IDA_FRAGMENTS,
    REPLAY_SBD_MESSAGES,
    REPLAY_ACARS
};
enum ida_search {
    IDA_SEARCH_FULL,
    IDA_SEARCH_HINT_WINDOW,
    IDA_SEARCH_HINT_FIRST,
    IDA_SEARCH_WIDE_HINT_FIRST,
    IDA_SEARCH_WIDE_FULL,
    IDA_SEARCH_BOUNDED
};

struct fallback_config {
    unsigned rate, limit;
    bool trace;
};

struct held_burst {
    struct burst_samples input;
    uint64_t queued_at;
    uint32_t id;
    uint8_t slot;
    struct fpga_iq_sample *samples; /* the slot's frame buffer, returned to the pool after search */
};

struct early_hint {
    uint64_t index, received_at;
    uint32_t burst;
    bool active, uplink;
};

struct ordered_ida {
    struct recovered_ida recovered;
    struct ida_origin origin;
    uint8_t slot;
};

struct work_window {
    uint64_t second;
    unsigned used;
};

struct bounded_search {
    struct fallback_config config;
    struct held_burst *held[BOUNDED_PENDING];
    struct ordered_ida ready[BOUNDED_PENDING];
    struct early_hint early[FPGA_RING_SLOT_COUNT][EARLY_HINTS_PER_SLOT];
    /* Search ladder: uplink early hints in their own slots, so the downlink (L0) state is exactly
     * that of the downlink-only bounded search. */
    struct early_hint early_uplink[FPGA_RING_SLOT_COUNT][EARLY_HINTS_PER_SLOT];
    uint64_t ul_early_hints, ul_late_hints, ul_rejected_hints, ul_evicted_hints;
    uint64_t ladder_tries[4], ladder_found[4], ladder_cpu_ns[4], ladder_budget_skips;
    uint64_t budget_second, budget_cpu_mark; /* worker CPU at the start of the current wall second */
    struct {
        struct ida_fragment fragment;
        struct ida_origin origin;
    } recent[BOUNDED_PENDING];
    struct work_window capture_budget, wall_budget;
    uint64_t watermark, raw_tick, last_sync;
    bool clock_valid, has_last_sync;
    size_t held_count, ready_count, recent_count, recent_next;
    uint64_t attempts, recovered, skipped, wall_skipped, capped, samples, cpu_ns, search_ns;
    uint64_t queued, late_hints, early_hints, rejected_hints, evicted_hints;
    uint64_t duplicates, order_skips, forced_drains, discarded, allocation_failures;
    uint64_t unkeyed;
    /* Spare frame buffers (LIFO, so a reused buffer is likely still cached). */
    struct fpga_iq_sample **spare;
    size_t spare_count, spare_capacity;
};

static bool needs_ida(enum replay_output output)
{
    return output == REPLAY_IDA_FRAGMENTS || output == REPLAY_SBD_MESSAGES || output == REPLAY_ACARS;
}

struct synthetic_message {
    uint8_t bytes[8 * IDA_PAYLOAD_BYTES];
    size_t length;
    unsigned fragments;
    unsigned crc_valid_fragments;
    uint32_t epoch;
    int32_t frequency_offset;
    bool complete;
    const char *error;
};

/* Ladder level 2 (--hint-track, --hint-track-wide): the wide downlink hint search (off), phase
 * tracking at the downlink hint windows only, or tracking and then the wide hint search on a miss. */
enum hint_track { HINT_TRACK_OFF, HINT_TRACK_ONLY, HINT_TRACK_THEN_WIDE };

struct replay_options {
    enum fpga_ring_abi abi;
    unsigned slot_count;
    enum replay_output output;
    enum ida_search search;
    struct fallback_config fallback;
    bool uplink;
    bool capture_window;
    bool verbose_continuity, stage_timing, decode_worker;
    uint32_t lo_hz;
    bool has_takeover_index;
    uint64_t takeover_index; /* replays a saved live-edge capture under the reader rule */
    bool has_pps_anchor;
    struct pps_anchor pps_anchor; /* --pps-anchor: a sample index and the UTC time it was read at */
    unsigned worker_blocks;       /* --worker-queue-ms, converted to 128-record blocks */
    bool pin_threads;
    int ladder_max;             /* --search-ladder N: fixed level N (0-3); -1 = off */
    enum hint_track hint_track; /* --hint-track, --hint-track-wide: what ladder level 2 searches */
    struct feeder_config feed;
    bool status_files;
    const char *status_dir;
    const char *ira_path;           /* --ira-output: ring-alert headers */
    FILE **ira_out;                 /* opened once by main for every input; a rotation replaces it */
    unsigned long ira_rotate_bytes; /* --ira-rotate-bytes: 0 never (replay default) */
    double ira_band_hz[2];          /* --ira-band: FPGA carriers searched for them */
    struct ira_feed *ira_feed;      /* --feed-ira: started once by main for every input */
};

/* "INDEX@SECONDS[.FRACTION]": a sample index and the UTC time it was current (up to nanoseconds). */
static bool parse_pps_anchor(const char *text, struct pps_anchor *anchor)
{
    char *end = NULL;
    if (*text < '0' || *text > '9')
        return false;
    errno = 0;
    unsigned long long index = strtoull(text, &end, 10);
    if (errno || *end != '@' || end[1] < '0' || end[1] > '9')
        return false;
    const char *time_text = end + 1;
    long long seconds = strtoll(time_text, &end, 10);
    if (errno || seconds < 0 || seconds > 4000000000LL)
        return false;
    int64_t fraction = 0, scale = 1000000000;
    if (*end == '.') {
        for (++end; *end >= '0' && *end <= '9'; ++end) {
            if (scale > 1) {
                scale /= 10;
                fraction += (*end - '0') * scale;
            }
        }
    }
    if (*end)
        return false;
    anchor->sample_index = index;
    anchor->wall_ns = seconds * 1000000000LL + fraction;
    return true;
}

/* Feed options shared by live and replay. Returns 1 if consumed (advancing *i), 0 if not a feed
 * option, -1 on an invalid value. */
static int parse_feed_option(int argc, char **argv, int *i, struct feeder_config *feed, const char *command)
{
    const char *option = argv[*i];
    bool toolkit = strcmp(option, "--feed") == 0, application = strcmp(option, "--feed-json") == 0;
    bool station = strcmp(option, "--station") == 0, sync = strcmp(option, "--feed-sync-file") == 0;
    bool queue = strcmp(option, "--feed-queue") == 0;
    if (!toolkit && !application && !station && !sync && !queue)
        return 0;
    if (*i + 1 >= argc) {
        fprintf(stderr, "%s: %s needs a value\n", command, option);
        return -1;
    }
    const char *value = argv[++*i];
    if (toolkit || application) {
        if (feed->count == FEED_MAX_ENDPOINTS ||
            !feeder_parse_endpoint(value, application, &feed->endpoints[feed->count])) {
            fprintf(stderr, "%s: %s needs %s (at most %d endpoints)\n", command, option,
                    application ? "udp:HOST:PORT" : "tcp:HOST:PORT or udp:HOST:PORT", FEED_MAX_ENDPOINTS);
            return -1;
        }
        ++feed->count;
    } else if (station) {
        feed->station = value;
    } else if (sync) {
        feed->sync_file = value;
    } else {
        char *end = NULL;
        unsigned long n = strtoul(value, &end, 10);
        if (!*value || *end || !n || n > 100000) {
            fprintf(stderr, "%s: --feed-queue needs 1..100000\n", command);
            return -1;
        }
        feed->queue = (unsigned)n;
    }
    return 1;
}

/* --feed-ira udp:HOST:PORT (one endpoint) and --feed-ira-interval SECONDS, shared by live and replay.
 * Returns 1 if consumed (advancing *i), 0 if not one of them, -1 on an invalid value. */
static int parse_ira_feed_option(int argc, char **argv, int *i, const char **endpoint, double *interval_s,
                                 const char *command)
{
    const char *option = argv[*i];
    bool feed = strcmp(option, "--feed-ira") == 0, interval = strcmp(option, "--feed-ira-interval") == 0;
    if (!feed && !interval)
        return 0;
    if (*i + 1 >= argc) {
        fprintf(stderr, "%s: %s needs a value\n", command, option);
        return -1;
    }
    const char *value = argv[++*i];
    if (feed) {
        struct feed_endpoint parsed;
        if (*endpoint || !feeder_parse_endpoint(value, true, &parsed)) {
            fprintf(stderr, "%s: --feed-ira needs udp:HOST:PORT (one endpoint)\n", command);
            return -1;
        }
        *endpoint = value;
        return 1;
    }
    char *end = NULL;
    double seconds = strtod(value, &end);
    if (!*value || *end || !(seconds >= 0 && seconds <= 86400)) {
        fprintf(stderr, "%s: --feed-ira-interval needs SECONDS, 0 to 86400\n", command);
        return -1;
    }
    *interval_s = seconds;
    return 1;
}

static void write_ira_feed_summary(const char *command, const struct ira_feed *feed)
{
    if (!feed)
        return;
    struct ira_feed_counts c = ira_feed_counts(feed);
    fprintf(stderr,
            "%s: ira_feed_sent=%" PRIu64 " ira_feed_held=%" PRIu64 " ira_feed_confirmed=%" PRIu64
            " ira_feed_unconfirmed_dropped=%" PRIu64 " ira_feed_thinned=%" PRIu64 " ira_feed_send_errors=%" PRIu64
            " ira_feed_no_time=%" PRIu64 " ira_feed_decode_time=%" PRIu64 " ira_feed_contradicted=%" PRIu64 "\n",
            command, c.sent, c.held, c.confirmed, c.unconfirmed_dropped, c.thinned, c.send_errors, c.no_time,
            c.decode_time, c.contradicted);
}

/* Queue depth in time: blocks of 128 records at 30 MB/s of 160-byte IQ records. */
static unsigned queue_blocks_for_ms(unsigned long ms)
{
    /* 64-bit arithmetic: unsigned long is 32 bits on the board, too small for ms * 30e6. */
    uint64_t records = (uint64_t)ms * UINT64_C(30000000) / 160 / 1000;
    uint64_t blocks = (records + 127) / 128;
    return blocks < 8 ? 8u : blocks > 65536 ? 65536u : (unsigned)blocks;
}

static void pin_current_thread(int cpu, const char *command)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET((size_t)cpu, &set); /* cpu >= 0 */
    int status = pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    fprintf(stderr, "%s: reader_cpu=%d%s\n", command, status ? -1 : cpu, status ? " (pinning failed)" : "");
}

struct replay_state {
    struct burst_state slots[FPGA_RING_SLOT_COUNT];
    unsigned slot_count; /* frame buffers allocated (--slot-count) */
    struct sbd_reassembly sbd;
    enum fpga_ring_abi abi;
    enum replay_output output;
    enum ida_search search;
    struct bounded_search *bounded;
    struct stage_timing *timing;
    bool uplink;
    bool pps_fixed; /* --pps-anchor (see pps below) */
    uint32_t lo_hz;
    const struct acars_sink *sink;
    bool capture_window;
    bool allow_leading;
    bool has_epoch;
    bool verbose_continuity;
    uint32_t capture_epoch;
    uint64_t offset;
    uint64_t iq_records;
    uint64_t pps_records;
    uint64_t hint_records;
    uint64_t heartbeat_records;
    uint64_t epoch_changes;
    uint64_t iq_loss_records;
    uint64_t malformed_regions;
    uint64_t skipped_bytes;
    uint64_t discontinuities;
    uint64_t incomplete_bursts;
    uint64_t detail_logged, detail_suppressed, detail_next_ns;
    uint64_t completed_bursts;
    uint64_t damaged_bursts;
    uint64_t sequence_gaps;
    uint64_t index_gaps;
    uint64_t orphaned_chunks;
    uint64_t leading_chunks;
    uint64_t leading_sequence_gaps;
    uint64_t leading_index_gaps;
    uint64_t leading_loss_flags; /* loss flags on chunks of bursts open at the start: drops before it */
    /* Reader rule (docs/FPGA_INTERFACE.md): after a live-edge takeover of a full ring, up to 8 KiB
     * of older records may appear first. Records older than stale_before (takeover sample index - 50 ms) are
     * leading: bursts first-chunked before it are not decoded, and heartbeat, PPS and hint records
     * before it are not used. Cleared on any epoch change. */
    bool stale_bound;
    uint64_t stale_before;
    uint64_t leading_stale_records;
    /* Search ladder (bounded search): L0 is the downlink-only hint search, unchanged; when it
     * misses, L1 tries the burst's uplink hints, L2 the wide downlink hint search, L3 the wide full
     * search in both directions. ladder_max < 0 disables the ladder. ladder_level is the level
     * allowed now: fixed in replay, set by the live reader from backlog and queue depth. With
     * ladder_budget, L2/L3 run only while the worker's CPU in the current second is below 85%. */
    int ladder_max;
    enum hint_track hint_track; /* ladder L2: wide downlink hint search, or phase tracking at the hint windows */
    int ladder_level;           /* accessed with __atomic builtins: written by the reader, read by the worker */
    bool ladder_budget;
    uint64_t ladder_level_ns[4]; /* live: time at each allowed level (reader thread) */
    /* Status files (status.h): counters published by the decode thread, fragments pushed. */
    struct status *status;
    uint64_t bursts_started, bursts_searched, bursts_hinted;
    /* --live-trace: bursts_started and hint_records copied every 1024 IQ records (__atomic: the
     * decode thread writes, the reader's per-second trace reads). */
    bool trace_counters;
    uint64_t trace_bursts, trace_hints;
    /* Step-down latency: the reader stores the trigger time when it forces L0; the worker records
     * the delay to its next ladder decision, which is when extra work would otherwise resume. */
    uint64_t ladder_trigger_ns; /* __atomic: reader writes, worker exchanges */
    uint64_t ladder_step_downs;
    struct ladder_history ladder_history; /* live: step-down delays and the allowed level at each second */
    uint64_t open_at_end;
    uint64_t initial_resync_bytes;
    size_t partial_tail_bytes;
    uint64_t uplink_hints;
    uint64_t downlink_hints;
    uint64_t unhealthy_heartbeats;
    uint64_t heartbeat_index;
    uint64_t heartbeat_interval_min;
    uint64_t heartbeat_interval_max;
    uint32_t first_heartbeat_epoch;
    uint32_t last_heartbeat_epoch;
    uint32_t first_ring_drops;
    uint32_t last_ring_drops;
    uint32_t first_busy_count;
    uint32_t last_busy_count;
    uint64_t frame_candidates;
    uint64_t sync_misses;
    uint64_t frame_buffer_overflows;
    uint64_t hint_attempts;
    uint64_t hint_recoveries;
    uint64_t full_attempts;
    uint64_t wide_attempts;
    uint64_t wide_recoveries;
    /* PPS time (pps_clock.h), on the decode thread. An edge's anchor comes from the fixed
     * --pps-anchor (replay) or, live, from the device (stored by the reader, __atomic) while
     * pps_marker exists. latest_index: the newest IQ sample index, for the status line's state. */
    struct pps_clock pps;
    struct pps_anchor pps_anchor;
    void *pps_device;
    const char *pps_marker;
    uint64_t latest_index;
    /* Ring-alert diagnostics, opt-in (--ira-output): bursts in the band that gave no IDA frame
     * are read again at their downlink hints for an IRA header; results go to ira_out only. */
    FILE *ira_out;
    double ira_band_hz[2];
    uint64_t ira_band_bursts, ira_unhinted, ira_sync_misses, ira_valid, ira_rejected, ira_cpu_ns;
    /* Live: ira_out is moved to PATH.1 at ira_rotate_bytes (0: never, replay). */
    const char *ira_path;
    uint64_t ira_rotate_bytes, ira_bytes, ira_rotations, ira_write_errors;
    struct ira_feed *ira_feed; /* --feed-ira: valid headers to a local UDP endpoint */
};

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t replay_input = -1;
static atomic_bool replay_stopped;
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "signal handler requires a lock-free flag");
static void drain_bounded(struct replay_state *replay, bool finish);

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec now;
    if (clock_gettime(clock, &now))
        return 0;
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

static bool tick_before(uint64_t first, uint64_t second)
{
    return first != second && second - first < (UINT64_C(1) << 63);
}

static struct fpga_iq_sample *take_frame_buffer(struct bounded_search *bounded)
{
    if (bounded->spare_count)
        return bounded->spare[--bounded->spare_count];
    return malloc(MAX_FRAME_BURST_SAMPLES * sizeof(struct fpga_iq_sample));
}

static void give_frame_buffer(struct bounded_search *bounded, struct fpga_iq_sample *buffer)
{
    if (bounded->spare_count == bounded->spare_capacity) {
        size_t capacity = bounded->spare_capacity ? 2 * bounded->spare_capacity : 64;
        struct fpga_iq_sample **grown =
            (struct fpga_iq_sample **)realloc((void *)bounded->spare, capacity * sizeof *grown);
        if (!grown) {
            free(buffer);
            return;
        }
        bounded->spare = grown;
        bounded->spare_capacity = capacity;
    }
    bounded->spare[bounded->spare_count++] = buffer;
}

static void release_held(struct bounded_search *bounded, struct held_burst *burst)
{
    give_frame_buffer(bounded, burst->samples);
    free(burst);
}

static void clear_bounded(struct bounded_search *bounded)
{
    if (!bounded)
        return;
    bounded->discarded += bounded->held_count + bounded->ready_count;
    for (size_t i = 0; i < bounded->held_count; ++i)
        release_held(bounded, bounded->held[i]);
    bounded->held_count = bounded->ready_count = bounded->recent_count = bounded->recent_next = 0;
    bounded->has_last_sync = false;
    memset(bounded->early, 0, sizeof bounded->early);
    memset(bounded->early_uplink, 0, sizeof bounded->early_uplink);
}

static void release_bounded(struct bounded_search *bounded)
{
    if (!bounded)
        return;
    clear_bounded(bounded);
    for (size_t i = 0; i < bounded->spare_count; ++i)
        free(bounded->spare[i]);
    free((void *)bounded->spare);
    free(bounded);
}

static struct frame_input *alloc_frames(unsigned count)
{
    struct frame_input *frames = calloc(count, sizeof *frames);
    for (unsigned i = 0; frames && i < count; ++i) {
        frames[i].samples = malloc(MAX_FRAME_BURST_SAMPLES * sizeof *frames[i].samples);
        if (!frames[i].samples) {
            while (i--)
                free(frames[i].samples);
            free(frames);
            return NULL;
        }
    }
    return frames;
}

static void free_frames(struct frame_input *frames, unsigned count)
{
    for (unsigned i = 0; frames && i < count; ++i)
        free(frames[i].samples);
    free(frames);
}

static void stop_replay(int signal_number)
{
    (void)signal_number;
    int saved_errno = errno;
    stop_requested = 1;
    atomic_store_explicit(&replay_stopped, true, memory_order_relaxed);
    /* Close the ends used by replay so a signal just before I/O cannot block it. */
    if (replay_input >= 0)
        close((int)replay_input);
    close(STDOUT_FILENO);
    errno = saved_errno;
}

static bool continuity_detail(struct replay_state *replay)
{
    enum { INITIAL_DETAILS = 8, CLOCK_INTERVAL = 256 };
    if (replay->verbose_continuity || replay->detail_logged < INITIAL_DETAILS) {
        if (++replay->detail_logged == INITIAL_DETAILS && !replay->verbose_continuity)
            replay->detail_next_ns = clock_ns(CLOCK_MONOTONIC) + UINT64_C(1000000000);
        return true;
    }
    if (!(replay->detail_suppressed % CLOCK_INTERVAL)) {
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (now >= replay->detail_next_ns) {
            replay->detail_next_ns = now + UINT64_C(1000000000);
            ++replay->detail_logged;
            return true;
        }
    }
    ++replay->detail_suppressed;
    return false;
}

static void write_continuity_summary(const char *command, const struct replay_state *replay)
{
    fprintf(stderr, "%s: continuity_details_logged=%" PRIu64 " continuity_details_suppressed=%" PRIu64 "\n", command,
            replay->detail_logged, replay->detail_suppressed);
}

static void write_stage_summary(const struct stage_timing *timing)
{
    if (!timing)
        return;
    fprintf(stderr,
            "stage: input_calls=%" PRIu64 " input_samples=%" PRIu64 " parse_calls=%" PRIu64 " parse_samples=%" PRIu64
            " record_calls=%" PRIu64 " record_samples=%" PRIu64 " stage_read_cpu_ns=%" PRIu64
            " stage_parse_cpu_ns=%" PRIu64 " stage_continuity_cpu_ns=%" PRIu64 " stage_search_cpu_ns=%" PRIu64
            " stage_event_cpu_ns=%" PRIu64 " stage_clock_floor_ns=%" PRIu64 " stage_register_cpu_ns=%" PRIu64
            " stage_ddr_copy_cpu_ns=%" PRIu64 " stage_rptr_publish_cpu_ns=%" PRIu64 "\n",
            timing->input.calls, timing->input.samples, timing->parse.calls, timing->parse.samples,
            timing->record.calls, timing->record.samples, stage_estimate(timing->input.cpu_ns, &timing->input),
            stage_estimate(timing->parse.cpu_ns, &timing->parse),
            stage_estimate(timing->record.cpu_ns, &timing->record), timing->search_ns,
            timing->event_ns + stage_estimate(timing->flush_ns, &timing->record), timing->clock_pair_ns,
            stage_estimate(timing->registers_ns, &timing->input), stage_estimate(timing->ddr_copy_ns, &timing->input),
            stage_estimate(timing->publish_ns, &timing->input));
}

static void lose_burst(struct replay_state *replay, unsigned slot, const char *reason)
{
    struct burst_state *burst = &replay->slots[slot];
    if (!burst->active)
        return;
    if (continuity_detail(replay))
        fprintf(stderr, "replay: byte %" PRIu64 ": incomplete burst %" PRIu32 " on slot %u (%s)\n", replay->offset,
                burst->burst_id, slot, reason);
    burst->active = false;
    ++replay->incomplete_bursts;
}

static void lose_active_bursts(struct replay_state *replay, const char *reason)
{
    for (unsigned slot = 0; slot < FPGA_RING_SLOT_COUNT; ++slot)
        lose_burst(replay, slot, reason);
}

static void invalidate_input(struct replay_state *replay, const char *reason)
{
    lose_active_bursts(replay, reason);
    clear_sbd_pending(&replay->sbd);
    clear_bounded(replay->bounded);
    replay->allow_leading = false;
    replay->stale_bound = false;
}

enum { TAKEOVER_STALE_MARGIN_TICKS = 625000 }; /* 50 ms at 12.5 MHz (reader rule) */

static void set_takeover_index(struct replay_state *replay, uint64_t sample_index)
{
    replay->stale_bound = true;
    replay->stale_before = sample_index > TAKEOVER_STALE_MARGIN_TICKS ? sample_index - TAKEOVER_STALE_MARGIN_TICKS : 0;
}

static bool record_index(const struct fpga_ring_record *record, uint64_t *index)
{
    switch (record->type) {
    case FPGA_RING_HEARTBEAT:
        *index = record->data.heartbeat.capture_index;
        return true;
    case FPGA_RING_PPS:
        *index = record->data.pps.adc_sample_index;
        return true;
    case FPGA_RING_IQ:
        *index = record->data.iq.sample_index;
        return true;
    case FPGA_RING_HINT:
        *index = record->data.hint.frame_start_index;
        return true;
    default:
        return false;
    }
}

static const int64_t PPS_VALID_FROM_NS = 1735689600LL * 1000000000; /* 2025-01-01, as the feed's time gate */

static bool pps_anchor_now(struct replay_state *replay, struct pps_anchor *anchor)
{
    if (replay->pps_fixed) {
        *anchor = replay->pps_anchor;
        return true;
    }
    void *device = __atomic_load_n(&replay->pps_device, __ATOMIC_ACQUIRE);
    if (!device || !replay->pps_marker || access(replay->pps_marker, F_OK) != 0)
        return false;
    return live_device_sample_clock(device, &anchor->sample_index, &anchor->wall_ns) &&
           anchor->wall_ns >= PPS_VALID_FROM_NS;
}

static void observe_pps(struct replay_state *replay, const struct fpga_ring_record *record)
{
    struct pps_anchor anchor;
    bool anchored = pps_anchor_now(replay, &anchor);
    pps_clock_edge(&replay->pps, record->data.pps.adc_sample_index, record->data.pps.edge_count,
                   record->data.pps.capture_epoch, anchored ? &anchor : NULL);
}

static void write_pps_summary(const char *command, const struct replay_state *replay)
{
    const struct pps_stats *p = &replay->pps.stats;
    if (!p->edges)
        return;
    fprintf(stderr,
            "%s: pps_edges=%" PRIu64 " pps_labelled=%" PRIu64 " pps_unlabelled=%" PRIu64 " pps_ambiguous=%" PRIu64
            " pps_label_jumps=%" PRIu64 " pps_rate_rejects=%" PRIu64 " pps_gaps=%" PRIu64 " pps_missed_edges=%" PRIu64
            " pps_epoch_resets=%" PRIu64 " pps_ppm=%.3f pps_times_locked=%" PRIu64 " pps_times_holdover=%" PRIu64
            " pps_times_unanchored=%" PRIu64,
            command, p->edges, p->labelled, p->unlabelled, p->ambiguous, p->label_jumps, p->rate_rejects, p->gaps,
            p->missed_edges, p->epoch_resets, pps_clock_ppm(&replay->pps), p->stamped[PPS_LOCKED],
            p->stamped[PPS_HOLDOVER], p->stamped[PPS_UNANCHORED]);
    if (p->has_offset)
        fprintf(stderr, " pps_clock_offset_ms=%.3f", p->offset_ms);
    fputc('\n', stderr);
}

static void observe_epoch(struct replay_state *replay, uint32_t epoch)
{
    if (replay->has_epoch && replay->capture_epoch != epoch) {
        drain_bounded(replay, true);
        /* Sample indices restart with the epoch: open ACARS chains cannot continue across it. */
        flush_acars_chains(&replay->sbd, "epoch_change");
        invalidate_input(replay, "capture epoch changed");
        memset(replay->slots, 0, sizeof replay->slots);
        if (replay->bounded) {
            replay->bounded->watermark = 0;
            replay->bounded->clock_valid = false;
            replay->bounded->capture_budget = (struct work_window){0};
        }
        ++replay->epoch_changes;
    }
    replay->capture_epoch = epoch;
    replay->has_epoch = true;
}

static void observe_heartbeat(struct replay_state *replay, const struct fpga_ring_record *record)
{
    uint32_t epoch = record->data.heartbeat.capture_epoch;
    uint64_t index = record->data.heartbeat.capture_index;
    if (!replay->heartbeat_records) {
        replay->first_heartbeat_epoch = epoch;
        replay->first_ring_drops = record->data.heartbeat.ring_drops;
        replay->first_busy_count = record->data.heartbeat.busy_count;
    } else if (replay->last_heartbeat_epoch == epoch && index >= replay->heartbeat_index) {
        uint64_t interval = index - replay->heartbeat_index;
        if (interval < replay->heartbeat_interval_min)
            replay->heartbeat_interval_min = interval;
        if (interval > replay->heartbeat_interval_max)
            replay->heartbeat_interval_max = interval;
    }
    replay->heartbeat_index = index;
    replay->last_heartbeat_epoch = epoch;
    replay->last_ring_drops = record->data.heartbeat.ring_drops;
    replay->last_busy_count = record->data.heartbeat.busy_count;
    replay->unhealthy_heartbeats += record->data.heartbeat.health_flags != 0;
    observe_epoch(replay, epoch);
}

static bool track_leading_iq(struct replay_state *replay, const struct fpga_ring_record *record,
                             struct burst_state *burst)
{
    uint64_t index = record->data.iq.sample_index;
    uint32_t id = record->data.iq.burst_id;
    uint16_t count = record->data.iq.sample_count;
    uint16_t sequence = record->data.iq.chunk_sequence;
    bool same_burst = burst->window_tail && burst->burst_id == id;
    bool sequence_gap = same_burst && sequence != burst->next_sequence;
    bool index_gap = same_burst && count && burst->has_sample_index && index != burst->next_sample_index;
    ++replay->leading_chunks;
    replay->leading_loss_flags += record->data.iq.loss;
    replay->leading_sequence_gaps += sequence_gap;
    replay->leading_index_gaps += index_gap;
    burst->window_tail = !(record->flags & FPGA_RING_LAST);
    burst->burst_id = id;
    burst->next_sequence = (uint16_t)(sequence + 1u);
    burst->has_sample_index = count || (same_burst && burst->has_sample_index);
    if (count)
        burst->next_sample_index = index + (uint64_t)count * ADC_TICKS_PER_SAMPLE;
    return record->data.iq.loss || sequence_gap || index_gap;
}

/* Return whether this chunk belongs to a degraded burst. */
static bool track_iq(struct replay_state *replay, const struct fpga_ring_record *record, bool leading)
{
    struct burst_state *burst = &replay->slots[record->slot];
    uint32_t burst_id = record->data.iq.burst_id;
    uint16_t sequence = record->data.iq.chunk_sequence;
    uint16_t sample_count = record->data.iq.sample_count;
    uint64_t index = record->data.iq.sample_index;
    const char *gap = NULL;
    /* A leading chunk's loss flag reports drops before the window or takeover: counted there. */
    if (leading)
        return track_leading_iq(replay, record, burst);
    if (record->data.iq.loss)
        ++replay->iq_loss_records;

    if (record->flags & FPGA_RING_FIRST) {
        ++replay->bursts_started;
        lose_burst(replay, record->slot, "new first chunk");
        *burst = (struct burst_state){.active = true, .seen_first = true, .burst_id = burst_id};
    } else if (!burst->active) {
        gap = "missing first chunk";
        ++replay->orphaned_chunks;
    } else if (burst->burst_id != burst_id) {
        gap = "burst ID changed";
    } else {
        if (burst->next_sequence != sequence) {
            gap = "unexpected chunk sequence";
            ++replay->sequence_gaps;
        }
        if (sample_count && burst->has_sample_index && burst->next_sample_index != index) {
            if (!gap)
                gap = "unexpected sample index";
            ++replay->index_gaps;
        }
    }

    if (gap) {
        if (continuity_detail(replay))
            fprintf(stderr,
                    "replay: byte %" PRIu64 ": IQ discontinuity on slot %u,"
                    " burst %" PRIu32 ", chunk %u (%s)\n",
                    replay->offset, (unsigned)record->slot, burst_id, (unsigned)sequence, gap);
        ++replay->discontinuities;
        lose_burst(replay, record->slot, gap);
        return true;
    }
    if (record->data.iq.loss)
        burst->degraded = true;
    if (sample_count) {
        burst->has_sample_index = true;
        burst->next_sample_index = index + (uint64_t)sample_count * ADC_TICKS_PER_SAMPLE;
    }
    burst->next_sequence = (uint16_t)(sequence + 1u);
    burst->active = !(record->flags & FPGA_RING_LAST);
    if (!burst->active) {
        ++replay->completed_bursts;
        replay->damaged_bursts += burst->degraded;
    }
    return burst->degraded;
}

static void collect_synthetic_fragment(struct synthetic_message *message, const char *bits,
                                       const struct replay_state *replay, int32_t frequency_offset)
{
    struct ida_fragment fragment;
    if (!downlink_ida_fragment(bits, &fragment)) {
        message->error = "unsupported frame or IDA checksum mismatch";
        return;
    }
    ++message->crc_valid_fragments;
    if (message->error)
        return;

    /* The supplied transfer uses one epoch and carrier, with zero ancillary header bits. */
    const uint32_t synthetic_header_mask = UINT32_C(0x171f0);
    if (!replay->has_epoch || (fragment.header & ~synthetic_header_mask) || message->complete ||
        fragment.sequence != message->fragments || fragment.length > sizeof message->bytes - message->length) {
        message->error = "invalid IDA fragment order or synthetic profile header";
        return;
    }
    if (!message->fragments) {
        message->epoch = replay->capture_epoch;
        message->frequency_offset = frequency_offset;
    } else if (message->epoch != replay->capture_epoch || message->frequency_offset != frequency_offset) {
        message->error = "IDA fragments span multiple epochs or carriers";
        return;
    }
    memcpy(message->bytes + message->length, fragment.payload, fragment.length);
    message->length += fragment.length;
    ++message->fragments;
    message->complete = !fragment.continuation;
}

static void write_ida(struct replay_state *replay, const struct recovered_ida *recovered,
                      const struct ida_origin *origin, uint8_t slot)
{
    const struct ida_fragment *fragment = &recovered->fragment;
    if (replay->output == REPLAY_ACARS || replay->output == REPLAY_SBD_MESSAGES) {
        if (replay->has_epoch)
            consume_ida_fragment(&replay->sbd, fragment, origin, replay->lo_hz, replay->sink,
                                 replay->output == REPLAY_SBD_MESSAGES);
        return;
    }

    printf("{\"kind\":\"ida_fragment\",\"direction\":\"%s\",\"slot\":%u,\"burst_id\":%" PRIu32,
           origin->uplink ? "uplink" : "downlink", (unsigned)slot, origin->burst_id);
    if (replay->has_epoch)
        printf(",\"capture_epoch\":%" PRIu32, origin->epoch);
    if (origin->time_quality) {
        char utc[40];
        pps_format_utc(origin->rx_time_ns, utc, sizeof utc);
        printf(",\"rx_time_utc\":\"%s\",\"time_quality\":\"%s\"", utc,
               pps_quality_name((enum pps_quality)origin->time_quality));
    }
    printf(",\"sync_sample_index\":%" PRIu64 ",\"sync_bit_errors\":%u,\"bch_corrected_bits\":%u"
           ",\"carrier_offset_hz\":%.1f,\"frame_bits_msb_first\":\"%s\",\"ida_crc_ok\":true"
           ",\"ida_header\":%" PRIu32 ",\"sequence\":%u,\"continuation\":%s,\"payload_hex\":\"",
           origin->sync_index, recovered->sync_bit_errors, fragment->corrected_bits, origin->carrier_offset_hz,
           recovered->bits, fragment->header, fragment->sequence, fragment->continuation ? "true" : "false");
    for (size_t i = 0; i < fragment->length; ++i)
        printf("%02x", (unsigned)fragment->payload[i]);
    fputs("\"}\n", stdout);
}

static void emit_ida(struct replay_state *replay, const struct recovered_ida *recovered,
                     const struct ida_origin *origin, uint8_t slot)
{
    uint64_t started = replay->timing ? thread_cpu_ns() : 0;
    struct ida_origin stamped = *origin;
    int64_t utc_ns = 0;
    enum pps_quality quality = pps_clock_stamp(&replay->pps, origin->sync_index, origin->epoch, &utc_ns);
    if (quality != PPS_UNANCHORED) {
        stamped.time_quality = (uint8_t)quality;
        stamped.rx_time_ns = utc_ns;
    }
    origin = &stamped;
    if (replay->status) {
        struct status_fragment fragment = {
            .freq_hz = replay->lo_hz + origin->carrier_offset_hz,
            .uplink = origin->uplink,
            .magnitude = origin->magnitude,
            .noise = origin->noise,
            .header = recovered->fragment.header,
            .length = (uint8_t)recovered->fragment.length,
        };
        if (origin->time_quality) {
            fragment.wall_time = (double)origin->rx_time_ns / 1e9;
        } else {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            fragment.wall_time = (double)now.tv_sec + (double)now.tv_nsec / 1e9;
        }
        memcpy(fragment.payload, recovered->fragment.payload,
               recovered->fragment.length < sizeof fragment.payload ? recovered->fragment.length
                                                                    : sizeof fragment.payload);
        status_fragment(replay->status, &fragment);
    }
    write_ida(replay, recovered, origin, slot);
    if (started)
        replay->timing->event_ns += stage_elapsed(started, thread_cpu_ns());
}

static struct ida_origin ida_source(const struct replay_state *replay, const struct burst_samples *input,
                                    const struct recovered_ida *recovered, uint32_t id, bool uplink)
{
    return (struct ida_origin){
        .sync_index = input->first_index + recovered->sync_sample * ADC_TICKS_PER_SAMPLE,
        .carrier_offset_hz = recovered->residual_hz - (double)input->frequency_offset * (12500000.0 / 4294967296.0),
        .sync_energy = recovered->sync_energy,
        .magnitude = input->magnitude,
        .noise = input->noise,
        .burst_id = id,
        .epoch = replay->capture_epoch,
        .uplink = uplink,
    };
}

/* --ira-band LOW_HZ HIGH_HZ: both positive, low below high. */
static bool parse_ira_band(const char *low, const char *high, double band[2])
{
    char *end_low, *end_high;
    band[0] = strtod(low, &end_low);
    band[1] = strtod(high, &end_high);
    return !*end_low && !*end_high && band[0] > 0 && band[1] > band[0];
}

enum { IRA_ROTATE_BYTES = 4 * 1024 * 1024 }; /* live: two files of at most 4 MiB in RAM (/tmp) */

/* --ira-output never overwrites (the recording itself, say): replay refuses an existing file; live
 * keeps one previous file, renaming an existing regular file to PATH.1 (replacing an older one). */
static FILE *open_ira_output(const char *path, bool keep_previous, const char *command)
{
    struct stat info;
    if (keep_previous && lstat(path, &info) == 0) {
        char previous[4096];
        int n = snprintf(previous, sizeof previous, "%s.1", path);
        if (!S_ISREG(info.st_mode) || n < 0 || (size_t)n >= sizeof previous || rename(path, previous) != 0) {
            fprintf(stderr, "%s: --ira-output %s exists and cannot be moved to %s.1\n", command, path, path);
            return NULL;
        }
    }
    FILE *file = fopen(path, "wx");
    if (!file) {
        fprintf(stderr, "%s: --ira-output %s: %s%s\n", command, path, strerror(errno),
                errno == EEXIST ? " (it never overwrites a file)" : "");
        return NULL;
    }
    return file;
}

/* One diagnostics line: a validated header ("ira") or the reason it failed ("ira_reject"). */
static void ira_write_line(struct replay_state *replay, const struct ira_candidate *read, uint64_t sync_index,
                           double carrier_hz, uint32_t burst_id, uint8_t slot)
{
    const struct ira_header *h = &read->header;
    char line[1024];
    size_t n = 0;
#define IRA_APPEND(...)                                                                                                \
    do {                                                                                                               \
        int add_ = n < sizeof line ? snprintf(line + n, sizeof line - n, __VA_ARGS__) : 0;                             \
        n = add_ > 0 ? n + (size_t)add_ : sizeof line;                                                                 \
    } while (0)
    IRA_APPEND("{\"kind\":\"%s\",\"slot\":%u,\"burst_id\":%" PRIu32, read->reject ? "ira_reject" : "ira",
               (unsigned)slot, burst_id);
    if (replay->has_epoch)
        IRA_APPEND(",\"capture_epoch\":%" PRIu32, replay->capture_epoch);
    int64_t utc_ns = 0;
    enum pps_quality quality = pps_clock_time(&replay->pps, sync_index, replay->capture_epoch, &utc_ns);
    if (quality != PPS_UNANCHORED) {
        char utc[40];
        pps_format_utc(utc_ns, utc, sizeof utc);
        IRA_APPEND(",\"rx_time_utc\":\"%s\",\"time_quality\":\"%s\"", utc, pps_quality_name(quality));
    }
    IRA_APPEND(",\"sync_sample_index\":%" PRIu64 ",\"carrier_hz\":%.1f,\"residual_hz\":%d,\"sync_bit_errors\":%u",
               sync_index, carrier_hz, read->residual_hz, read->sync_bit_errors);
    if (read->reject) {
        IRA_APPEND(",\"reason\":\"%s\",\"symbols\":%zu", read->reject, read->symbols);
    } else {
        double radial = sqrt((double)h->x * h->x + (double)h->y * h->y);
        IRA_APPEND(",\"corrected_bits\":[%u,%u,%u],\"sat\":%u,\"beam\":%u,\"position_type\":\"%s\""
                   ",\"xyz_4km\":[%d,%d,%d],\"lat\":%.3f,\"lon\":%.3f,\"rai\":%u,\"unk\":%u,\"sb\":%u",
                   h->corrected[0], h->corrected[1], h->corrected[2], h->sat, h->beam,
                   h->satellite ? "satellite" : "footprint", h->x, h->y, h->z, atan2(h->z, radial) * 180 / M_PI,
                   atan2(h->y, h->x) * 180 / M_PI, h->rai, h->unk, h->sb);
        IRA_APPEND(",\"sig_level\":%.2f", read->sync_energy > 0 ? 10 * log10(read->sync_energy / 12.0) - 90.3 : 0);
        if (read->has_frame_frequency)
            IRA_APPEND(",\"frame_residual_hz\":%.2f,\"frame_sigma_hz\":%.2f,\"frame_crlb_hz\":%.3f"
                       ",\"frame_symbols\":%zu,\"frame_ambiguous\":%s",
                       read->frame_residual_hz, read->frame_sigma_hz, read->frame_crlb_hz, read->frame_symbols,
                       read->frame_ambiguous ? "true" : "false");
    }
    IRA_APPEND(",\"header_bits_msb_first\":\"%s\"}\n", read->bits);
#undef IRA_APPEND
    if (n >= sizeof line) { /* cannot happen with these fields; never write a cut line */
        ++replay->ira_write_errors;
        return;
    }
    if (fwrite(line, 1, n, replay->ira_out) != n)
        ++replay->ira_write_errors;
    replay->ira_bytes += n;
    if (replay->ira_rotate_bytes) {
        /* Live: whole lines reach the file at once, and past the cap PATH becomes PATH.1 and a new PATH
         * starts. If that fails the IRA output stops; the aircraft path is unaffected. */
        if (fflush(replay->ira_out))
            ++replay->ira_write_errors;
        if (replay->ira_bytes >= replay->ira_rotate_bytes) {
            if (fclose(replay->ira_out))
                ++replay->ira_write_errors;
            replay->ira_out = open_ira_output(replay->ira_path, true, "ira");
            replay->ira_bytes = 0;
            if (replay->ira_out)
                ++replay->ira_rotations;
            else
                ++replay->ira_write_errors;
        }
    }
}

/* Without PPS time: the system clock as of sample INDEX in EPOCH, from a (sample index, system clock)
 * pair read now, less the samples since INDEX at the nominal rate. The decode's own delay drops out;
 * what is left is the sample rate's offset from nominal times that delay (under a millisecond at the
 * usual sub-second delay; at most IRA_SAMPLE_CLOCK_MAX_AGE is accepted). Live: the device's pair, taken only within EPOCH (a soft reset restarts the
 * sample index) and only after INDEX; a clock step moves the time with the clock, as it would any
 * reading. Replay: the --pps-anchor pair, at any distance. False without a pair. */
#define IRA_SAMPLE_CLOCK_MAX_AGE (30 * 12500000ULL) /* ticks: 30 s */

static bool ira_sample_clock_time(struct replay_state *replay, uint64_t index, uint32_t epoch, int64_t *utc_ns)
{
    struct pps_anchor now;
    if (replay->pps_fixed) {
        now = replay->pps_anchor;
    } else {
        void *device = __atomic_load_n(&replay->pps_device, __ATOMIC_ACQUIRE);
        if (!device || live_device_read_register(device, THAUMAS_EPOCH) != epoch ||
            !live_device_sample_clock(device, &now.sample_index, &now.wall_ns) ||
            live_device_read_register(device, THAUMAS_EPOCH) != epoch || now.sample_index < index ||
            now.sample_index - index > IRA_SAMPLE_CLOCK_MAX_AGE)
            return false;
    }
    double ticks = now.sample_index >= index ? (double)(now.sample_index - index) : -(double)(index - now.sample_index);
    *utc_ns = now.wall_ns - llround(ticks / PPS_NOMINAL_RATE * 1e9);
    return true;
}

/* A valid header to the local feed (ira_feed.h), with the burst's time: the PPS time of the sync,
 * else the system clock as of the sync sample, else the system clock now. */
static void ira_feed_header(struct replay_state *replay, const struct ira_candidate *read, uint64_t sync_index,
                            double carrier_hz)
{
    const struct ira_header *h = &read->header;
    struct ira_feed_decode decode = {
        .sat = h->sat,
        .beam = h->beam,
        .sb = h->sb,
        .corrected = h->corrected[0] + h->corrected[1] + h->corrected[2],
        .satellite = h->satellite,
        .x = h->x,
        .y = h->y,
        .z = h->z,
        /* the carrier measured over the whole frame, else the UW's (a valid read always has the frame's) */
        .freq_hz = carrier_hz + (read->has_frame_frequency ? read->frame_residual_hz : read->residual_hz),
        .freq_sigma_hz = read->has_frame_frequency ? read->frame_sigma_hz : 0,
        /* the ACARS feeds' relative level: the sync-word energy (12 symbols) in dB */
        .level_db = read->sync_energy > 0 ? 10 * log10(read->sync_energy / 12.0) - 90.3 : 0,
        .sync_index = sync_index,
        .epoch = replay->capture_epoch,
    };
    switch (pps_clock_time(&replay->pps, sync_index, replay->capture_epoch, &decode.utc_ns)) {
    case PPS_LOCKED:
        decode.time_quality = IRA_TIME_PPS_LOCKED;
        break;
    case PPS_HOLDOVER:
        decode.time_quality = IRA_TIME_HOLDOVER;
        break;
    case PPS_UNANCHORED:
        if (ira_sample_clock_time(replay, sync_index, replay->capture_epoch, &decode.utc_ns)) {
            decode.time_quality = IRA_TIME_SYSTEM_CLOCK;
        } else {
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            decode.utc_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
            decode.time_quality = IRA_TIME_DECODE;
        }
        break;
    }
    ira_feed_decode(replay->ira_feed, &decode);
}

static void ira_read(struct replay_state *replay, const struct burst_samples *input,
                     const struct fpga_iq_sample *samples, double carrier_hz, uint32_t burst_id, uint8_t slot)
{
    if (replay->ira_feed) /* time passes for the held decodes, ring alert or not */
        ira_feed_advance(replay->ira_feed, input->first_index, replay->capture_epoch);
    if (!input->downlink_hints.count) {
        ++replay->ira_unhinted;
        return;
    }
    struct ira_candidate read;
    if (!recover_ira(samples, input->count, input->downlink_hints.samples, input->downlink_hints.count, &read)) {
        ++replay->ira_sync_misses;
        return;
    }
    if (read.reject)
        ++replay->ira_rejected;
    else
        ++replay->ira_valid;
    uint64_t sync_index = input->first_index + read.sync_sample * ADC_TICKS_PER_SAMPLE;
    if (replay->ira_out)
        ira_write_line(replay, &read, sync_index, carrier_hz, burst_id, slot);
    if (replay->ira_feed && !read.reject)
        ira_feed_header(replay, &read, sync_index, carrier_hz);
}

/* After the aircraft search missed a burst in the band: its ring-alert header, if any, to the
 * diagnostics file (--ira-output) and the local feed (--feed-ira). Nothing else changes; paging is
 * never read. */
static void ira_candidate(struct replay_state *replay, const struct burst_samples *input,
                          const struct fpga_iq_sample *samples, uint32_t burst_id, uint8_t slot)
{
    double carrier_hz = replay->lo_hz - (double)input->frequency_offset * (12500000.0 / 4294967296.0);
    if (carrier_hz < replay->ira_band_hz[0] || carrier_hz > replay->ira_band_hz[1])
        return;
    ++replay->ira_band_bursts;
    uint64_t started = thread_cpu_ns();
    ira_read(replay, input, samples, carrier_hz, burst_id, slot);
    uint64_t elapsed = stage_elapsed(started, thread_cpu_ns());
    replay->ira_cpu_ns += elapsed;
    /* The live ladder's CPU budget counts this thread's CPU in the second: leave this work out of it,
     * so the aircraft search never gets less budget with the ring-alert options. */
    if (replay->bounded)
        replay->bounded->budget_cpu_mark += elapsed;
}

static bool recover_hinted(struct replay_state *replay, const struct burst_samples *input,
                           const struct fpga_iq_sample *samples, struct recovered_ida *recovered, bool *uplink)
{
    *uplink = false;
    if (input->uplink_hints.count) {
        ++replay->hint_attempts;
        *uplink = recover_ida_hints(samples, input->count, input->uplink_hints.samples, input->uplink_hints.count,
                                    IDA_HINT_UPLINK, recovered);
        replay->hint_recoveries += *uplink;
        if (*uplink)
            return true;
    }
    if (!input->downlink_hints.count)
        return false;
    ++replay->hint_attempts;
    enum ida_hint_search search = replay->search == IDA_SEARCH_WIDE_HINT_FIRST || replay->search == IDA_SEARCH_WIDE_FULL
                                      ? IDA_HINT_DOWNLINK_WIDE
                                      : IDA_HINT_DOWNLINK;
    bool found = recover_ida_hints(samples, input->count, input->downlink_hints.samples, input->downlink_hints.count,
                                   search, recovered);
    replay->hint_recoveries += found;
    return found;
}

static void recover_live_fragment(struct replay_state *replay, const struct frame_input *frame,
                                  const struct fpga_ring_record *record)
{
    const struct burst_samples *input = &frame->input;
    struct recovered_ida recovered;
    bool uplink;
    uint64_t started = replay->timing ? thread_cpu_ns() : 0;
    bool found = recover_hinted(replay, input, frame->samples, &recovered, &uplink);
    if (!found && replay->search != IDA_SEARCH_HINT_WINDOW) {
        ++replay->full_attempts;
        found = recover_downlink_ida(frame->samples, input->count, &recovered);
    }
    if (!found && replay->search == IDA_SEARCH_WIDE_FULL) {
        ++replay->wide_attempts;
        found = recover_ida_wide(frame->samples, input->count, replay->uplink, &recovered, &uplink);
        replay->wide_recoveries += found;
    }
    if (started)
        replay->timing->search_ns += stage_elapsed(started, thread_cpu_ns());
    if (!found) {
        ++replay->sync_misses;
        if (replay->ira_out || replay->ira_feed)
            ira_candidate(replay, input, frame->samples, record->data.iq.burst_id, record->slot);
        return;
    }
    ++replay->frame_candidates;
    struct ida_origin origin = ida_source(replay, input, &recovered, record->data.iq.burst_id, uplink);
    emit_ida(replay, &recovered, &origin, record->slot);
}

/* Worker CPU budget for the expensive ladder levels: below LADDER_BUDGET_CPU_NS (85% of one core) in this
 * wall second. */
static bool ladder_budget_allows(struct replay_state *replay)
{
    struct bounded_search *bounded = replay->bounded;
    if (!replay->ladder_budget)
        return true;
    uint64_t now = clock_ns(CLOCK_MONOTONIC), cpu = thread_cpu_ns();
    uint64_t second = now / UINT64_C(1000000000);
    if (bounded->budget_second != second) {
        bounded->budget_second = second;
        bounded->budget_cpu_mark = cpu;
    }
    if (cpu - bounded->budget_cpu_mark < LADDER_BUDGET_CPU_NS)
        return true;
    ++bounded->ladder_budget_skips;
    return false;
}

/* L0 is exactly the downlink-only hint search, so every level returns what L0 returns whenever L0
 * finds a fragment; higher levels only search bursts L0 missed. Returns NULL after an L0 hit. */
static const char *recover_ladder(struct replay_state *replay, const struct burst_samples *input,
                                  const struct fpga_iq_sample *samples, struct recovered_ida *recovered, bool *uplink,
                                  bool *found)
{
    struct bounded_search *bounded = replay->bounded;
    *uplink = false;
    if (input->downlink_hints.count) {
        ++replay->hint_attempts;
        *found = recover_ida_hints(samples, input->count, input->downlink_hints.samples, input->downlink_hints.count,
                                   IDA_HINT_DOWNLINK, recovered);
        replay->hint_recoveries += *found;
        if (*found)
            return NULL;
    }
    int level = __atomic_load_n(&replay->ladder_level, __ATOMIC_RELAXED);
    if (replay->ladder_budget && __atomic_load_n(&replay->ladder_trigger_ns, __ATOMIC_ACQUIRE)) {
        uint64_t trigger = __atomic_exchange_n(&replay->ladder_trigger_ns, 0, __ATOMIC_ACQ_REL);
        uint64_t now = clock_ns(CLOCK_MONOTONIC);
        if (trigger && now >= trigger) {
            ladder_history_latency(&replay->ladder_history, now - trigger);
        }
    }
    static const char *const names[] = {"hint", "ladder_uplink", "ladder_wide_hint", "ladder_wide"};
    enum ida_hint_search second = replay->hint_track ? IDA_HINT_DOWNLINK_TRACKED : IDA_HINT_DOWNLINK_WIDE;
    for (int step = 1; step <= level && step <= 3; ++step) {
        if (step == 1 && !input->uplink_hints.count)
            continue;
        if (step == 2 && !input->downlink_hints.count)
            continue;
        if (step >= 2 && !ladder_budget_allows(replay))
            break;
        ++bounded->ladder_tries[step];
        uint64_t started = thread_cpu_ns();
        if (step == 1) {
            *found = recover_ida_hints(samples, input->count, input->uplink_hints.samples, input->uplink_hints.count,
                                       IDA_HINT_UPLINK, recovered);
            *uplink = *found;
        } else if (step == 2) {
            *found = recover_ida_hints(samples, input->count, input->downlink_hints.samples,
                                       input->downlink_hints.count, second, recovered);
            if (*found && replay->hint_track) {
                ++bounded->ladder_found[2];
                bounded->ladder_cpu_ns[2] += stage_elapsed(started, thread_cpu_ns());
                return "ladder_track";
            }
            if (!*found && replay->hint_track == HINT_TRACK_THEN_WIDE)
                *found = recover_ida_hints(samples, input->count, input->downlink_hints.samples,
                                           input->downlink_hints.count, IDA_HINT_DOWNLINK_SHIFTED, recovered);
        } else {
            *found = recover_downlink_ida(samples, input->count, recovered);
            if (!*found)
                *found = recover_ida_wide(samples, input->count, true, recovered, uplink);
        }
        bounded->ladder_cpu_ns[step] += stage_elapsed(started, thread_cpu_ns());
        if (*found) {
            ++bounded->ladder_found[step];
            return names[step];
        }
    }
    return "ladder_miss";
}

static const char *recover_bounded(struct replay_state *replay, const struct held_burst *burst,
                                   struct recovered_ida *recovered, bool *uplink, bool *found)
{
    struct bounded_search *bounded = replay->bounded;
    const struct burst_samples *input = &burst->input;
    *found = false;
    if (input->count < MIN_IDA_SAMPLES)
        return "short";
    if (replay->ladder_max >= 0) {
        const char *outcome = recover_ladder(replay, input, burst->samples, recovered, uplink, found);
        if (*found || outcome)
            return outcome ? outcome : "hint";
    } else {
        *found = recover_hinted(replay, input, burst->samples, recovered, uplink);
        if (*found)
            return "hint";
    }
    if (!bounded->config.rate)
        return "disabled";

    unsigned work = input->count < bounded->config.limit ? (unsigned)input->count : bounded->config.limit;
    uint64_t second = bounded->watermark / ADC_TICKS_PER_SECOND;
    struct work_window *capture = &bounded->capture_budget;
    if (capture->second != second)
        *capture = (struct work_window){.second = second};
    if (work > bounded->config.rate - capture->used) {
        ++bounded->skipped;
        return "capture_budget";
    }
    if (replay->sink) {
        /* A live reader draining a backlog also has a wall-clock work limit. */
        struct work_window *wall = &bounded->wall_budget;
        second = clock_ns(CLOCK_MONOTONIC) / UINT64_C(1000000000);
        if (wall->second != second)
            *wall = (struct work_window){.second = second};
        if (work > bounded->config.rate - wall->used) {
            ++bounded->wall_skipped;
            return "wall_budget";
        }
        wall->used += work;
    }
    capture->used += work;
    ++bounded->attempts;
    bounded->samples += work;
    bounded->capped += work < input->count;
    uint64_t started = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    *found = recover_downlink_ida(burst->samples, work, recovered);
    uint64_t ended = clock_ns(CLOCK_THREAD_CPUTIME_ID);
    if (ended > started)
        bounded->cpu_ns += ended - started;
    bounded->recovered += *found;
    if (*found)
        return "fallback";
    return work < input->count ? "capped_miss" : "fallback_miss";
}

static bool duplicate_ida(const struct bounded_search *bounded, const struct ordered_ida *ida)
{
    const struct ida_fragment *fragment = &ida->recovered.fragment;
    for (size_t i = 0; i < bounded->recent_count; ++i) {
        const struct ida_origin *prior = &bounded->recent[i].origin;
        const struct ida_fragment *previous = &bounded->recent[i].fragment;
        if (ida->origin.sync_index - prior->sync_index <= ADC_TICKS_PER_SECOND / 1000 &&
            ida->origin.uplink == prior->uplink && ida->origin.epoch == prior->epoch &&
            fabs(ida->origin.carrier_offset_hz - prior->carrier_offset_hz) <= 2000 &&
            fragment->header == previous->header && fragment->length == previous->length &&
            memcmp(fragment->payload, previous->payload, fragment->length) == 0)
            return true;
    }
    return false;
}

static void release_ida(struct replay_state *replay)
{
    struct bounded_search *bounded = replay->bounded;
    struct ordered_ida ida = bounded->ready[0];
    --bounded->ready_count;
    memmove(bounded->ready, bounded->ready + 1, bounded->ready_count * sizeof bounded->ready[0]);
    if (bounded->has_last_sync && tick_before(ida.origin.sync_index, bounded->last_sync)) {
        ++bounded->order_skips;
        return;
    }
    bounded->last_sync = ida.origin.sync_index;
    bounded->has_last_sync = true;
    if (duplicate_ida(bounded, &ida)) {
        ++bounded->duplicates;
        return;
    }
    size_t slot = bounded->recent_next;
    bounded->recent[slot].fragment = ida.recovered.fragment;
    bounded->recent[slot].origin = ida.origin;
    bounded->recent_next = (slot + 1) % BOUNDED_PENDING;
    if (bounded->recent_count < BOUNDED_PENDING)
        ++bounded->recent_count;
    ++replay->frame_candidates;
    emit_ida(replay, &ida.recovered, &ida.origin, ida.slot);
}

static void recover_held(struct replay_state *replay)
{
    struct bounded_search *bounded = replay->bounded;
    struct held_burst *burst = bounded->held[0];
    ++replay->bursts_searched;
    replay->bursts_hinted += burst->input.downlink_hints.count || burst->input.uplink_hints.count;
    --bounded->held_count;
    memmove((void *)bounded->held, (const void *)(bounded->held + 1), bounded->held_count * sizeof bounded->held[0]);
    struct ordered_ida ida;
    bool uplink = false, found;
    uint64_t started = thread_cpu_ns();
    const char *outcome = recover_bounded(replay, burst, &ida.recovered, &uplink, &found);
    uint64_t elapsed = stage_elapsed(started, thread_cpu_ns());
    bounded->search_ns += elapsed;
    if (replay->timing)
        replay->timing->search_ns += elapsed;
    if (bounded->config.trace)
        fprintf(stderr,
                "search: epoch=%" PRIu32 " slot=%u burst=%" PRIu32 " first=%" PRIu64
                " samples=%zu dl=%zu ul=%zu result=%s\n",
                replay->capture_epoch, (unsigned)burst->slot, burst->id, burst->input.first_index, burst->input.count,
                burst->input.downlink_hints.count, burst->input.uplink_hints.count, outcome);
    if (found) {
        ida.origin = ida_source(replay, &burst->input, &ida.recovered, burst->id, uplink);
        ida.slot = burst->slot;
        if (bounded->ready_count == BOUNDED_PENDING) {
            ++bounded->forced_drains;
            release_ida(replay);
        }
        size_t at = bounded->ready_count++;
        while (at && tick_before(ida.origin.sync_index, bounded->ready[at - 1].origin.sync_index)) {
            bounded->ready[at] = bounded->ready[at - 1];
            --at;
        }
        bounded->ready[at] = ida;
    } else {
        ++replay->sync_misses;
        if (replay->ira_out || replay->ira_feed)
            ira_candidate(replay, &burst->input, burst->samples, burst->id, burst->slot);
    }
    release_held(bounded, burst);
}

static void hold_burst(struct replay_state *replay, struct frame_input *frame, const struct fpga_ring_record *record)
{
    struct bounded_search *bounded = replay->bounded;
    if (!replay->has_epoch) {
        ++bounded->unkeyed;
        return;
    }
    /* The completed burst takes the slot's buffer instead of a copy. The slot's samples are
     * not read again before its next FIRST chunk resets the count (track_iq makes any other chunk
     * a degraded gap), so a fresh buffer is equivalent. */
    struct held_burst *burst = malloc(sizeof *burst);
    struct fpga_iq_sample *fresh = burst ? take_frame_buffer(bounded) : NULL;
    if (!fresh) {
        free(burst);
        ++bounded->allocation_failures;
        return;
    }
    *burst = (struct held_burst){.input = frame->input,
                                 .queued_at = bounded->watermark,
                                 .id = record->data.iq.burst_id,
                                 .slot = record->slot,
                                 .samples = frame->samples};
    frame->samples = fresh;
    while (bounded->held_count >= BOUNDED_PENDING) { /* runs at most once: held_count never exceeds the limit */
        ++bounded->forced_drains;
        recover_held(replay);
    }
    size_t at = bounded->held_count++;
    while (at && tick_before(burst->input.first_index, bounded->held[at - 1]->input.first_index)) {
        bounded->held[at] = bounded->held[at - 1];
        --at;
    }
    bounded->held[at] = burst;
    ++bounded->queued;
}

static void drain_bounded(struct replay_state *replay, bool finish)
{
    struct bounded_search *bounded = replay->bounded;
    if (!bounded)
        return;
    while (bounded->held_count && (finish || bounded->watermark - bounded->held[0]->queued_at >= BOUNDED_HOLD_TICKS))
        recover_held(replay);
    while (bounded->ready_count) {
        uint64_t index = bounded->ready[0].origin.sync_index;
        if (!finish && (!bounded->clock_valid || tick_before(bounded->raw_tick, index) ||
                        bounded->raw_tick - index < BOUNDED_ORDER_TICKS ||
                        (bounded->held_count && !tick_before(index, bounded->held[0]->input.first_index))))
            break;
        release_ida(replay);
    }
}

static bool save_hint(struct burst_samples *input, uint64_t index, bool uplink, size_t limit)
{
    struct hint_offsets *hints = uplink ? &input->uplink_hints : &input->downlink_hints;
    if (tick_before(index, input->first_index))
        return false;
    uint64_t ticks = index - input->first_index;
    if (ticks % ADC_TICKS_PER_SAMPLE || ticks / ADC_TICKS_PER_SAMPLE >= MAX_FRAME_BURST_SAMPLES)
        return false;
    size_t offset = (size_t)(ticks / ADC_TICKS_PER_SAMPLE);
    for (size_t i = 0; i < hints->count; ++i) {
        if (hints->samples[i] == offset)
            return true;
    }
    if (hints->count == limit)
        return false;
    hints->samples[hints->count++] = offset;
    return true;
}

static void apply_early_hint_slots(struct bounded_search *bounded, struct early_hint *hints,
                                   struct burst_samples *input, const struct fpga_ring_record *record,
                                   uint64_t *applied, uint64_t *rejected)
{
    for (size_t i = 0; i < EARLY_HINTS_PER_SLOT; ++i) {
        struct early_hint *hint = &hints[i];
        if (!hint->active || hint->burst != record->data.iq.burst_id)
            continue;
        hint->active = false;
        if (bounded->watermark - hint->received_at <= BOUNDED_HOLD_TICKS &&
            save_hint(input, hint->index, hint->uplink, EARLY_HINTS_PER_SLOT))
            ++*applied;
        else
            ++*rejected;
    }
}

static void apply_early_hints(struct bounded_search *bounded, struct burst_samples *input,
                              const struct fpga_ring_record *record)
{
    apply_early_hint_slots(bounded, bounded->early[record->slot], input, record, &bounded->early_hints,
                           &bounded->rejected_hints);
    apply_early_hint_slots(bounded, bounded->early_uplink[record->slot], input, record, &bounded->ul_early_hints,
                           &bounded->ul_rejected_hints);
}

static void collect_frame(struct replay_state *replay, struct frame_input *frame, const struct fpga_ring_record *record,
                          bool degraded, struct synthetic_message *message)
{
    struct burst_samples *input = &frame->input;
    if (record->flags & FPGA_RING_FIRST) {
        input->count = 0;
        input->downlink_hints.count = 0;
        input->uplink_hints.count = 0;
        input->overflow = false;
        input->frequency_offset = record->data.iq.frequency_offset;
        input->magnitude = record->data.iq.magnitude_raw;
        input->noise = record->data.iq.noise_raw;
    }
    if (degraded || input->overflow)
        return;
    size_t count = record->data.iq.sample_count;
    if (count > MAX_FRAME_BURST_SAMPLES - input->count) {
        input->overflow = true;
        ++replay->frame_buffer_overflows;
        return;
    }
    if (!input->count && count) {
        input->first_index = record->data.iq.sample_index;
        if (replay->bounded)
            apply_early_hints(replay->bounded, input, record);
    }
    memcpy(frame->samples + input->count, record->data.iq.samples, count * sizeof frame->samples[0]);
    input->count += count;
    if (!(record->flags & FPGA_RING_LAST))
        return;

    if (needs_ida(replay->output)) {
        if (replay->bounded)
            hold_burst(replay, frame, record);
        else
            recover_live_fragment(replay, frame, record);
        return;
    }

    char bits[DOWNLINK_FRAME_BITS + 1];
    if (!downlink_frame_bits(frame->samples, input->count, bits)) {
        ++replay->sync_misses;
        return;
    }
    ++replay->frame_candidates;
    if (message) {
        collect_synthetic_fragment(message, bits, replay, input->frequency_offset);
        return;
    }
    printf("{\"kind\":\"frame_candidate\",\"slot\":%u,\"burst_id\":%" PRIu32 ",\"first_iq_sample_index\":%" PRIu64,
           (unsigned)record->slot, record->data.iq.burst_id, input->first_index);
    if (replay->has_epoch)
        printf(",\"capture_epoch\":%" PRIu32, replay->capture_epoch);
    printf(",\"frame_direction\":\"downlink\",\"frame_bits_msb_first\":\"%s\"}\n", bits);
}

static void write_record(const struct fpga_ring_record *record, const struct replay_state *replay, bool degraded,
                         bool leading)
{
    printf("{\"record_type\":%u,\"record_version\":%u,\"length_words\":%u,\"slot\":%u", (unsigned)record->type,
           (unsigned)record->version, (unsigned)record->length_words, (unsigned)record->slot);
    if (replay->has_epoch)
        printf(",\"capture_epoch\":%" PRIu32, replay->capture_epoch);
    if (record->type == FPGA_RING_PPS) {
        printf(",\"adc_sample_index\":%" PRIu64 ",\"edge_count\":%" PRIu32 "}\n", record->data.pps.adc_sample_index,
               record->data.pps.edge_count);
        return;
    }
    if (record->type == FPGA_RING_HEARTBEAT) {
        printf(",\"capture_index\":%" PRIu64 ",\"ring_drops\":%" PRIu32 ",\"health_flags\":%" PRIu32
               ",\"busy_count\":%" PRIu32,
               record->data.heartbeat.capture_index, record->data.heartbeat.ring_drops,
               record->data.heartbeat.health_flags, record->data.heartbeat.busy_count);
        bool hint_overflow = (record->data.heartbeat.health_flags & FPGA_RING_HINT_OVERFLOW) != 0;
        printf(",\"hint_overflow\":%s", hint_overflow ? "true" : "false");
        fputs("}\n", stdout);
        return;
    }
    if (record->type == FPGA_RING_HINT) {
        unsigned numerator = record->data.hint.score_numerator;
        unsigned denominator = record->data.hint.score_denominator;
        printf(",\"direction\":\"%s\",\"frame_start_index\":%" PRIu64 ",\"burst_id\":%" PRIu32,
               record->data.hint.uplink ? "uplink" : "downlink", record->data.hint.frame_start_index,
               record->data.hint.burst_id);
        printf(",\"score_numerator\":%u,\"score_denominator\":%u,\"score\":", numerator, denominator);
        if (denominator)
            printf("%.17g}\n", (double)numerator / denominator);
        else
            fputs("null}\n", stdout);
        return;
    }

    printf(",\"burst_id\":%" PRIu32 ",\"chunk_sequence\":%u,\"first\":%s,\"last\":%s"
           ",\"sample_index\":%" PRIu64 ",\"frequency_offset\":%" PRId32,
           record->data.iq.burst_id, (unsigned)record->data.iq.chunk_sequence,
           record->flags & FPGA_RING_FIRST ? "true" : "false", record->flags & FPGA_RING_LAST ? "true" : "false",
           record->data.iq.sample_index, record->data.iq.frequency_offset);
    if (record->data.iq.magnitude_raw || record->data.iq.noise_raw) {
        printf(",\"magnitude_raw\":%u,\"noise_raw\":%u", (unsigned)record->data.iq.magnitude_raw,
               (unsigned)record->data.iq.noise_raw);
    }
    printf(",\"loss\":%s", record->data.iq.loss ? "true" : "false");
    if (degraded)
        fputs(",\"degraded\":true", stdout);
    if (leading)
        fputs(",\"capture_window_start\":true", stdout);
    fputs(",\"samples_iq\":[", stdout);
    for (size_t i = 0; i < record->data.iq.sample_count; ++i) {
        const struct fpga_iq_sample *sample = &record->data.iq.samples[i];
        printf("%s[%d,%d]", i ? "," : "", (int)sample->i, (int)sample->q);
    }
    fputs("]}\n", stdout);
}

static const char *const parse_errors[] = {
    [FPGA_RING_NEED_MORE] = "truncated record",
    [FPGA_RING_BAD_ABI] = "unsupported FPGA ABI",
    [FPGA_RING_BAD_MAGIC] = "bad magic",
    [FPGA_RING_BAD_VERSION] = "unsupported record version",
    [FPGA_RING_BAD_TYPE] = "unsupported record type",
    [FPGA_RING_BAD_LENGTH] = "invalid record length",
    [FPGA_RING_BAD_SLOT] = "IQ slot outside the configured range",
    [FPGA_RING_BAD_HINT_SLOT] = "hint slot outside the configured range",
    [FPGA_RING_BAD_SAMPLE_COUNT] = "invalid IQ sample count",
    [FPGA_RING_BAD_METADATA_HEADER] = "nonzero clock metadata slot or flags",
    [FPGA_RING_BAD_PPS] = "nonzero PPS reserved fields",
    [FPGA_RING_BAD_HEARTBEAT] = "nonzero reserved heartbeat health bits",
    [FPGA_RING_BAD_HINT] = "nonzero reserved v4 hint fields",
};

static void retain_early_hint(struct bounded_search *bounded, const struct fpga_ring_record *record, bool separate)
{
    uint64_t index = record->data.hint.frame_start_index;
    uint32_t burst = record->data.hint.burst_id;
    bool uplink = record->data.hint.uplink;
    bool own = separate && uplink;
    struct early_hint *hints = own ? bounded->early_uplink[record->slot] : bounded->early[record->slot];
    if (bounded->clock_valid && tick_before(index, bounded->raw_tick) &&
        bounded->raw_tick - index > BOUNDED_HOLD_TICKS) {
        ++*(own ? &bounded->ul_rejected_hints : &bounded->rejected_hints);
        return;
    }
    size_t slot = 0;
    for (size_t i = 0; i < EARLY_HINTS_PER_SLOT; ++i) {
        if (!hints[i].active || bounded->watermark - hints[i].received_at > BOUNDED_HOLD_TICKS) {
            slot = i;
            break;
        }
        if (hints[i].burst == burst && hints[i].index == index && hints[i].uplink == uplink)
            return;
        if (hints[i].received_at < hints[slot].received_at)
            slot = i;
    }
    if (hints[slot].active)
        ++*(own ? &bounded->ul_evicted_hints : &bounded->evicted_hints);
    hints[slot] = (struct early_hint){
        .index = index, .received_at = bounded->watermark, .burst = burst, .active = true, .uplink = uplink};
}

static void collect_hint(struct replay_state *replay, struct frame_input *frame, const struct fpga_ring_record *record)
{
    const struct burst_state *burst = &replay->slots[record->slot];
    struct bounded_search *bounded = replay->bounded;
    bool uplink = record->data.hint.uplink;
    bool ladder = bounded && replay->ladder_max >= 0;
    if (uplink ? !(replay->uplink || ladder) : replay->search == IDA_SEARCH_FULL)
        return;
    bool own = ladder && uplink; /* ladder uplink hints never touch the L0 (downlink) state */
    uint64_t *late = bounded ? (own ? &bounded->ul_late_hints : &bounded->late_hints) : NULL;
    uint64_t *rejected = bounded ? (own ? &bounded->ul_rejected_hints : &bounded->rejected_hints) : NULL;
    uint64_t index = record->data.hint.frame_start_index;
    uint32_t id = record->data.hint.burst_id;
    if (bounded && !replay->has_epoch)
        return;
    size_t limit = bounded ? EARLY_HINTS_PER_SLOT : MAX_BURST_HINTS;
    if (burst->active && burst->burst_id == id) {
        if (burst->degraded)
            return;
        if (!frame->input.count && bounded)
            retain_early_hint(bounded, record, ladder);
        else if (frame->input.count && !save_hint(&frame->input, index, uplink, limit) && bounded)
            ++*rejected;
        return;
    }
    if (!bounded)
        return;
    for (size_t i = 0; i < bounded->held_count; ++i) {
        struct held_burst *candidate = bounded->held[i];
        if (candidate->id != id || candidate->slot != record->slot)
            continue;
        if (bounded->watermark - candidate->queued_at <= BOUNDED_HOLD_TICKS &&
            !tick_before(index, candidate->input.first_index) &&
            (index - candidate->input.first_index) / ADC_TICKS_PER_SAMPLE < candidate->input.count &&
            save_hint(&candidate->input, index, uplink, limit))
            ++*late;
        else
            ++*rejected;
        return;
    }
    retain_early_hint(bounded, record, ladder);
}

static void observe_search_time(struct bounded_search *bounded, const struct fpga_ring_record *record)
{
    if (!bounded)
        return;
    uint64_t tick;
    switch (record->type) {
    case FPGA_RING_HEARTBEAT:
        tick = record->data.heartbeat.capture_index;
        break;
    case FPGA_RING_PPS:
        tick = record->data.pps.adc_sample_index;
        break;
    case FPGA_RING_IQ:
        if (!record->data.iq.sample_count)
            return;
        tick = record->data.iq.sample_index;
        break;
    default:
        return;
    }
    if (!bounded->clock_valid) {
        bounded->clock_valid = true;
        bounded->raw_tick = tick;
    } else if (tick_before(bounded->raw_tick, tick)) {
        bounded->watermark += tick - bounded->raw_tick;
        bounded->raw_tick = tick;
    }
}

static void write_bounded_summary(const char *command, const struct bounded_search *b)
{
    if (!b)
        return;
    fprintf(stderr,
            "%s: fallback_attempts=%" PRIu64 " fallback_recoveries=%" PRIu64 " fallback_budget_skips=%" PRIu64
            " fallback_wall_skips=%" PRIu64 " fallback_capped=%" PRIu64 " fallback_samples=%" PRIu64
            " fallback_cpu_ns=%" PRIu64 " search_cpu_ns=%" PRIu64
            " fallback_samples_per_second=%u fallback_max_samples=%u\n",
            command, b->attempts, b->recovered, b->skipped, b->wall_skipped, b->capped, b->samples, b->cpu_ns,
            b->search_ns, b->config.rate, b->config.limit);
    fprintf(stderr,
            "%s: held_bursts=%" PRIu64 " late_hints=%" PRIu64 " early_hints=%" PRIu64 " rejected_hints=%" PRIu64
            " evicted_hints=%" PRIu64 " duplicate_ida=%" PRIu64 " order_skips=%" PRIu64 " forced_drains=%" PRIu64
            " held_discarded=%" PRIu64 " held_allocation_failures=%" PRIu64 " unkeyed_bursts=%" PRIu64 "\n",
            command, b->queued, b->late_hints, b->early_hints, b->rejected_hints, b->evicted_hints, b->duplicates,
            b->order_skips, b->forced_drains, b->discarded, b->allocation_failures, b->unkeyed);
}

static void write_ladder_summary(const char *command, const struct replay_state *replay)
{
    const struct bounded_search *b = replay->bounded;
    if (!b || replay->ladder_max < 0)
        return;
    fprintf(stderr,
            "%s: ladder_max=%d ladder_budget=%d ladder_tries=%" PRIu64 ",%" PRIu64 ",%" PRIu64 " ladder_found=%" PRIu64
            ",%" PRIu64 ",%" PRIu64 " ladder_cpu_ms=%" PRIu64 ",%" PRIu64 ",%" PRIu64 " ladder_budget_skips=%" PRIu64
            " ladder_level_ms=%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 " ul_early_hints=%" PRIu64
            " ul_late_hints=%" PRIu64 " ul_rejected_hints=%" PRIu64 " ul_evicted_hints=%" PRIu64 " hint_track=%d\n",
            command, replay->ladder_max, replay->ladder_budget, b->ladder_tries[1], b->ladder_tries[2],
            b->ladder_tries[3], b->ladder_found[1], b->ladder_found[2], b->ladder_found[3],
            b->ladder_cpu_ns[1] / 1000000, b->ladder_cpu_ns[2] / 1000000, b->ladder_cpu_ns[3] / 1000000,
            b->ladder_budget_skips, replay->ladder_level_ns[0] / 1000000, replay->ladder_level_ns[1] / 1000000,
            replay->ladder_level_ns[2] / 1000000, replay->ladder_level_ns[3] / 1000000, b->ul_early_hints,
            b->ul_late_hints, b->ul_rejected_hints, b->ul_evicted_hints, replay->hint_track);
}

/* Live only: step-down count and latency percentiles, and the per-second level timeline (ladder_history.h). */
static void write_ladder_live_summary(const char *command, struct replay_state *replay)
{
    if (replay->ladder_max < 0 || !replay->ladder_budget)
        return;
    ladder_history_write(&replay->ladder_history, command, replay->ladder_step_downs, stderr);
}

static void publish_status(struct replay_state *replay)
{
    if (!replay->status)
        return;
    struct status_counters counters = {
        .bursts_started = replay->bursts_started,
        .bursts_searched = replay->bursts_searched,
        .bursts_hinted = replay->bursts_hinted,
        .hints = replay->hint_records,
        .ida = replay->frame_candidates,
        .acars = replay->sbd.events,
        .ladder_level = replay->ladder_max >= 0 ? __atomic_load_n(&replay->ladder_level, __ATOMIC_RELAXED) : -1,
        .pps_state = replay->pps.stats.edges
                         ? (int)pps_clock_state(&replay->pps, replay->latest_index, replay->capture_epoch)
                         : -1,
        .pps_ppb = llround(pps_clock_ppm(&replay->pps) * 1000),
        .pps_offset_us = replay->pps.stats.has_offset ? llround(replay->pps.stats.offset_ms * 1000) : STATUS_NO_OFFSET,
        .ira = replay->ira_band_hz[1] > 0,
        .ira_valid = replay->ira_valid,
        .ira_rejected = replay->ira_rejected,
        .ira_no_sync = replay->ira_sync_misses,
        .ira_unhinted = replay->ira_unhinted,
        .ira_feed = replay->ira_feed != NULL,
    };
    if (replay->ira_feed) {
        struct ira_feed_counts feed = ira_feed_counts(replay->ira_feed);
        counters.ira_sent = feed.sent;
        counters.ira_held = feed.held;
        counters.ira_confirmed = feed.confirmed;
        counters.ira_unconfirmed_dropped = feed.unconfirmed_dropped;
        counters.ira_thinned = feed.thinned;
        counters.ira_send_errors = feed.send_errors;
        counters.ira_no_time = feed.no_time;
        counters.ira_decode_time = feed.decode_time;
        counters.ira_contradicted = feed.contradicted;
    }
    status_publish(replay->status, &counters);
}

static void process_record(struct replay_state *replay, struct frame_input *frames, struct synthetic_message *message,
                           const struct fpga_ring_record *record)
{
    bool iq = record->type == FPGA_RING_IQ;
    uint64_t index;
    bool stale = replay->stale_bound && record_index(record, &index) && index < replay->stale_before;
    if (stale && !iq) {
        /* Counted only here: heartbeat statistics and baselines start at the first fresh record. */
        ++replay->leading_stale_records;
        replay->offset += (uint64_t)record->length_words * FPGA_RING_WORD_BYTES;
        return;
    }
    if (record->type == FPGA_RING_HEARTBEAT)
        observe_heartbeat(replay, record);
    else if (record->type == FPGA_RING_PPS) {
        observe_epoch(replay, record->data.pps.capture_epoch);
        observe_pps(replay, record);
    } else if (iq && record->data.iq.sample_index > replay->latest_index)
        replay->latest_index = record->data.iq.sample_index;
    bool leading = iq && replay->allow_leading && !replay->slots[record->slot].seen_first &&
                   (!(record->flags & FPGA_RING_FIRST) || stale);
    if (replay->has_epoch && !leading)
        observe_search_time(replay->bounded, record);
    bool degraded = iq && track_iq(replay, record, leading);
    if (replay->output == REPLAY_RECORDS)
        write_record(record, replay, degraded, leading);
    else if (frames && iq && !leading)
        collect_frame(replay, &frames[record->slot], record, degraded, message);
    else if (frames && (replay->search != IDA_SEARCH_FULL || replay->uplink) && record->type == FPGA_RING_HINT &&
             record->slot < replay->slot_count)
        collect_hint(replay, &frames[record->slot], record);
    if (replay->bounded && (record->type != FPGA_RING_IQ || (record->flags & FPGA_RING_LAST)))
        drain_bounded(replay, false);

    if (iq)
        ++replay->iq_records;
    else if (record->type == FPGA_RING_PPS)
        ++replay->pps_records;
    else if (record->type == FPGA_RING_HEARTBEAT)
        ++replay->heartbeat_records;
    else {
        ++replay->hint_records;
        if (record->data.hint.uplink)
            ++replay->uplink_hints;
        else
            ++replay->downlink_hints;
    }
    replay->offset += (uint64_t)record->length_words * FPGA_RING_WORD_BYTES;
    if (replay->status && iq && !(replay->iq_records & 1023))
        publish_status(replay);
    if (replay->trace_counters && iq && !(replay->iq_records & 1023)) {
        __atomic_store_n(&replay->trace_bursts, replay->bursts_started, __ATOMIC_RELAXED);
        __atomic_store_n(&replay->trace_hints, replay->hint_records, __ATOMIC_RELAXED);
    }
}

static void write_window_summary(const struct replay_state *replay)
{
    fprintf(stderr,
            "replay: words=%" PRIu64 " initial_resync_bytes=%" PRIu64 " partial_tail_bytes=%zu leading_chunks=%" PRIu64
            " open_at_end=%" PRIu64 " leading_sequence_gaps=%" PRIu64 " leading_index_gaps=%" PRIu64
            " leading_loss_flags=%" PRIu64 " leading_stale_records=%" PRIu64 " completed_bursts=%" PRIu64
            " damaged_bursts=%" PRIu64 " orphaned_chunks=%" PRIu64 " sequence_gaps=%" PRIu64 " index_gaps=%" PRIu64
            " downlink_hints=%" PRIu64 " uplink_hints=%" PRIu64 "\n",
            (replay->offset + replay->partial_tail_bytes) / FPGA_RING_WORD_BYTES, replay->initial_resync_bytes,
            replay->partial_tail_bytes, replay->leading_chunks, replay->open_at_end, replay->leading_sequence_gaps,
            replay->leading_index_gaps, replay->leading_loss_flags, replay->leading_stale_records,
            replay->completed_bursts, replay->damaged_bursts, replay->orphaned_chunks, replay->sequence_gaps,
            replay->index_gaps, replay->downlink_hints, replay->uplink_hints);
    if (replay->heartbeat_records) {
        uint64_t minimum = replay->heartbeat_interval_min == UINT64_MAX ? 0 : replay->heartbeat_interval_min;
        fprintf(stderr,
                "replay: heartbeat_epoch_first=%" PRIu32 " heartbeat_epoch_last=%" PRIu32
                " unhealthy_heartbeats=%" PRIu64 " heartbeat_interval_min_ticks=%" PRIu64
                " heartbeat_interval_max_ticks=%" PRIu64 " ring_drops_first=%" PRIu32 " ring_drops_last=%" PRIu32
                " busy_first=%" PRIu32 " busy_last=%" PRIu32 "\n",
                replay->first_heartbeat_epoch, replay->last_heartbeat_epoch, replay->unhealthy_heartbeats, minimum,
                replay->heartbeat_interval_max, replay->first_ring_drops, replay->last_ring_drops,
                replay->first_busy_count, replay->last_busy_count);
    }
}

struct replay_work {
    struct replay_state *replay;
    struct frame_input *frames;
    int output_error;
};

static void write_replay_event(void *context, const char *data, size_t length)
{
    struct replay_work *work = context;
    while (length && !work->output_error && !atomic_load_explicit(&replay_stopped, memory_order_relaxed)) {
        ssize_t wrote = write(STDOUT_FILENO, data, length);
        if (wrote > 0) {
            data += wrote;
            length -= (size_t)wrote;
        } else if (wrote < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd output = {.fd = STDOUT_FILENO, .events = POLLOUT};
            if (poll(&output, 1, 100) < 0 && errno != EINTR)
                work->output_error = errno;
        } else if (wrote == 0 || errno != EINTR) {
            work->output_error = wrote == 0 ? EIO : errno;
        }
    }
}

static void replay_work_record(void *context, const struct fpga_ring_record *record, uint32_t skipped)
{
    (void)skipped;
    struct replay_work *work = context;
    struct stage_timing *stages = work->replay->timing;
    struct stage_record_mark mark = stage_record_begin(stages);
    process_record(work->replay, work->frames, NULL, record);
    stage_record_end(stages, mark);
}

static int replay_records(int input, const struct replay_options *options)
{
    enum fpga_ring_abi abi = options->abi;
    struct stage_timing timing = {0};
    struct stage_timing *stages = options->stage_timing ? &timing : NULL;
    if (stages)
        stages->clock_pair_ns = stage_clock_floor();
    struct replay_state replay = {
        .abi = abi,
        .output = options->output,
        .search = options->search,
        .uplink = options->uplink,
        .lo_hz = options->lo_hz,
        .capture_window = options->capture_window,
        .allow_leading = options->capture_window,
        .heartbeat_interval_min = UINT64_MAX,
        .verbose_continuity = options->verbose_continuity,
        .timing = stages,
        .ladder_max = options->ladder_max,
        .ladder_level = options->ladder_max,
        .hint_track = options->hint_track,
        .slot_count = options->slot_count,
        .ira_out = options->ira_out ? *options->ira_out : NULL,
        .ira_band_hz = {options->ira_band_hz[0], options->ira_band_hz[1]},
        .ira_path = options->ira_path,
        .ira_rotate_bytes = options->ira_rotate_bytes,
        .ira_feed = options->ira_feed,
    };
    if (options->has_takeover_index)
        set_takeover_index(&replay, options->takeover_index);
    replay.pps_fixed = options->has_pps_anchor;
    replay.pps_anchor = options->pps_anchor;
    uint8_t *buffer = malloc(FPGA_RING_MAX_RECORD_BYTES);
    if (!buffer) {
        perror("replay: allocate input buffer");
        return EXIT_FAILURE;
    }
    struct frame_input *frames = NULL;
    struct synthetic_message message = {0};
    bool synthetic = options->output == REPLAY_SYNTHETIC_ACARS;
    bool recovered_ida = needs_ida(options->output);
    if (options->output == REPLAY_FRAMES || synthetic || recovered_ida) {
        frames = alloc_frames(options->slot_count);
        if (!frames) {
            perror("replay: allocate frame buffers");
            free(buffer);
            return EXIT_FAILURE;
        }
    }
    if (options->search == IDA_SEARCH_BOUNDED) {
        replay.bounded = calloc(1, sizeof *replay.bounded);
        if (!replay.bounded) {
            perror("replay: allocate bounded search");
            free_frames(frames, options->slot_count);
            free(buffer);
            return EXIT_FAILURE;
        }
        replay.bounded->config = options->fallback;
    }
    struct status *status = options->status_files ? status_start(options->status_dir, -1) : NULL;
    replay.status = status;
    replay.sbd.status = status;
    struct feeder *feeder = NULL;
    if (options->feed.count) {
        struct feeder_config feed = options->feed;
        feed.cpu = -1;
        feeder = feeder_start(&feed);
        if (!feeder)
            perror("replay: start feeder");
        replay.sbd.feeder = feeder;
        status_set_feeder(status, feeder);
    }
    uint64_t cpu_started = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    struct replay_work work = {.replay = &replay, .frames = frames};
    struct acars_sink sink = {.enqueue = write_replay_event, .context = &work};
    struct decode_worker *worker = NULL;
    int stdout_flags = -1;
    if (options->decode_worker) {
        stdout_flags = fcntl(STDOUT_FILENO, F_GETFL);
        if (stdout_flags >= 0 && fcntl(STDOUT_FILENO, F_SETFL, stdout_flags | O_NONBLOCK) == 0) {
            const struct decode_callbacks callbacks = {.record = replay_work_record};
            const struct decode_worker_options worker_options = {.blocks = options->worker_blocks,
                                                                 .cpu = options->pin_threads ? 1 : -1};
            if (options->pin_threads)
                pin_current_thread(0, "replay");
            worker = decode_worker_start(&callbacks, &work, options->stage_timing, &worker_options);
        }
        if (!worker) {
            perror("replay: start decode worker");
            if (stdout_flags >= 0)
                fcntl(STDOUT_FILENO, F_SETFL, stdout_flags);
            free(replay.bounded);
            free_frames(frames, options->slot_count);
            free(buffer);
            return EXIT_FAILURE;
        }
        replay.sink = &sink;
    }
    size_t start = 0;
    size_t end = 0;
    size_t scanned = 0;
    bool eof = false;
    bool io_failure = false;
    bool have_records = false;

    while (!stop_requested && (start != end || !eof)) {
        struct fpga_ring_record record;
        size_t consumed;
        uint64_t parse_started = stages && stage_choose(&stages->parse) ? thread_cpu_ns() : 0;
        enum fpga_ring_result result =
            fpga_ring_parse(buffer + start, end - start, abi, options->slot_count, &record, &consumed);
        if (parse_started)
            stages->parse.cpu_ns += stage_cost(stage_elapsed(parse_started, thread_cpu_ns()), stages->clock_pair_ns);
        if (result == FPGA_RING_NEED_MORE && !eof) {
            if (start && FPGA_RING_MAX_RECORD_BYTES - end < READ_BYTES) {
                memmove(buffer, buffer + start, end - start);
                end -= start;
                start = 0;
            }
            size_t space = FPGA_RING_MAX_RECORD_BYTES - end;
            size_t read_size = space < READ_BYTES ? space : READ_BYTES;
            uint64_t read_started = stages && stage_choose(&stages->input) ? thread_cpu_ns() : 0;
            ssize_t received = read(input, buffer + end, read_size);
            if (received < 0) {
                if (stop_requested)
                    break;
                if (errno == EINTR)
                    continue;
                perror("replay: read");
                io_failure = true;
                break;
            }
            if (read_started)
                stages->input.cpu_ns += stage_cost(stage_elapsed(read_started, thread_cpu_ns()), stages->clock_pair_ns);
            eof = received == 0;
            end += (size_t)received;
            continue;
        }

        if (result != FPGA_RING_OK) {
            if (worker && !scanned)
                decode_worker_barrier(worker);
            bool initial = replay.capture_window && !have_records;
            bool header_prefix =
                end > start && buffer[start] == 0x1d && (end - start == 1 || buffer[start + 1] == 0x1d);
            if (replay.capture_window && have_records && !scanned && eof && result == FPGA_RING_NEED_MORE &&
                header_prefix) {
                replay.partial_tail_bytes = end - start;
                break;
            }
            if (!scanned && !initial) {
                fprintf(stderr, "replay: byte %" PRIu64 ": %s\n", replay.offset, parse_errors[result]);
                ++replay.malformed_regions;
                invalidate_input(&replay, "malformed input");
            }
            if (scanned == MAX_RESYNC_BYTES) {
                fprintf(stderr, "replay: resynchronization limit reached at byte %" PRIu64 "\n", replay.offset);
                break;
            }
            if (initial)
                ++replay.initial_resync_bytes;
            ++scanned;
            ++replay.skipped_bytes;
            ++replay.offset;
            ++start;
            continue;
        }

        scanned = 0;
        have_records = true;
        if (worker) {
            decode_worker_record(worker, &record, 0);
            start += consumed;
            continue;
        }
        struct stage_record_mark mark = stage_record_begin(stages);
        process_record(&replay, frames, synthetic ? &message : NULL, &record);
        stage_record_end(stages, mark);
        if (options->output != REPLAY_SUMMARY && !synthetic) {
            uint64_t flush_started = mark.start ? thread_cpu_ns() : 0;
            if (fflush(stdout) == EOF || ferror(stdout)) {
                if (stop_requested)
                    break;
                perror("replay: write");
                io_failure = true;
                break;
            }
            if (flush_started)
                stages->flush_ns += stage_cost(stage_elapsed(flush_started, thread_cpu_ns()), stages->clock_pair_ns);
        }
        start += consumed;
    }

    decode_worker_destroy(worker);
    if (!stop_requested && !io_failure && !work.output_error && eof) {
        drain_bounded(&replay, true);
        if (replay.bounded && fflush(stdout) == EOF)
            io_failure = true;
    }
    if (stdout_flags >= 0 && !stop_requested)
        fcntl(STDOUT_FILENO, F_SETFL, stdout_flags);
    if (work.output_error && !stop_requested) {
        errno = work.output_error;
        perror("replay: write");
        io_failure = true;
    }
    clear_bounded(replay.bounded);
    if (!stop_requested && !io_failure)
        flush_acars_chains(&replay.sbd, "end_of_input");
    if (replay.ira_feed) /* end of input: held ring alerts are dropped */
        ira_feed_finish(replay.ira_feed);
    feeder_stop(feeder, "replay", stderr);
    replay.sbd.feeder = NULL;
    publish_status(&replay);
    status_stop(status, "replay"); /* its last tick still reads the stopped feeder's final counters */
    feeder_free(feeder);
    replay.status = NULL;
    replay.sbd.status = NULL;
    release_sbd(&replay.sbd);
    write_bounded_summary("replay", replay.bounded);
    write_ladder_summary("replay", &replay);
    release_bounded(replay.bounded);
    uint64_t cpu_ended = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    if (recovered_ida && cpu_ended >= cpu_started)
        fprintf(stderr, "replay: cpu_ns=%" PRIu64 "\n", cpu_ended - cpu_started);
    free(buffer);
    free_frames(frames, options->slot_count);
    if (!have_records && replay.initial_resync_bytes) {
        fprintf(stderr, "replay: capture window contains no valid records\n");
        ++replay.malformed_regions;
    }
    if (replay.capture_window && eof && !stop_requested && !io_failure) {
        for (unsigned slot = 0; slot < FPGA_RING_SLOT_COUNT; ++slot)
            replay.open_at_end += replay.slots[slot].active;
    } else {
        lose_active_bursts(&replay, stop_requested ? "replay stopped" : "replay ended");
    }
    write_continuity_summary("replay", &replay);
    write_stage_summary(stages);
    fprintf(stderr,
            "replay: iq_records=%" PRIu64 " pps_records=%" PRIu64 " hint_records=%" PRIu64 " malformed_regions=%" PRIu64
            " skipped_bytes=%" PRIu64 " discontinuities=%" PRIu64 " incomplete_bursts=%" PRIu64,
            replay.iq_records, replay.pps_records, replay.hint_records, replay.malformed_regions, replay.skipped_bytes,
            replay.discontinuities, replay.incomplete_bursts);
    fprintf(stderr, " heartbeat_records=%" PRIu64 " epoch_changes=%" PRIu64 " iq_loss_records=%" PRIu64,
            replay.heartbeat_records, replay.epoch_changes, replay.iq_loss_records);
    fputc('\n', stderr);
    write_pps_summary("replay", &replay);
    if (replay.capture_window || options->output == REPLAY_SUMMARY)
        write_window_summary(&replay);
    if (options->output == REPLAY_FRAMES || synthetic) {
        fprintf(stderr,
                "replay: frame_candidates=%" PRIu64 " sync_misses=%" PRIu64 " frame_buffer_overflows=%" PRIu64 "\n",
                replay.frame_candidates, replay.sync_misses, replay.frame_buffer_overflows);
    }
    if (recovered_ida) {
        fprintf(stderr,
                "replay: ida_crc_valid_fragments=%" PRIu64 " bursts_without_valid_ida=%" PRIu64
                " frame_buffer_overflows=%" PRIu64 "\n",
                replay.frame_candidates, replay.sync_misses, replay.frame_buffer_overflows);
        fprintf(stderr, "replay: hint_attempts=%" PRIu64 " hint_recoveries=%" PRIu64 " full_attempts=%" PRIu64 "\n",
                replay.hint_attempts, replay.hint_recoveries, replay.full_attempts);
        if (options->search == IDA_SEARCH_WIDE_FULL)
            fprintf(stderr, "replay: wide_attempts=%" PRIu64 " wide_recoveries=%" PRIu64 "\n", replay.wide_attempts,
                    replay.wide_recoveries);
    }
    if (options->output == REPLAY_ACARS || options->output == REPLAY_SBD_MESSAGES) {
        fprintf(stderr,
                "replay: acars_events=%" PRIu64 " acars_rejected=%" PRIu64 " acars_pending_overflows=%" PRIu64
                " sbd_messages=%" PRIu64 " uplink_ida_messages=%" PRIu64 " sbd_transport_rejected=%" PRIu64
                " sbd_expired=%" PRIu64 " uplink_envelope_near_misses=%" PRIu64 "\n",
                replay.sbd.events, replay.sbd.rejected, replay.sbd.overflow, replay.sbd.completed,
                replay.sbd.uplink_completed, replay.sbd.transport_rejected, replay.sbd.expired,
                replay.sbd.uplink_envelope_near_misses);
        fprintf(stderr,
                "replay: sbd_segments_joined=%" PRIu64 " sbd_segments_expired=%" PRIu64 " sbd_segment_orphans=%" PRIu64
                " sbd_fragments_after_gap=%" PRIu64 "\n",
                replay.sbd.segments_joined, replay.sbd.segments_expired, replay.sbd.segment_orphans,
                replay.sbd.fragments_after_gap);
        fprintf(stderr,
                "replay: acars_chains_complete=%" PRIu64 " acars_chains_incomplete=%" PRIu64
                " acars_block_duplicates=%" PRIu64 " acars_chain_evictions=%" PRIu64
                " acars_formatter_mismatches=%" PRIu64 "\n",
                replay.sbd.acars_chains_complete, replay.sbd.acars_chains_incomplete, replay.sbd.acars_block_duplicates,
                replay.sbd.acars_chain_evictions, replay.sbd.acars_formatter_mismatches);
    }
    if (options->ira_path && options->ira_out) {
        *options->ira_out = replay.ira_out; /* NULL if a rotation failed: the output stopped */
        if (!replay.ira_out || fflush(replay.ira_out) || ferror(replay.ira_out) || replay.ira_write_errors) {
            fprintf(stderr, "replay: cannot write %s\n", options->ira_path);
            io_failure = true;
        }
    }
    if (options->ira_path || options->ira_feed) {
        fprintf(stderr,
                "replay: ira_band_bursts=%" PRIu64 " ira_unhinted=%" PRIu64 " ira_sync_misses=%" PRIu64
                " ira_valid=%" PRIu64 " ira_rejected=%" PRIu64 " ira_cpu_ns=%" PRIu64 " ira_rotations=%" PRIu64
                " ira_write_errors=%" PRIu64 "\n",
                replay.ira_band_bursts, replay.ira_unhinted, replay.ira_sync_misses, replay.ira_valid,
                replay.ira_rejected, replay.ira_cpu_ns, replay.ira_rotations, replay.ira_write_errors);
    }
    if (stop_requested)
        return 128 + SIGTERM;
    if (io_failure || replay.malformed_regions || replay.discontinuities || replay.incomplete_bursts ||
        replay.iq_loss_records)
        return EXIT_FAILURE;
    if (synthetic) {
        fprintf(stderr, "replay: ida_crc_valid_fragments=%u\n", message.crc_valid_fragments);
        if (message.error || !message.complete || replay.epoch_changes || replay.sync_misses ||
            replay.frame_buffer_overflows) {
            fprintf(stderr, "synthetic-acars: %s\n", message.error ? message.error : "incomplete synthetic transfer");
            return EXIT_FAILURE;
        }
        return decode_synthetic_ida_acars(message.bytes, message.length, &message.epoch);
    }
    return EXIT_SUCCESS;
}

/* An event with a merged chain and its ARINC 622 tree can exceed 3 KB; the live event slots leave
 * ample room. */
enum { LIVE_OUTPUT_LIMIT = 16, LIVE_EVENT_LIMIT = 32768 };

struct live_output {
    struct {
        size_t length;
        char data[LIVE_EVENT_LIMIT];
    } events[LIVE_OUTPUT_LIMIT];
    unsigned head, count, high_water;
    size_t written;
    bool available;
    uint64_t sent, dropped, too_large;
};

struct live_decoder {
    struct replay_state replay;
    struct frame_input *frames;
    struct live_output output;
    struct decode_worker *worker;
    /* --live-trace: the previous per-second sample, for deltas */
    bool traced;
    struct live_trace_sample last;
    struct decode_worker_sample last_worker;
    uint64_t last_resched[2], last_bursts, last_hints;
    /* Search ladder control (reader thread) */
    uint64_t ladder_calm_since, ladder_last_ns, ladder_started_ns;
    struct status *status;
};

static const char LIVE_TIME_MARKER[] = "/tmp/iri_time_synced"; /* iri_sntp writes it after a real clock set */

static void live_device_ready(void *context, void *device)
{
    struct live_decoder *decoder = context;
    /* PPS anchors: the decode thread reads the sample index through it (finished before NULL). */
    __atomic_store_n(&decoder->replay.pps_device, device, __ATOMIC_RELEASE);
    if (!decoder->status)
        return;
    const struct status_registers registers = {
        .read = device ? live_device_read_register : NULL,
        .context = device,
        .wptr = 0x18,
        .rptr = 0x1c,
        .drops = 0x34,
        .busy = 0x68,
        .ring_bytes = 32 * 1024 * 1024,
    };
    status_set_registers(decoder->status, &registers);
}

static void live_queue_depth(void *context, unsigned depth)
{
    status_queue_depth(context, depth);
}

enum { LADDER_RING_BYTES = 32 * 1024 * 1024 }; /* the reserved-DDR ring of the board profile */
/* Ladder watermarks: step down to L0 above a quarter of the ring or three quarters of the worker queue;
 * climb again only after a second below a tenth of the ring and half the queue. */
enum { LADDER_HIGH_RING_BYTES = LADDER_RING_BYTES / 4, LADDER_CALM_RING_BYTES = LADDER_RING_BYTES / 10 };

/* Reader-side ladder control: drop to L0 at once when the ring backlog exceeds 25% or the worker
 * queue 75%; climb one level per second while backlog < 10% and queue < 50%. */
static void live_pressure(void *context, uint32_t backlog)
{
    struct live_decoder *decoder = context;
    struct replay_state *replay = &decoder->replay;
    if (replay->ladder_max < 0)
        return;
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    unsigned depth = 0, capacity = 1;
    if (decoder->worker)
        decode_worker_depth(decoder->worker, &depth, &capacity);
    int level = __atomic_load_n(&replay->ladder_level, __ATOMIC_RELAXED);
    if (decoder->ladder_last_ns)
        replay->ladder_level_ns[level] += now - decoder->ladder_last_ns;
    else
        decoder->ladder_calm_since = now;
    decoder->ladder_last_ns = now;
    bool high = backlog > LADDER_HIGH_RING_BYTES || 4 * depth > 3 * capacity;
    bool calm = backlog < LADDER_CALM_RING_BYTES && 2 * depth < capacity;
    if (high) {
        if (level > 0) {
            ++replay->ladder_step_downs;
            uint64_t expected = 0;
            __atomic_compare_exchange_n(&replay->ladder_trigger_ns, &expected, now, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED);
        }
        level = 0;
        decoder->ladder_calm_since = now;
    } else if (!calm) {
        decoder->ladder_calm_since = now;
    } else if (level < replay->ladder_max && now - decoder->ladder_calm_since >= UINT64_C(1000000000)) {
        ++level;
        decoder->ladder_calm_since = now;
    }
    __atomic_store_n(&replay->ladder_level, level, __ATOMIC_RELAXED);
    if (!decoder->ladder_started_ns)
        decoder->ladder_started_ns = now;
    ladder_history_seconds(&replay->ladder_history, now - decoder->ladder_started_ns, level);
}

/* Rescheduling IPIs per CPU (first two CPUs) from /proc/interrupts; 0 if unavailable. */
static void read_resched_ipis(uint64_t counts[2])
{
    counts[0] = counts[1] = 0;
    FILE *file = fopen("/proc/interrupts", "r");
    if (!file)
        return;
    char line[512];
    while (fgets(line, sizeof line, file)) {
        if (!strstr(line, "Rescheduling"))
            continue;
        const char *field = strchr(line, ':');
        if (field)
            ++field;
        for (int cpu = 0; field && cpu < 2; ++cpu) {
            char *end;
            errno = 0;
            unsigned long long value = strtoull(field, &end, 10);
            if (end == field || errno)
                break;
            counts[cpu] = value;
            field = end;
        }
        break;
    }
    fclose(file);
}

static void live_trace(void *context, const struct live_trace_sample *sample)
{
    struct live_decoder *decoder = context;
    struct decode_worker_sample worker = {0};
    if (decoder->worker)
        decode_worker_sample(decoder->worker, &worker);
    uint64_t resched[2];
    read_resched_ipis(resched);
    uint64_t bursts = __atomic_load_n(&decoder->replay.trace_bursts, __ATOMIC_RELAXED);
    uint64_t hints = __atomic_load_n(&decoder->replay.trace_hints, __ATOMIC_RELAXED);
    if (decoder->traced) {
        const struct live_trace_sample *last = &decoder->last;
        double seconds = (double)(sample->elapsed_ns - last->elapsed_ns) / 1e9;
        fprintf(stderr,
                "trace: t=%.1f admitted_mb_s=%.2f read_mb_s=%.2f backlog_mb=%.2f drops=%" PRIu32 " status=0x%" PRIx32
                " reader_cpu_pct=%.0f worker_cpu_pct=%.0f reader_full_wait_pct=%.0f"
                " worker_empty_wait_pct=%.0f queue_depth=%u queue_high=%u queue_capacity=%u"
                " resched_cpu0=%" PRIu64 " resched_cpu1=%" PRIu64 " ladder_level=%d bursts_s=%.0f hints_s=%.0f\n",
                (double)sample->elapsed_ns / 1e9, (double)(sample->wptr - last->wptr) / 1e6 / seconds,
                (double)(sample->rptr - last->rptr) / 1e6 / seconds, (double)(sample->wptr - sample->rptr) / 1e6,
                sample->drops - last->drops, sample->status,
                (double)(sample->reader_cpu_ns - last->reader_cpu_ns) / 1e7 / seconds,
                (double)(worker.cpu_ns - decoder->last_worker.cpu_ns) / 1e7 / seconds,
                (double)(worker.full_wait_wall_ns - decoder->last_worker.full_wait_wall_ns) / 1e7 / seconds,
                (double)(worker.empty_wait_wall_ns - decoder->last_worker.empty_wait_wall_ns) / 1e7 / seconds,
                worker.depth, worker.interval_high, worker.capacity, resched[0] - decoder->last_resched[0],
                resched[1] - decoder->last_resched[1],
                decoder->replay.ladder_max >= 0 ? __atomic_load_n(&decoder->replay.ladder_level, __ATOMIC_RELAXED) : -1,
                (double)(bursts - decoder->last_bursts) / seconds, (double)(hints - decoder->last_hints) / seconds);
    }
    decoder->last_bursts = bursts;
    decoder->last_hints = hints;
    decoder->traced = true;
    decoder->last = *sample;
    decoder->last_worker = worker;
    decoder->last_resched[0] = resched[0];
    decoder->last_resched[1] = resched[1];
}

static void queue_live_event(void *context, const char *data, size_t length)
{
    struct live_output *output = context;
    if (!output->available || length > LIVE_EVENT_LIMIT || output->count == LIVE_OUTPUT_LIMIT) {
        ++output->dropped;
        output->too_large += length > LIVE_EVENT_LIMIT;
        return;
    }
    unsigned tail = (output->head + output->count) % LIVE_OUTPUT_LIMIT;
    memcpy(output->events[tail].data, data, length);
    output->events[tail].length = length;
    ++output->count;
    if (output->count > output->high_water)
        output->high_water = output->count;
}

static void write_live_events(struct live_output *output)
{
    while (output->count) {
        unsigned head = output->head;
        size_t remaining = output->events[head].length - output->written;
        ssize_t wrote = write(STDOUT_FILENO, output->events[head].data + output->written, remaining);
        if (wrote <= 0) {
            if (wrote < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                return;
            output->available = false;
            output->dropped += output->count;
            output->count = 0;
            return;
        }
        output->written += (size_t)wrote;
        if ((size_t)wrote == remaining) {
            output->head = (head + 1) % LIVE_OUTPUT_LIMIT;
            output->written = 0;
            --output->count;
            ++output->sent;
        }
    }
}

static void drain_live_events(void *context)
{
    struct live_decoder *decoder = context;
    publish_status(&decoder->replay);
    if (!decoder->output.count)
        return;
    struct stage_timing *stages = decoder->replay.timing;
    uint64_t started = stages ? thread_cpu_ns() : 0;
    write_live_events(&decoder->output);
    if (started)
        stages->event_ns += stage_elapsed(started, thread_cpu_ns());
}

static void apply_live_epoch(void *context, uint32_t epoch)
{
    struct live_decoder *decoder = context;
    observe_epoch(&decoder->replay, epoch);
}

static void apply_live_record(void *context, const struct fpga_ring_record *record, uint32_t skipped)
{
    struct live_decoder *decoder = context;
    struct replay_state *replay = &decoder->replay;
    struct stage_record_mark mark = stage_record_begin(replay->timing);
    if (skipped) {
        if (replay->offset) {
            invalidate_input(replay, "live ring resynchronized");
            ++replay->malformed_regions;
        }
        replay->offset += skipped;
        replay->skipped_bytes += skipped;
    }
    process_record(replay, decoder->frames, NULL, record);
    stage_record_end(replay->timing, mark);
}

static void finish_live_decode(void *context)
{
    struct live_decoder *decoder = context;
    drain_bounded(&decoder->replay, true);
    flush_acars_chains(&decoder->replay.sbd, "end_of_input");
}

static void live_takeover(void *context, uint64_t sample_index)
{
    /* Called before the first record is submitted, so the worker has not read this state yet. */
    struct live_decoder *decoder = context;
    set_takeover_index(&decoder->replay, sample_index);
}

static void live_epoch(void *context, uint32_t epoch)
{
    struct live_decoder *decoder = context;
    if (decoder->worker)
        decode_worker_epoch(decoder->worker, epoch);
    else
        apply_live_epoch(decoder, epoch);
}

static void live_record(void *context, const struct fpga_ring_record *record, uint32_t skipped)
{
    struct live_decoder *decoder = context;
    if (decoder->worker)
        decode_worker_record(decoder->worker, record, skipped);
    else
        apply_live_record(decoder, record, skipped);
}

static void live_service(void *context)
{
    struct live_decoder *decoder = context;
    if (decoder->worker)
        decode_worker_service(decoder->worker);
    else
        drain_live_events(decoder);
}

static void live_finish(void *context, bool finalize)
{
    struct live_decoder *decoder = context;
    if (decoder->worker)
        decode_worker_finish(decoder->worker, finalize);
    else {
        if (finalize)
            finish_live_decode(decoder);
        drain_live_events(decoder);
    }
}

static void stop_live(int signal_number)
{
    stop_requested = signal_number;
}

static bool parse_unsigned(const char *value, unsigned long *number)
{
    char *end;
    errno = 0;
    *number = strtoul(value, &end, 10);
    return !errno && value[0] >= '0' && value[0] <= '9' && *end == '\0';
}

static bool fallback_option(const char *option)
{
    return strcmp(option, "--fallback-samples-per-second") == 0 || strcmp(option, "--fallback-max-samples") == 0;
}

static bool set_fallback(struct fallback_config *fallback, const char *option, unsigned long number)
{
    if (strcmp(option, "--fallback-samples-per-second") == 0 && number <= UINT32_MAX) {
        fallback->rate = (unsigned)number;
        return true;
    }
    if (strcmp(option, "--fallback-max-samples") == 0 && number >= MIN_IDA_SAMPLES &&
        number <= MAX_FRAME_BURST_SAMPLES) {
        fallback->limit = (unsigned)number;
        return true;
    }
    return false;
}

static int live_main(int argc, char **argv)
{
    unsigned seconds = 0;
    unsigned slots = FPGA_RING_SLOT_COUNT;
    uint32_t lo_hz = 0;
    bool exclusive = false;
    bool uplink = false, has_fallback_option = false;
    bool bounded = true; /* live searches from the frame-start hints by default; --ida-search full opts out */
    bool verbose_continuity = false, stage_timing = false;
    bool batch_reader = false, aligned64 = false, span_copy = false, no_span = false, use_worker = false;
    /* Live worker defaults: reader on CPU0, worker on CPU1,
     * and a 250 ms queue. --no-pin-threads and --worker-queue-ms N override them. */
    bool drain_backlog = false, pin_threads = true, trace = false, pin_option = false, no_pin = false;
    unsigned worker_blocks = 0;
    bool queue_option = false;
    int ladder_max = -1;
    bool ladder_option = false;
    enum hint_track hint_track = HINT_TRACK_OFF;
    bool hint_option = false, no_hint_track = false;
    struct feeder_config feed = {.cpu = -1};
    bool status_files = true; /* live default; replay stays off */
    const char *status_dir = NULL;
    struct fallback_config fallback = {.rate = DEFAULT_FALLBACK_RATE, .limit = DEFAULT_FALLBACK_LIMIT};
    const char *ira_path = NULL;          /* --ira-output: ring-alert diagnostics to a local file only */
    const char *ira_feed_endpoint = NULL; /* --feed-ira: ring alerts to a local UDP endpoint only */
    double ira_feed_interval = 0;
    double ira_band_hz[2] = {0, 0};
    unsigned long ira_rotate_bytes = IRA_ROTATE_BYTES;
    for (int i = 2; i < argc; ++i) {
        const char *option = argv[i];
        if (strcmp(option, "--pin-threads") == 0) {
            pin_option = true;
            continue;
        }
        if (strcmp(option, "--no-pin-threads") == 0) {
            no_pin = true;
            continue;
        }
        if (strcmp(option, "--status-files") == 0 || strcmp(option, "--no-status-files") == 0) {
            status_files = strcmp(option, "--status-files") == 0;
            continue;
        }
        if (strcmp(option, "--status-dir") == 0 && i + 1 < argc) {
            status_dir = argv[++i];
            continue;
        }
        int feed_option = parse_feed_option(argc, argv, &i, &feed, "live");
        if (!feed_option)
            feed_option = parse_ira_feed_option(argc, argv, &i, &ira_feed_endpoint, &ira_feed_interval, "live");
        if (feed_option < 0)
            return 2;
        if (feed_option)
            continue;
        if (strcmp(option, "--search-ladder") == 0) {
            unsigned long level;
            /* Live stops at 2: a level-3 search can take longer than the queue's reaction time. */
            if (i + 1 >= argc || !parse_unsigned(argv[i + 1], &level) || level > 2) {
                fputs("live: --search-ladder needs a level from 0 to 2\n", stderr);
                return 2;
            }
            ladder_max = (int)level;
            ladder_option = true;
            ++i;
            continue;
        }
        if (strcmp(option, "--hint-track") == 0 || strcmp(option, "--hint-track-wide") == 0) {
            hint_track = strcmp(option, "--hint-track") ? HINT_TRACK_THEN_WIDE : HINT_TRACK_ONLY;
            hint_option = true;
            continue;
        }
        if (strcmp(option, "--no-hint-track") == 0) {
            no_hint_track = true;
            continue;
        }
        if (strcmp(option, "--live-trace") == 0) {
            trace = true;
            continue;
        }
        if (strcmp(option, "--worker-queue-ms") == 0) {
            unsigned long ms;
            if (i + 1 >= argc || !parse_unsigned(argv[i + 1], &ms) || !ms) {
                fputs("live: --worker-queue-ms needs a positive integer\n", stderr);
                return 2;
            }
            worker_blocks = queue_blocks_for_ms(ms);
            queue_option = true;
            ++i;
            continue;
        }
        if (strcmp(option, "--ring-batch") == 0) {
            batch_reader = true;
            continue;
        }
        if (strcmp(option, "--ring-copy-64") == 0) {
            aligned64 = true;
            continue;
        }
        if (strcmp(option, "--ring-span") == 0) {
            span_copy = true;
            continue;
        }
        if (strcmp(option, "--no-ring-span") == 0) {
            no_span = true;
            continue;
        }
        if (strcmp(option, "--drain-backlog") == 0) {
            drain_backlog = true;
            continue;
        }
        if (strcmp(option, "--decode-worker") == 0) {
            use_worker = true;
            continue;
        }
        if (strcmp(option, "--exclusive") == 0) {
            exclusive = true;
            continue;
        }
        if (strcmp(option, "--uplink") == 0) {
            uplink = true;
            continue;
        }
        if (strcmp(option, "--verbose-continuity") == 0) {
            verbose_continuity = true;
            continue;
        }
        if (strcmp(option, "--stage-timing") == 0) {
            stage_timing = true;
            continue;
        }
        if (strcmp(option, "--ira-output") == 0) {
            ++i;
            if (i == argc) {
                fputs("live: --ira-output needs a file\n", stderr);
                return 2;
            }
            ira_path = argv[i];
            continue;
        }
        if (strcmp(option, "--ira-rotate-bytes") == 0) {
            ++i;
            if (i == argc || !parse_unsigned(argv[i], &ira_rotate_bytes) || !ira_rotate_bytes) {
                fputs("live: --ira-rotate-bytes needs a positive size\n", stderr);
                return 2;
            }
            continue;
        }
        if (strcmp(option, "--ira-band") == 0) {
            if (i + 2 >= argc || !parse_ira_band(argv[i + 1], argv[i + 2], ira_band_hz)) {
                fputs("live: --ira-band needs LOW_HZ HIGH_HZ, low below high\n", stderr);
                return 2;
            }
            i += 2;
            continue;
        }
        if (strcmp(option, "--ida-search") == 0) {
            ++i;
            if (i < argc && strcmp(argv[i], "bounded") == 0)
                bounded = true;
            else if (i < argc && strcmp(argv[i], "full") == 0)
                bounded = false;
            else {
                fputs("live: --ida-search must be full or bounded\n", stderr);
                return 2;
            }
            continue;
        }
        unsigned long number;
        ++i;
        if (i == argc || !parse_unsigned(argv[i], &number) || number > UINT32_MAX) {
            fputs("live: expected an unsigned integer option value\n", stderr);
            return 2;
        }
        if (fallback_option(option)) {
            if (!set_fallback(&fallback, option, number)) {
                fputs("live: invalid fallback limit\n", stderr);
                return 2;
            }
            has_fallback_option = true;
            continue;
        }
        if (!number) {
            fputs("live: expected a positive integer option value\n", stderr);
            return 2;
        }
        if (strcmp(option, "--seconds") == 0)
            seconds = (unsigned)number;
        else if (strcmp(option, "--lo-hz") == 0)
            lo_hz = (uint32_t)number;
        else if (strcmp(option, "--slot-count") == 0 && number <= FPGA_RING_SLOT_COUNT)
            slots = (unsigned)number;
        else {
            fputs("live: unsupported option or slot count\n", stderr);
            return 2;
        }
    }
    if (!bounded && (uplink || has_fallback_option)) {
        fputs("live: --uplink and fallback settings require --ida-search bounded\n", stderr);
        return 2;
    }
    if (ladder_option && (!bounded || uplink)) {
        fputs("live: --search-ladder requires --ida-search bounded (and replaces --uplink)\n", stderr);
        return 2;
    }
    /* Default: the adaptive ladder up to L2 with the bounded search. An explicit --uplink selects the
     * fixed dual-direction search instead; --search-ladder 0 is the opt-out. */
    if (!ladder_option)
        ladder_max = bounded && !uplink ? 2 : -1;
    if (hint_option && no_hint_track) {
        fputs("live: choose --hint-track, --hint-track-wide or --no-hint-track\n", stderr);
        return 2;
    }
    if (hint_track && ladder_max < 0) {
        fputs("live: --hint-track[-wide] needs the search ladder (--ida-search bounded, no --uplink)\n", stderr);
        return 2;
    }
    /* Default since the live trial: ladder level 2 tracks at the hint windows, then runs the wide
     * hint search, as --hint-track-wide. --no-hint-track keeps the wide hint search alone. */
    if (!hint_option && !no_hint_track && ladder_max >= 2)
        hint_track = HINT_TRACK_THEN_WIDE;
    if (aligned64 && !batch_reader) {
        fputs("live: --ring-copy-64 requires --ring-batch\n", stderr);
        return 2;
    }
    if (span_copy && (!batch_reader || aligned64 || no_span)) {
        fputs("live: --ring-span requires --ring-batch and excludes --ring-copy-64 and --no-ring-span\n", stderr);
        return 2;
    }
    /* The span reader is the default for the batch reader; --no-ring-span keeps the per-record copy. */
    span_copy = batch_reader && !aligned64 && !no_span;
    if (use_worker && (!batch_reader || !bounded || fallback.rate)) {
        fputs("live: --decode-worker requires --ring-batch --ida-search bounded --fallback-samples-per-second 0\n",
              stderr);
        return 2;
    }
    bool ira = ira_path || ira_feed_endpoint;
    if (ira_band_hz[1] && !ira) {
        fputs("live: --ira-band requires --ira-output or --feed-ira\n", stderr);
        return 2;
    }
    if (ira_feed_interval > 0 && !ira_feed_endpoint) {
        fputs("live: --feed-ira-interval requires --feed-ira\n", stderr);
        return 2;
    }
    if (ira && (!lo_hz || !bounded)) {
        fputs("live: --ira-output and --feed-ira require --lo-hz and --ida-search bounded\n", stderr);
        return 2;
    }
    if (ira && !ira_band_hz[1]) { /* the ring-alert channel, 1626.2708 MHz, with Doppler */
        ira_band_hz[0] = 1626200000.0;
        ira_band_hz[1] = 1626350000.0;
    }
    static const char *const hint_track_names[] = {"off", "track", "track-wide"};
    fprintf(stderr, "live: ida_search=%s search_ladder=%d hint_track=%s\n", bounded ? "bounded" : "full", ladder_max,
            hint_track_names[hint_track]);
    if (!exclusive) {
        fputs("live: --exclusive requires a confirmed single-consumer handoff\n", stderr);
        return 2;
    }
    struct sigaction action = {.sa_handler = stop_live};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) < 0 || sigaction(SIGINT, &action, NULL) < 0 ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("live: signal setup");
        return EXIT_FAILURE;
    }

    struct live_decoder *decoder = calloc(1, sizeof *decoder);
    if (!decoder) {
        perror("live: allocate decoder");
        return EXIT_FAILURE;
    }
    decoder->frames = alloc_frames(slots);
    if (!decoder->frames) {
        perror("live: allocate frame buffers");
        free(decoder);
        return EXIT_FAILURE;
    }
    struct acars_sink sink = {.enqueue = queue_live_event, .context = &decoder->output};
    struct stage_timing timing = {0};
    struct stage_timing *stages = stage_timing ? &timing : NULL;
    if (stages)
        stages->clock_pair_ns = stage_clock_floor();
    decoder->replay = (struct replay_state){.abi = FPGA_RING_ABI_V4,
                                            .output = REPLAY_ACARS,
                                            .search = bounded ? IDA_SEARCH_BOUNDED : IDA_SEARCH_FULL,
                                            .uplink = uplink,
                                            .verbose_continuity = verbose_continuity,
                                            .timing = stages,
                                            .lo_hz = lo_hz,
                                            .allow_leading = true,
                                            .ladder_max = ladder_max,
                                            .hint_track = hint_track,
                                            .ladder_level = 0,
                                            .ladder_budget = true,
                                            .heartbeat_interval_min = UINT64_MAX,
                                            .sink = &sink,
                                            .trace_counters = trace,
                                            .slot_count = slots,
                                            .ira_band_hz = {ira_band_hz[0], ira_band_hz[1]},
                                            .ira_path = ira_path,
                                            .ira_rotate_bytes = ira_rotate_bytes};
    if (bounded) {
        decoder->replay.bounded = calloc(1, sizeof *decoder->replay.bounded);
        if (!decoder->replay.bounded) {
            perror("live: allocate bounded search");
            free_frames(decoder->frames, slots);
            free(decoder);
            return EXIT_FAILURE;
        }
        decoder->replay.bounded->config = fallback;
    }
    int stdout_flags = fcntl(STDOUT_FILENO, F_GETFL);
    decoder->output.available = stdout_flags >= 0 && fcntl(STDOUT_FILENO, F_SETFL, stdout_flags | O_NONBLOCK) == 0;
    const struct live_handlers handlers = {.epoch = live_epoch,
                                           .record = live_record,
                                           .takeover = live_takeover,
                                           .service = live_service,
                                           .finish = live_finish,
                                           .trace = trace ? live_trace : NULL,
                                           .pressure = ladder_max >= 0 ? live_pressure : NULL,
                                           .device = live_device_ready};
    if ((pin_option || no_pin || queue_option) && !use_worker) {
        fputs("live: --pin-threads, --no-pin-threads and --worker-queue-ms require --decode-worker\n", stderr);
        return 2;
    }
    if (pin_option && no_pin) {
        fputs("live: choose --pin-threads or --no-pin-threads\n", stderr);
        return 2;
    }
    pin_threads = !no_pin;
    if (!queue_option)
        worker_blocks = queue_blocks_for_ms(250);
    struct status *status_writer = status_files ? status_start(status_dir, pin_threads && use_worker ? 0 : -1) : NULL;
    if (status_files && !status_writer)
        perror("live: start status files");
    decoder->replay.status = status_writer;
    decoder->replay.sbd.status = status_writer;
    decoder->status = status_writer;
    if (ira_path) {
        /* Before the decode thread starts. A file problem never stops the aircraft decoder. */
        decoder->replay.ira_out = open_ira_output(ira_path, true, "live");
        fprintf(stderr, "live: ira_output=%s ira_band_hz=%.0f-%.0f rotate_bytes=%lu %s\n", ira_path, ira_band_hz[0],
                ira_band_hz[1], ira_rotate_bytes, decoder->replay.ira_out ? "(experimental)" : "disabled: cannot open");
    }
    if (ira_feed_endpoint) {
        /* Also before the decode thread starts, the address resolved once. A failure never stops the
         * aircraft decoder: the ring-alert feed is left off. */
        const struct ira_feed_config config = {.endpoint = ira_feed_endpoint,
                                               .station = feed.station,
                                               .sync_file = feed.sync_file ? feed.sync_file : LIVE_TIME_MARKER,
                                               .interval_s = ira_feed_interval};
        decoder->replay.ira_feed = ira_feed_start(&config, stderr);
        fprintf(stderr, "live: feed_ira=%s interval_s=%g ira_band_hz=%.0f-%.0f %s\n", ira_feed_endpoint,
                ira_feed_interval, ira_band_hz[0], ira_band_hz[1], decoder->replay.ira_feed ? "on" : "disabled");
    }
    int status = EXIT_FAILURE;
    if (use_worker) {
        const struct decode_callbacks callbacks = {.epoch = apply_live_epoch,
                                                   .record = apply_live_record,
                                                   .service = drain_live_events,
                                                   .finish = finish_live_decode};
        const struct decode_worker_options worker_options = {.blocks = worker_blocks,
                                                             .cpu = pin_threads ? 1 : -1,
                                                             .depth = status_writer ? live_queue_depth : NULL,
                                                             .depth_context = status_writer};
        if (pin_threads)
            pin_current_thread(0, "live");
        else
            fputs("live: reader_cpu=-1 (unpinned)\n", stderr);
        fprintf(stderr, "live: worker_queue_blocks=%u worker_pinned_cpu=%d\n", worker_blocks, pin_threads ? 1 : -1);
        decoder->worker = decode_worker_start(&callbacks, decoder, stage_timing, &worker_options);
        if (!decoder->worker)
            perror("live: start decode worker");
    }
    /* PPS edges are labelled only while the system clock is synced (the feed's time marker). */
    decoder->replay.pps_marker = feed.sync_file ? feed.sync_file : LIVE_TIME_MARKER;
    struct feeder *feeder = NULL;
    if (feed.count) {
        feed.cpu = pin_threads && use_worker ? 0 : -1; /* CPU0, with the reader; CPU1 does search */
        /* Time gate: iri_sntp writes this marker after every real clock set. */
        if (!feed.sync_file)
            feed.sync_file = LIVE_TIME_MARKER;
        feeder = feeder_start(&feed);
        if (!feeder)
            perror("live: start feeder");
        decoder->replay.sbd.feeder = feeder;
        status_set_feeder(status_writer, feeder);
    }
    if (!use_worker || decoder->worker)
        status = live_capture(seconds, slots, batch_reader,
                              span_copy   ? LIVE_COPY_SPAN
                              : aligned64 ? LIVE_COPY_ALIGNED64
                                          : LIVE_COPY_SCALAR,
                              drain_backlog, &handlers, decoder, &stop_requested, stages);
    decode_worker_destroy(decoder->worker);
    if (stdout_flags >= 0)
        fcntl(STDOUT_FILENO, F_SETFL, stdout_flags);
    const struct replay_state *replay = &decoder->replay;
    fprintf(stderr,
            "live: iq_records=%" PRIu64 " heartbeats=%" PRIu64 " hints=%" PRIu64 " pps=%" PRIu64
            " iq_loss_records=%" PRIu64 " discontinuities=%" PRIu64 " incomplete_bursts=%" PRIu64
            " resynchronized_regions=%" PRIu64 " leading_chunks=%" PRIu64 " leading_loss_flags=%" PRIu64
            " leading_stale_records=%" PRIu64 "\n",
            replay->iq_records, replay->heartbeat_records, replay->hint_records, replay->pps_records,
            replay->iq_loss_records, replay->discontinuities, replay->incomplete_bursts, replay->malformed_regions,
            replay->leading_chunks, replay->leading_loss_flags, replay->leading_stale_records);
    fprintf(stderr,
            "live: ida_crc_valid_fragments=%" PRIu64 " acars_events=%" PRIu64 " acars_rejected=%" PRIu64
            " acars_pending_overflows=%" PRIu64 " events_sent=%" PRIu64 " output_drops=%" PRIu64
            " output_queue_high_water=%u frame_buffer_overflows=%" PRIu64 " uplink_envelope_near_misses=%" PRIu64
            " output_too_large=%" PRIu64 " sbd_fragments_after_gap=%" PRIu64 "\n",
            replay->frame_candidates, replay->sbd.events, replay->sbd.rejected, replay->sbd.overflow,
            decoder->output.sent, decoder->output.dropped + decoder->output.count, decoder->output.high_water,
            replay->frame_buffer_overflows, replay->sbd.uplink_envelope_near_misses, decoder->output.too_large,
            replay->sbd.fragments_after_gap);
    write_pps_summary("live", replay);
    clear_bounded(replay->bounded);
    feeder_stop(feeder, "live", stderr);
    decoder->replay.sbd.feeder = NULL;
    if (decoder->replay.ira_feed) { /* the decode thread has finished: held ring alerts are dropped */
        ira_feed_finish(decoder->replay.ira_feed);
        publish_status(&decoder->replay);
    }
    status_stop(status_writer, "live"); /* its last tick still reads the stopped feeder's final counters */
    feeder_free(feeder);
    decoder->replay.status = NULL;
    decoder->replay.sbd.status = NULL;
    release_sbd(&decoder->replay.sbd);
    write_bounded_summary("live", replay->bounded);
    write_ladder_summary("live", replay);
    write_ladder_live_summary("live", &decoder->replay);
    write_continuity_summary("live", replay);
    write_stage_summary(stages);
    if (ira_path && decoder->replay.ira_out && fclose(decoder->replay.ira_out))
        ++decoder->replay.ira_write_errors;
    if (ira) {
        fprintf(stderr,
                "live: ira_band_bursts=%" PRIu64 " ira_unhinted=%" PRIu64 " ira_sync_misses=%" PRIu64
                " ira_valid=%" PRIu64 " ira_rejected=%" PRIu64 " ira_cpu_ns=%" PRIu64 " ira_rotations=%" PRIu64
                " ira_write_errors=%" PRIu64 "\n",
                replay->ira_band_bursts, replay->ira_unhinted, replay->ira_sync_misses, replay->ira_valid,
                replay->ira_rejected, replay->ira_cpu_ns, replay->ira_rotations, replay->ira_write_errors);
    }
    write_ira_feed_summary("live", decoder->replay.ira_feed);
    ira_feed_free(decoder->replay.ira_feed);
    decoder->replay.ira_feed = NULL;
    release_bounded(replay->bounded);
    free_frames(decoder->frames, slots);
    free(decoder);
    return status;
}

static void usage(FILE *stream)
{
    fputs("Usage: thaumas-decoder replay [--abi 4] [--slot-count N] [--capture-window]\n"
          "                             [--summary | --frames | --ida-fragments | --sbd-messages | --acars | "
          "--synthetic-acars]\n"
          "                             [--lo-hz HZ] FILE [FILE ...]\n"
          "       thaumas-decoder live --exclusive [--seconds N] [--slot-count N] [--lo-hz HZ]\n"
          "                           [--ida-search bounded|full] [--uplink]\n"
          "       thaumas-decoder decode-ida BITS\n"
          "       thaumas-decoder decode-sbd [--uplink] HEX [HEX ...]\n"
          "Replay FPGA ring records in ring order. Use - for standard input.\n"
          "Records follow ring ABI 4 (the only one; --abi 4 is accepted). Capture epochs come from heartbeat\n"
          "and PPS records. IQ and hint slots range from 0 through N-1 (default N: 256).\n"
          "Write one JSON object per record to stdout and diagnostics to stderr.\n"
          "--capture-window accounts for a window starting and ending inside the ring.\n"
          "Live searches with --ida-search bounded by default (--ida-search full opts out) and uses\n"
          "--search-ladder 2 by default (adaptive by backlog and queue depth, logged per second);\n"
          "--search-ladder 0 is the opt-out; an explicit --uplink selects the fixed search. Level 2 tracks,\n"
          "then runs the wide hint search (--hint-track-wide) by default; --no-hint-track opts out.\n",
          stream);
    fputs("--feed tcp:HOST:PORT|udp:HOST:PORT sends each validated block as toolkit JSON (airframes.io, acarshub);\n"
          "--feed-json udp:HOST:PORT sends each event as application JSON; --station ID, --feed-sync-file PATH\n"
          "(must exist to feed; live default /tmp/iri_time_synced, written by iri_sntp), --feed-queue N (default\n"
          "1000, drop-oldest). Up to 4 endpoints; nothing is fed while the clock is before 2025.\n"
          "--status-files writes /tmp/iri_status.txt and .json each second, /tmp/iri_frames.txt (last 300 IDA)\n"
          "and /tmp/iri_acars.txt (last 100 events) from a housekeeping thread. Live default on, replay off;\n"
          "--no-status-files opts out, --status-dir DIR for another directory.\n"
          "--search-ladder N (bounded search) widens bursts the downlink hint search misses: 1 uplink hints,\n"
          "2 also wide downlink hints, 3 also the wide full search; level 0 output is unchanged.\n"
          "--hint-track makes ladder level 2 phase-tracked slicing at the downlink hint windows (lattice-gated)\n"
          "instead of the wide downlink hint search; --hint-track-wide tracks, then runs the wide hint search\n"
          "(the live default; replay needs it explicitly). --no-hint-track (live) keeps the wide hint search.\n"
          "--takeover-sample-index N replays a saved live-edge capture: bursts first-chunked, and heartbeat,\n"
          "PPS and hint records indexed, more than 50 ms before N are leading (reader rule).\n",
          stream);
    fputs("PPS time: with PPS records and a synced clock (live: the feed's time marker), IDA fragments and\n"
          "ACARS events get rx_time_utc from the PPS edges and the measured sample rate, with time_quality\n"
          "pps_locked (within 2 s of an edge) or holdover (up to 10 s); otherwise nothing changes. Feed\n"
          "timestamps stay the send time. --pps-anchor INDEX@UNIX_SECONDS[.FRACTION] (replay) names the UTC\n"
          "time at which sample INDEX was current, in place of the live clock.\n"
          "--summary reports counts and suppresses per-record JSON.\n"
          "--frames emits downlink frame candidates for the 382-bit profile.\n"
          "--ida-fragments emits CRC-checked IDA fragments recovered from ABI 4 IQ.\n"
          "--sbd-messages emits supported SBD payloads and, with --uplink, assembled uplink IDA.\n"
          "--acars decodes ACARS from the supported ABI 4 SBD profiles.\n"
          "--ida-search full|bounded|hint-window|hint-first|wide-hint-first|wide-full selects the replay search\n"
          "(default full).\n"
          "--fallback-samples-per-second N sets the bounded fallback budget (default 120000; 0 disables).\n"
          "--fallback-max-samples N caps each bounded fallback attempt (default 4096).\n"
          "--search-trace prints bounded replay acquisition outcomes to stderr.\n"
          "--ira-output FILE (experimental ring-alert diagnostics; needs --lo-hz and a hint search such as\n"
          "--ida-search bounded; replay and live) reads bursts in --ira-band LOW_HZ HIGH_HZ (default 1626200000\n"
          "1626350000) that gave no IDA frame again at their downlink hints and writes one JSON line per sync to\n"
          "FILE only: the IRA header (satellite, beam, position) when its BCH and parity checks pass, else the\n"
          "reason; paging is never read. Nothing else changes. FILE is never overwritten: replay refuses an\n"
          "existing file; live moves it to FILE.1 first. --ira-rotate-bytes N (live default 4194304, replay\n"
          "none) moves FILE to FILE.1 past N bytes, so at most two files are kept.\n",
          stream);
    fputs("--feed-ira udp:HOST:PORT (one endpoint; same needs and band as --ira-output) sends each valid IRA\n"
          "header as one JSON datagram, {\"iridium\":{...,\"ira\":{...}}}, to that endpoint only, never to the\n"
          "ACARS feeds: at once with no corrected bits, else only if the nearest decode in time (within 10 s; the\n"
          "same satellite, position type and footprint beam) confirms it: its position within 2|dt|+3 units of\n"
          "4 km. A decode with more corrected bits than the held one confirms it but never contradicts it.\n"
          "--feed-ira-interval SECONDS sends at most one per satellite (or satellite and beam) per interval.\n"
          "--verbose-continuity prints every IQ discontinuity and incomplete burst.\n"
          "--stage-timing reports sampled input, parser and record CPU and measured search and event CPU.\n"
          "Live --ring-copy-64 opts into aligned 64-bit DDR reads with --ring-batch.\n"
          "Live --ring-batch copies published spans with memcpy and commits up to 128 records per RPTR update;\n"
          "--no-ring-span keeps the per-record copy and eight-record commits.\n"
          "Live --live-trace prints per-second rates, per-thread CPU, queue waits and depth, reschedule IPIs,\n"
          "bursts started and hint records.\n"
          "With --decode-worker, live pins the reader to CPU0 and the worker to CPU1 and uses a 250 ms worker\n"
          "queue (sized at 30 MB/s; a blocked reader wakes at half depth). --no-pin-threads and\n"
          "--worker-queue-ms N override them; N <= 5 gives the minimum 8-block queue. Replay keeps the 8-block\n"
          "unpinned queue unless given --pin-threads or --worker-queue-ms.\n"
          "Live starts at the live edge (RPTR = WPTR) and reports the skipped bytes; --drain-backlog reads the\n"
          "published backlog from the current RPTR instead. Bursts open at takeover are dropped as leading chunks.\n"
          "--decode-worker runs ordered ACARS decoding on a second core with bounded search and zero fallback.\n"
          "--uplink enables hint-guided recovery of the observed ABI 4 uplink profile.\n"
          "--lo-hz adds an estimated RF frequency to --acars events.\n"
          "Live mode requires an enabled ABI 4 ring and a confirmed single-consumer handoff.\n"
          "--synthetic-acars decodes one complete ABI 4 synthetic transfer per input.\n"
          "decode-ida extracts a CRC-checked fragment from 382 downlink bits.\n"
          "decode-sbd validates assembled downlink ACARS payloads in order (--uplink: Iridium uplink,\n"
          "air-to-ground ACARS).\n"
          "Omitted IQ magnitude_raw and noise_raw fields both default to zero.\n"
          "PPS records carry clock metadata. Hint scores are null when unavailable.\n"
          "Exit nonzero on malformed data, burst loss, or I/O errors.\n",
          stream);
}

int main(int argc, char **argv)
{
    if ((argc == 2 && strcmp(argv[1], "--help") == 0) ||
        (argc == 3 && (strcmp(argv[1], "replay") == 0 || strcmp(argv[1], "live") == 0) &&
         strcmp(argv[2], "--help") == 0)) {
        usage(stdout);
        return EXIT_SUCCESS;
    }
    if (argc >= 3 && strcmp(argv[1], "decode-sbd") == 0)
        return decode_sbd_acars(argc - 2, argv + 2);
    if (argc == 3 && strcmp(argv[1], "decode-ida") == 0)
        return print_downlink_ida(argv[2]);
    if (argc >= 2 && strcmp(argv[1], "live") == 0)
        return live_main(argc, argv);
    if (argc < 3 || strcmp(argv[1], "replay") != 0) {
        usage(stderr);
        return 2;
    }

    int path_index = 2;
    struct replay_options options = {.abi = FPGA_RING_ABI_V4,
                                     .slot_count = FPGA_RING_SLOT_COUNT,
                                     .fallback = {.rate = DEFAULT_FALLBACK_RATE, .limit = DEFAULT_FALLBACK_LIMIT},
                                     .ladder_max = -1};
    bool has_fallback_option = false;
    const char *ira_feed_endpoint = NULL; /* --feed-ira */
    double ira_feed_interval = 0;
    while (path_index < argc) {
        const char *option = argv[path_index];
        if (strcmp(option, "--decode-worker") == 0) {
            options.decode_worker = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--pin-threads") == 0) {
            options.pin_threads = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--status-files") == 0 || strcmp(option, "--no-status-files") == 0) {
            options.status_files = strcmp(option, "--status-files") == 0;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--status-dir") == 0 && path_index + 1 < argc) {
            options.status_dir = argv[path_index + 1];
            path_index += 2;
            continue;
        }
        int feed_option = parse_feed_option(argc, argv, &path_index, &options.feed, "replay");
        if (!feed_option)
            feed_option =
                parse_ira_feed_option(argc, argv, &path_index, &ira_feed_endpoint, &ira_feed_interval, "replay");
        if (feed_option < 0)
            return 2;
        if (feed_option) {
            ++path_index;
            continue;
        }
        if (strcmp(option, "--search-ladder") == 0) {
            unsigned long level;
            if (argc - path_index < 3 || !parse_unsigned(argv[path_index + 1], &level) || level > 3) {
                fputs("replay: --search-ladder needs a level from 0 to 3\n", stderr);
                return 2;
            }
            options.ladder_max = (int)level;
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--hint-track") == 0 || strcmp(option, "--hint-track-wide") == 0) {
            options.hint_track = strcmp(option, "--hint-track") ? HINT_TRACK_THEN_WIDE : HINT_TRACK_ONLY;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--worker-queue-ms") == 0) {
            unsigned long ms;
            if (argc - path_index < 3 || !parse_unsigned(argv[path_index + 1], &ms) || !ms) {
                fputs("replay: --worker-queue-ms needs a positive integer\n", stderr);
                return 2;
            }
            options.worker_blocks = queue_blocks_for_ms(ms);
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--capture-window") == 0) {
            options.capture_window = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--takeover-sample-index") == 0) {
            char *end = NULL;
            errno = 0;
            if (argc - path_index < 3 || !argv[path_index + 1][0] || argv[path_index + 1][0] == '-')
                goto bad_takeover;
            options.takeover_index = strtoull(argv[path_index + 1], &end, 10);
            if (errno || *end) {
            bad_takeover:
                fputs("replay: --takeover-sample-index needs an unsigned sample index\n", stderr);
                return 2;
            }
            options.has_takeover_index = true;
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--uplink") == 0) {
            options.uplink = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--pps-anchor") == 0) {
            if (argc - path_index < 3 || !parse_pps_anchor(argv[path_index + 1], &options.pps_anchor)) {
                fputs("replay: --pps-anchor needs SAMPLE_INDEX@UNIX_SECONDS[.FRACTION]\n", stderr);
                return 2;
            }
            options.has_pps_anchor = true;
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--ira-output") == 0) {
            if (argc - path_index < 3) {
                fputs("replay: --ira-output needs an output file\n", stderr);
                return 2;
            }
            options.ira_path = argv[path_index + 1];
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--ira-rotate-bytes") == 0) {
            if (argc - path_index < 3 || !parse_unsigned(argv[path_index + 1], &options.ira_rotate_bytes) ||
                !options.ira_rotate_bytes) {
                fputs("replay: --ira-rotate-bytes needs a positive size\n", stderr);
                return 2;
            }
            path_index += 2;
            continue;
        }
        if (strcmp(option, "--ira-band") == 0) {
            if (argc - path_index < 4 ||
                !parse_ira_band(argv[path_index + 1], argv[path_index + 2], options.ira_band_hz)) {
                fputs("replay: --ira-band needs LOW_HZ HIGH_HZ, low below high\n", stderr);
                return 2;
            }
            path_index += 3;
            continue;
        }
        if (strcmp(option, "--search-trace") == 0) {
            options.fallback.trace = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--verbose-continuity") == 0) {
            options.verbose_continuity = true;
            ++path_index;
            continue;
        }
        if (strcmp(option, "--stage-timing") == 0) {
            options.stage_timing = true;
            ++path_index;
            continue;
        }
        enum replay_output output = REPLAY_RECORDS;
        if (strcmp(option, "--summary") == 0)
            output = REPLAY_SUMMARY;
        else if (strcmp(option, "--frames") == 0)
            output = REPLAY_FRAMES;
        else if (strcmp(option, "--synthetic-acars") == 0)
            output = REPLAY_SYNTHETIC_ACARS;
        else if (strcmp(option, "--ida-fragments") == 0)
            output = REPLAY_IDA_FRAGMENTS;
        else if (strcmp(option, "--sbd-messages") == 0)
            output = REPLAY_SBD_MESSAGES;
        else if (strcmp(option, "--acars") == 0)
            output = REPLAY_ACARS;
        if (output != REPLAY_RECORDS) {
            if (options.output != REPLAY_RECORDS && options.output != output) {
                fputs("replay: choose one output mode\n", stderr);
                return 2;
            }
            options.output = output;
            ++path_index;
            continue;
        }
        bool selecting_abi = strcmp(option, "--abi") == 0;
        bool selecting_lo = strcmp(option, "--lo-hz") == 0;
        bool selecting_search = strcmp(option, "--ida-search") == 0;
        bool selecting_fallback = fallback_option(option);
        if (!selecting_abi && !selecting_lo && !selecting_search && !selecting_fallback &&
            strcmp(option, "--slot-count") != 0)
            break;
        if (argc - path_index < 3) {
            usage(stderr);
            return 2;
        }
        const char *value = argv[path_index + 1];
        if (selecting_search) {
            if (strcmp(value, "full") == 0)
                options.search = IDA_SEARCH_FULL;
            else if (strcmp(value, "hint-window") == 0)
                options.search = IDA_SEARCH_HINT_WINDOW;
            else if (strcmp(value, "hint-first") == 0)
                options.search = IDA_SEARCH_HINT_FIRST;
            else if (strcmp(value, "wide-hint-first") == 0)
                options.search = IDA_SEARCH_WIDE_HINT_FIRST;
            else if (strcmp(value, "wide-full") == 0)
                options.search = IDA_SEARCH_WIDE_FULL;
            else if (strcmp(value, "bounded") == 0)
                options.search = IDA_SEARCH_BOUNDED;
            else {
                fputs("replay: invalid --ida-search mode\n", stderr);
                return 2;
            }
            path_index += 2;
            continue;
        }
        unsigned long number;
        bool invalid_number = !parse_unsigned(value, &number);
        if (selecting_fallback) {
            if (invalid_number || !set_fallback(&options.fallback, option, number)) {
                fputs("replay: invalid fallback limit\n", stderr);
                return 2;
            }
            has_fallback_option = true;
        } else if (selecting_abi) {
            if (invalid_number || number != FPGA_RING_ABI_V4) {
                fputs("replay: --abi must be 4\n", stderr);
                return 2;
            }
            options.abi = (enum fpga_ring_abi)number;
        } else if (selecting_lo) {
            if (invalid_number || !number || number > UINT32_MAX) {
                fputs("replay: invalid LO frequency\n", stderr);
                return 2;
            }
            options.lo_hz = (uint32_t)number;
        } else if (invalid_number || number < 1 || number > FPGA_RING_SLOT_COUNT) {
            fprintf(stderr, "replay: --slot-count must be between 1 and %d\n", FPGA_RING_SLOT_COUNT);
            return 2;
        } else {
            options.slot_count = (unsigned)number;
        }
        path_index += 2;
    }
    if ((options.search != IDA_SEARCH_FULL || options.uplink) && !needs_ida(options.output)) {
        fputs("replay: hint search requires IDA, SBD, or ACARS recovery\n", stderr);
        return 2;
    }
    bool ira = options.ira_path || ira_feed_endpoint;
    if (options.ira_rotate_bytes && !options.ira_path) {
        fputs("replay: --ira-rotate-bytes requires --ira-output\n", stderr);
        return 2;
    }
    if (options.ira_band_hz[1] && !ira) {
        fputs("replay: --ira-band requires --ira-output or --feed-ira\n", stderr);
        return 2;
    }
    if (ira_feed_interval > 0 && !ira_feed_endpoint) {
        fputs("replay: --feed-ira-interval requires --feed-ira\n", stderr);
        return 2;
    }
    if (ira && (!needs_ida(options.output) || !options.lo_hz || options.search == IDA_SEARCH_FULL)) {
        /* The full search keeps no downlink hints, and candidates are read only at hints. */
        fputs("replay: --ira-output and --feed-ira require --lo-hz, IDA, SBD, or ACARS recovery and a hint search"
              " (--ida-search bounded, as live)\n",
              stderr);
        return 2;
    }
    if (ira && !options.ira_band_hz[1]) { /* the ring-alert channel, 1626.2708 MHz, with Doppler */
        options.ira_band_hz[0] = 1626200000.0;
        options.ira_band_hz[1] = 1626350000.0;
    }
    if (options.search != IDA_SEARCH_BOUNDED && (has_fallback_option || options.fallback.trace)) {
        fputs("replay: fallback settings and --search-trace require --ida-search bounded\n", stderr);
        return 2;
    }
    if (options.decode_worker &&
        (options.output != REPLAY_ACARS || options.search != IDA_SEARCH_BOUNDED || options.fallback.rate)) {
        fputs("replay: --decode-worker requires --acars --ida-search bounded --fallback-samples-per-second 0\n",
              stderr);
        return 2;
    }
    if (options.ladder_max >= 0 && (options.search != IDA_SEARCH_BOUNDED || options.uplink)) {
        fputs("replay: --search-ladder requires --ida-search bounded (and replaces --uplink)\n", stderr);
        return 2;
    }
    if (options.hint_track && options.ladder_max < 0) {
        fputs("replay: --hint-track[-wide] requires --search-ladder\n", stderr);
        return 2;
    }
    if (options.has_takeover_index && !options.capture_window) {
        fputs("replay: --takeover-sample-index requires --capture-window\n", stderr);
        return 2;
    }
    if (options.output == REPLAY_SYNTHETIC_ACARS && options.capture_window) {
        fputs("replay: --synthetic-acars requires a complete input (no --capture-window)\n", stderr);
        return 2;
    }
    bool end_of_options = path_index < argc && strcmp(argv[path_index], "--") == 0;
    if (end_of_options)
        ++path_index;
    if (path_index == argc || (!end_of_options && strncmp(argv[path_index], "--", 2) == 0)) {
        usage(stderr);
        return 2;
    }
    bool seen_stdin = false;
    for (int i = path_index; i < argc; ++i) {
        if (strcmp(argv[i], "-") == 0) {
            if (seen_stdin) {
                fputs("replay: use standard input for at most one capture epoch\n", stderr);
                return 2;
            }
            seen_stdin = true;
        }
    }

    struct sigaction action = {.sa_handler = stop_replay};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL) < 0 || signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("replay: signal setup");
        return EXIT_FAILURE;
    }

    FILE *ira_file = NULL;
    if (options.ira_path) {
        ira_file = open_ira_output(options.ira_path, false, "replay");
        options.ira_out = &ira_file;
        if (!ira_file)
            return EXIT_FAILURE;
    }
    if (ira_feed_endpoint) {
        const struct ira_feed_config config = {.endpoint = ira_feed_endpoint,
                                               .station = options.feed.station,
                                               .sync_file = options.feed.sync_file,
                                               .interval_s = ira_feed_interval};
        options.ira_feed = ira_feed_start(&config, stderr);
        if (!options.ira_feed) {
            if (ira_file)
                fclose(ira_file);
            return EXIT_FAILURE;
        }
    }
    bool multiple = argc - path_index > 1;
    int status = EXIT_SUCCESS;
    for (int i = path_index; i < argc; ++i) {
        const char *path = argv[i];
        int input_index = multiple ? i - path_index : -1;
        if (multiple)
            fprintf(stderr, "replay: input %d (%s)\n", input_index, path);
        bool use_stdin = strcmp(path, "-") == 0;
        int input = use_stdin ? STDIN_FILENO : -1;
        if (!use_stdin && !stop_requested)
            input = open(path, O_RDONLY);
        if (input < 0 && !stop_requested) {
            fprintf(stderr, "replay: %s: %s\n", path, strerror(errno));
            status = EXIT_FAILURE;
            break;
        }
        replay_input = input;
        int epoch_status = replay_records(input, &options);
        replay_input = -1;
        if (!use_stdin && input >= 0 && !stop_requested)
            close(input);
        if (stop_requested) {
            status = 128 + SIGTERM;
            break;
        }
        if (epoch_status != EXIT_SUCCESS)
            status = epoch_status;
    }
    if (ira_file && fclose(ira_file) && status == EXIT_SUCCESS) {
        fprintf(stderr, "replay: cannot write %s\n", options.ira_path);
        status = EXIT_FAILURE;
    }
    write_ira_feed_summary("replay", options.ira_feed);
    ira_feed_free(options.ira_feed);
    return status;
}
