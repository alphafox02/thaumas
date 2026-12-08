/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _GNU_SOURCE

#include "status.h"

#include "feeder.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { FRAME_RING = 1024, EVENT_RING = 128, FRAME_LINES = 300, EVENT_LINES = 100, LINE_BYTES = 200, EVENT_BYTES = 360 };

/* Single producer, single consumer; the producer drops when full and never waits. */
#define RING(name, type, size)                                                                                         \
    struct name {                                                                                                      \
        type slots[size];                                                                                              \
        unsigned head, tail; /* __atomic: head written by the producer, tail by the consumer */                        \
        uint64_t dropped;                                                                                              \
    }
RING(fragment_ring, struct status_fragment, FRAME_RING);
RING(event_ring, struct status_event, EVENT_RING);

struct status {
    char directory[128];
    pthread_t thread;
    bool stopping, started, have_registers;
    int cpu;
    /* seqlock'd counters */
    unsigned sequence;
    struct status_counters published;
    unsigned queue_peak; /* __atomic max, exchanged each second */
    struct fragment_ring fragments;
    struct event_ring events;
    struct status_registers registers;
    const struct feeder *feeder;
    pthread_mutex_t registers_lock; /* registers and feeder: taken only at attach/detach and by housekeeping */
    /* housekeeping state */
    char frame_lines[FRAME_LINES][LINE_BYTES];
    unsigned frame_next, frame_count;
    char event_lines[EVENT_LINES][EVENT_BYTES];
    unsigned event_next, event_count;
    uint64_t ticks, write_failures;
    bool write_warned;
};

void status_publish(struct status *s, const struct status_counters *c)
{
    if (!s)
        return;
    unsigned sequence = __atomic_load_n(&s->sequence, __ATOMIC_RELAXED);
    __atomic_store_n(&s->sequence, sequence + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&s->published.bursts_started, c->bursts_started, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.bursts_searched, c->bursts_searched, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.bursts_hinted, c->bursts_hinted, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.hints, c->hints, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ida, c->ida, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.acars, c->acars, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ladder_level, c->ladder_level, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.pps_state, c->pps_state, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.pps_ppb, c->pps_ppb, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.pps_offset_us, c->pps_offset_us, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira, c->ira, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_valid, c->ira_valid, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_rejected, c->ira_rejected, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_no_sync, c->ira_no_sync, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_unhinted, c->ira_unhinted, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_feed, c->ira_feed, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_sent, c->ira_sent, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_held, c->ira_held, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_confirmed, c->ira_confirmed, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_unconfirmed_dropped, c->ira_unconfirmed_dropped, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_thinned, c->ira_thinned, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_send_errors, c->ira_send_errors, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_no_time, c->ira_no_time, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_decode_time, c->ira_decode_time, __ATOMIC_RELAXED);
    __atomic_store_n(&s->published.ira_contradicted, c->ira_contradicted, __ATOMIC_RELAXED);
    __atomic_store_n(&s->sequence, sequence + 2, __ATOMIC_RELEASE);
}

static void read_counters(struct status *s, struct status_counters *c)
{
    for (;;) {
        unsigned before = __atomic_load_n(&s->sequence, __ATOMIC_ACQUIRE);
        if (before & 1)
            continue;
        c->bursts_started = __atomic_load_n(&s->published.bursts_started, __ATOMIC_RELAXED);
        c->bursts_searched = __atomic_load_n(&s->published.bursts_searched, __ATOMIC_RELAXED);
        c->bursts_hinted = __atomic_load_n(&s->published.bursts_hinted, __ATOMIC_RELAXED);
        c->hints = __atomic_load_n(&s->published.hints, __ATOMIC_RELAXED);
        c->ida = __atomic_load_n(&s->published.ida, __ATOMIC_RELAXED);
        c->acars = __atomic_load_n(&s->published.acars, __ATOMIC_RELAXED);
        c->ladder_level = __atomic_load_n(&s->published.ladder_level, __ATOMIC_RELAXED);
        c->pps_state = __atomic_load_n(&s->published.pps_state, __ATOMIC_RELAXED);
        c->pps_ppb = __atomic_load_n(&s->published.pps_ppb, __ATOMIC_RELAXED);
        c->pps_offset_us = __atomic_load_n(&s->published.pps_offset_us, __ATOMIC_RELAXED);
        c->ira = __atomic_load_n(&s->published.ira, __ATOMIC_RELAXED);
        c->ira_valid = __atomic_load_n(&s->published.ira_valid, __ATOMIC_RELAXED);
        c->ira_rejected = __atomic_load_n(&s->published.ira_rejected, __ATOMIC_RELAXED);
        c->ira_no_sync = __atomic_load_n(&s->published.ira_no_sync, __ATOMIC_RELAXED);
        c->ira_unhinted = __atomic_load_n(&s->published.ira_unhinted, __ATOMIC_RELAXED);
        c->ira_feed = __atomic_load_n(&s->published.ira_feed, __ATOMIC_RELAXED);
        c->ira_sent = __atomic_load_n(&s->published.ira_sent, __ATOMIC_RELAXED);
        c->ira_held = __atomic_load_n(&s->published.ira_held, __ATOMIC_RELAXED);
        c->ira_confirmed = __atomic_load_n(&s->published.ira_confirmed, __ATOMIC_RELAXED);
        c->ira_unconfirmed_dropped = __atomic_load_n(&s->published.ira_unconfirmed_dropped, __ATOMIC_RELAXED);
        c->ira_thinned = __atomic_load_n(&s->published.ira_thinned, __ATOMIC_RELAXED);
        c->ira_send_errors = __atomic_load_n(&s->published.ira_send_errors, __ATOMIC_RELAXED);
        c->ira_no_time = __atomic_load_n(&s->published.ira_no_time, __ATOMIC_RELAXED);
        c->ira_decode_time = __atomic_load_n(&s->published.ira_decode_time, __ATOMIC_RELAXED);
        c->ira_contradicted = __atomic_load_n(&s->published.ira_contradicted, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s->sequence, __ATOMIC_RELAXED) == before)
            return;
    }
}

void status_queue_depth(struct status *s, unsigned depth)
{
    if (!s)
        return;
    unsigned peak = __atomic_load_n(&s->queue_peak, __ATOMIC_RELAXED);
    while (depth > peak &&
           !__atomic_compare_exchange_n(&s->queue_peak, &peak, depth, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

#define PUSH(ring, size, item)                                                                                         \
    do {                                                                                                               \
        unsigned head_ = __atomic_load_n(&(ring)->head, __ATOMIC_RELAXED);                                             \
        unsigned tail_ = __atomic_load_n(&(ring)->tail, __ATOMIC_ACQUIRE);                                             \
        if (head_ - tail_ == (size)) {                                                                                 \
            ++(ring)->dropped;                                                                                         \
            break;                                                                                                     \
        }                                                                                                              \
        (ring)->slots[head_ % (size)] = *(item);                                                                       \
        __atomic_store_n(&(ring)->head, head_ + 1, __ATOMIC_RELEASE);                                                  \
    } while (0)

void status_fragment(struct status *s, const struct status_fragment *f)
{
    if (s)
        PUSH(&s->fragments, FRAME_RING, f);
}

void status_event(struct status *s, const struct status_event *e)
{
    if (s)
        PUSH(&s->events, EVENT_RING, e);
}

/* --- housekeeping ----------------------------------------------------------------------------- */

/* Write NAME through a temporary file and rename it over the old one. The temporary file is never
 * followed through a symbolic link. A failure is counted (status_write_failures) and reported once. */
static void replace_file(struct status *s, const char *name, const char *data, size_t length)
{
    char path[256], temp[272];
    snprintf(path, sizeof path, "%s/%s", s->directory, name);
    snprintf(temp, sizeof temp, "%s.tmp", path);
    int fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    bool ok = f != NULL;
    if (!f && fd >= 0)
        close(fd);
    if (f) {
        ok = fwrite(data, 1, length, f) == length;
        ok = fclose(f) == 0 && ok;
        ok = ok && rename(temp, path) == 0;
    }
    if (!ok) {
        ++s->write_failures;
        if (!s->write_warned)
            fprintf(stderr, "status: cannot replace %s: %s (warning once)\n", path, strerror(errno));
        s->write_warned = true;
    }
}

/* Growth of a 32-bit board counter since LAST; a smaller value means the counter restarted (soft reset). */
static uint32_t counter_growth(uint32_t last, uint32_t now)
{
    return now >= last ? now - last : now;
}

static void clock_text(double wall, char *out, size_t size, bool fraction)
{
    time_t seconds = (time_t)wall;
    struct tm utc;
    gmtime_r(&seconds, &utc);
    if (fraction)
        snprintf(out, size, "%02d:%02d:%07.4f", utc.tm_hour, utc.tm_min, utc.tm_sec + (wall - (double)seconds));
    else
        snprintf(out, size, "%02d:%02d:%02d", utc.tm_hour, utc.tm_min, utc.tm_sec);
}

static void format_fragment(const struct status_fragment *f, char *line)
{
    char when[32], payload[3 * 20 + 1] = "";
    clock_text(f->wall_time, when, sizeof when, true);
    for (unsigned i = 0; i < f->length && i < 20; ++i)
        snprintf(payload + 3 * (size_t)i, 4, i ? ".%02x" : "%02x", f->payload[i]);
    if (f->length > 1) /* "%02x" for the first byte is 2 characters, the rest 3 */
        memmove(payload + 2, payload + 3, strlen(payload + 3) + 1);
    /* IQ record w3: magnitude (signed) and noise, both Q8.8 log2 power (docs/FPGA_INTERFACE.md);
     * dB = raw / 256 * 3.0103. Printed as level|noise|snr. */
    const double db = 3.0103 / 256;
    double snr = (int16_t)f->magnitude * db, noise = f->noise * db, level = noise + snr;
    unsigned h = f->header;
    snprintf(line, LINE_BYTES, "IDA: %s %.0f %s %.1f|%.1f|%.1f tag=%u%u%u cont=%u seg=%u ctr=%u len=%u [%s] CRC:OK\n",
             when, f->freq_hz, f->uplink ? "UL" : "DL", level, noise, snr, (h >> 19) & 1, (h >> 18) & 1, (h >> 17) & 1,
             (h >> 16) & 1, (h >> 15) & 1, (h >> 12) & 7, f->length, payload);
}

static void format_event(const struct status_event *e, char *line)
{
    char when[16], head[160];
    struct status_event copy = *e; /* a local copy, so nothing overlaps the destination */
    clock_text(copy.wall_time, when, sizeof when, false);
    snprintf(head, sizeof head, "%s %s %-7s %-3s %c %-6s %s%s%s%s", when, copy.uplink ? "UL" : "DL", copy.tail,
             copy.label, copy.block ? copy.block : '-', copy.flight[0] ? copy.flight : "-",
             copy.incomplete ? "[incomplete] " : "", copy.summary[0] ? "[" : "", copy.summary,
             copy.summary[0] ? "] " : "");
    snprintf(line, EVENT_BYTES, "%s%s\n", head, copy.text);
}

struct cpu_sample {
    uint64_t total[2], idle[2];
};

static void read_cpu(struct cpu_sample *c)
{
    memset(c, 0, sizeof *c);
    FILE *f = fopen("/proc/stat", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f)) {
        /* "cpuN user nice system idle iowait ...": per-CPU lines only, with at least four counters. */
        if (strncmp(line, "cpu", 3) != 0 || line[3] < '0' || line[3] > '9')
            continue;
        char *end;
        errno = 0;
        unsigned long cpu = strtoul(line + 3, &end, 10);
        if (end == line + 3 || errno)
            continue;
        unsigned long long v[8] = {0};
        int fields = 0;
        for (const char *field = end; fields < 8; ++fields) {
            unsigned long long value = strtoull(field, &end, 10);
            if (end == field || errno)
                break;
            v[fields] = value;
            field = end;
        }
        if (fields >= 4 && cpu < 2) {
            for (int i = 0; i < 8; ++i)
                c->total[cpu] += v[i];
            c->idle[cpu] = v[3] + v[4];
        }
    }
    if (f)
        fclose(f);
}

static void *run(void *data)
{
    struct status *s = data;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    struct status_counters first, last;
    read_counters(s, &first);
    last = first;
    struct cpu_sample cpu_last;
    read_cpu(&cpu_last);
    uint32_t drops_last = 0, busy_last = 0;
    uint64_t lost = 0; /* ring drops + busy since the registers were attached */
    bool baseline = false;
    unsigned acars_minute[60] = {0}, minute_slot = 0;
    struct timespec started;
    clock_gettime(CLOCK_MONOTONIC, &started);
    for (uint64_t tick = 1;; ++tick) {
        /* Sleep to the next whole second in 100 ms steps; on stop, write one last tick and leave. */
        bool stopping = false;
        for (;;) {
            stopping = __atomic_load_n(&s->stopping, __ATOMIC_ACQUIRE);
            struct timespec now_m;
            clock_gettime(CLOCK_MONOTONIC, &now_m);
            int64_t left = ((int64_t)started.tv_sec + (int64_t)tick - now_m.tv_sec) * 1000000000LL +
                           (started.tv_nsec - now_m.tv_nsec);
            if (stopping || left <= 0)
                break;
            struct timespec step = {0, left < 100000000 ? (long)left : 100000000L};
            nanosleep(&step, NULL);
        }
        struct status_counters now;
        read_counters(s, &now);
        struct cpu_sample cpu;
        read_cpu(&cpu);
        double busy[2];
        for (int i = 0; i < 2; ++i) {
            uint64_t total = cpu.total[i] - cpu_last.total[i], idle = cpu.idle[i] - cpu_last.idle[i];
            busy[i] = total ? 100.0 * (double)(total - idle) / (double)total : 0;
        }
        cpu_last = cpu;
        double backlog = 0;
        pthread_mutex_lock(&s->registers_lock);
        if (s->have_registers) {
            const struct status_registers *r = &s->registers;
            uint32_t drops = r->read(r->context, r->drops), busy_count = r->read(r->context, r->busy);
            if (baseline)
                lost += counter_growth(drops_last, drops) + counter_growth(busy_last, busy_count);
            drops_last = drops;
            busy_last = busy_count;
            baseline = true;
            /* RPTR first: WPTR only grows meanwhile, so the fill is never negative; clamped to the ring. */
            uint32_t rptr = r->read(r->context, r->rptr);
            uint32_t fill = r->read(r->context, r->wptr) - rptr;
            if (fill > r->ring_bytes)
                fill = r->ring_bytes;
            backlog = r->ring_bytes ? 100.0 * fill / r->ring_bytes : 0;
        }
        struct feed_stats feeds[FEED_MAX_ENDPOINTS];
        uint64_t feed_queue_dropped = 0;
        unsigned feed_count = feeder_snapshot(s->feeder, feeds, FEED_MAX_ENDPOINTS, &feed_queue_dropped);
        pthread_mutex_unlock(&s->registers_lock);
        unsigned peak = __atomic_exchange_n(&s->queue_peak, 0, __ATOMIC_RELAXED);
        uint64_t i = now.bursts_started - last.bursts_started, o = now.hints - last.hints;
        uint64_t searched = now.bursts_searched - last.bursts_searched, hinted = now.bursts_hinted - last.bursts_hinted;
        uint64_t ida = now.ida - last.ida;
        acars_minute[minute_slot] = (unsigned)(now.acars - last.acars);
        minute_slot = (minute_slot + 1) % 60;
        unsigned acars_per_minute = 0;
        for (int k = 0; k < 60; ++k)
            acars_per_minute += acars_minute[k];
        uint64_t total_bursts = now.bursts_started - first.bursts_started, total_hints = now.hints - first.hints;
        double seconds = (double)tick;
        double i_ok = searched ? 100.0 * (double)hinted / (double)searched : 0;
        double ok_pct = i ? 100.0 * (double)o / (double)i : 0;
        double ok_avg_pct = total_bursts ? 100.0 * (double)total_hints / (double)total_bursts : 0;
        time_t wall = time(NULL);
        char text[1792], json[2816]; /* up to 4 feed endpoints with 79-character targets fit, and the ira counters */
        int n = snprintf(
            text, sizeof text,
            "%lld | i: %" PRIu64 "/s | i_avg: %.1f/s | q_max: %u | i_ok: %.0f%% | o: %" PRIu64
            "/s | ok: %.0f%% | ok: %" PRIu64 "/s | ok_avg: %.0f%% | ok: %" PRIu64 " | ok_avg: %.1f/s | d: %" PRIu64
            " || ida: %" PRIu64 "/s | acars: %u/min | backlog: %.1f%% | L%d | cpu: %.0f%% %.0f%%",
            (long long)wall, i, (double)total_bursts / seconds, peak, i_ok, o, ok_pct, o, ok_avg_pct, total_hints,
            (double)total_hints / seconds, lost, ida, acars_per_minute, backlog, now.ladder_level, busy[0], busy[1]);
        int m = snprintf(json, sizeof json,
                         "{\"time\":%lld,\"i\":%" PRIu64 ",\"i_avg\":%.1f,\"q_max\":%u,\"i_ok_pct\":%.1f,\"o\":%" PRIu64
                         ",\"ok_pct\":%.1f,\"ok_per_s\":%" PRIu64 ",\"ok_avg_pct\":%.1f,\"ok_total\":%" PRIu64
                         ",\"ok_avg_per_s\":%.1f,\"d\":%" PRIu64 ",\"ida_per_s\":%" PRIu64 ",\"acars_per_min\":%u"
                         ",\"backlog_pct\":%.1f,\"level\":%d,\"cpu0_pct\":%.0f,\"cpu1_pct\":%.0f"
                         ",\"feed_queue_dropped\":%" PRIu64 ",\"feeds\":[",
                         (long long)wall, i, (double)total_bursts / seconds, peak, i_ok, o, ok_pct, o, ok_avg_pct,
                         total_hints, (double)total_hints / seconds, lost, ida, acars_per_minute, backlog,
                         now.ladder_level, busy[0], busy[1], feed_queue_dropped);
        /* One entry per feed endpoint: "| feed tcp:host:port up sent N drop N held N rc N" (UDP: no
         * up/down, no reconnects), and the same counters as JSON objects. */
        for (unsigned k = 0; k < feed_count; ++k) {
            const struct feed_stats *f = &feeds[k];
            if (n > 0 && (size_t)n < sizeof text) {
                int add = f->connected >= 0 ? snprintf(text + n, sizeof text - (size_t)n,
                                                       " | feed %s:%s %s sent %" PRIu64 " drop %" PRIu64
                                                       " held %" PRIu64 " rc %" PRIu64,
                                                       f->kind, f->target, f->connected ? "up" : "down", f->sent,
                                                       f->dropped, f->held_no_time, f->reconnects)
                                            : snprintf(text + n, sizeof text - (size_t)n,
                                                       " | feed %s:%s sent %" PRIu64 " drop %" PRIu64 " held %" PRIu64,
                                                       f->kind, f->target, f->sent, f->dropped, f->held_no_time);
                n = add < 0 ? -1 : n + add;
            }
            if (m > 0 && (size_t)m < sizeof json) {
                int add = snprintf(json + m, sizeof json - (size_t)m,
                                   "%s{\"kind\":\"%s\",\"target\":\"%s\",\"connected\":%s,\"sent\":%" PRIu64
                                   ",\"dropped\":%" PRIu64 ",\"held_no_time\":%" PRIu64 ",\"reconnects\":%" PRIu64
                                   ",\"errors\":%" PRIu64 "}",
                                   k ? "," : "", f->kind, f->target,
                                   f->connected < 0 ? "null"
                                   : f->connected   ? "true"
                                                    : "false",
                                   f->sent, f->dropped, f->held_no_time, f->reconnects, f->errors);
                m = add < 0 ? -1 : m + add;
            }
        }
        /* PPS, last and only once PPS records arrive: "| pps: locked -0.768 ppm clock -44.123 ms" (the
         * system clock minus PPS), and "pps":{...} in the JSON. */
        if (now.pps_state >= 0) {
            static const char *const names[] = {"unanchored", "locked", "holdover"};
            const char *state = names[now.pps_state <= 2 ? now.pps_state : 0];
            double ppm = (double)now.pps_ppb / 1000.0, offset_ms = (double)now.pps_offset_us / 1000.0;
            bool offset = now.pps_offset_us != STATUS_NO_OFFSET;
            if (n > 0 && (size_t)n < sizeof text) {
                int add = offset ? snprintf(text + n, sizeof text - (size_t)n, " | pps: %s %.3f ppm clock %.3f ms",
                                            state, ppm, offset_ms)
                                 : snprintf(text + n, sizeof text - (size_t)n, " | pps: %s %.3f ppm", state, ppm);
                n = add < 0 ? -1 : n + add;
            }
            if (m > 0 && (size_t)m < sizeof json) {
                int add = offset ? snprintf(json + m, sizeof json - (size_t)m,
                                            "],\"pps\":{\"state\":\"%s\",\"ppm\":%.3f,\"clock_offset_ms\":%.3f}}\n",
                                            state, ppm, offset_ms)
                                 : snprintf(json + m, sizeof json - (size_t)m,
                                            "],\"pps\":{\"state\":\"%s\",\"ppm\":%.3f,\"clock_offset_ms\":null}}\n",
                                            state, ppm);
                m = add < 0 ? -1 : m + add;
            }
        } else if (m > 0 && (size_t)m < sizeof json) {
            m += snprintf(json + m, sizeof json - (size_t)m, "]}\n");
        }
        /* Ring-alert diagnostics, last and only with --ira-output: totals since start. The JSON gets
         * "ira":{...} before its closing brace. */
        if (now.ira) {
            if (n > 0 && (size_t)n < sizeof text) {
                int add =
                    snprintf(text + n, sizeof text - (size_t)n,
                             " | ira: valid %" PRIu64 " rejected %" PRIu64 " no_sync %" PRIu64 " unhinted %" PRIu64,
                             now.ira_valid, now.ira_rejected, now.ira_no_sync, now.ira_unhinted);
                n = add < 0 ? -1 : n + add;
            }
            if (now.ira_feed && n > 0 && (size_t)n < sizeof text) {
                int add = snprintf(text + n, sizeof text - (size_t)n,
                                   " | ira feed: sent %" PRIu64 " held %" PRIu64 " confirmed %" PRIu64
                                   " unconfirmed_dropped %" PRIu64 " thinned %" PRIu64 " send_errors %" PRIu64
                                   " no_time %" PRIu64 " decode_time %" PRIu64 " contradicted %" PRIu64,
                                   now.ira_sent, now.ira_held, now.ira_confirmed, now.ira_unconfirmed_dropped,
                                   now.ira_thinned, now.ira_send_errors, now.ira_no_time, now.ira_decode_time,
                                   now.ira_contradicted);
                n = add < 0 ? -1 : n + add;
            }
            if (m >= 2 && (size_t)m < sizeof json) {
                m -= 2; /* "}\n" */
                int add = snprintf(json + m, sizeof json - (size_t)m,
                                   ",\"ira\":{\"valid\":%" PRIu64 ",\"rejected\":%" PRIu64 ",\"no_sync\":%" PRIu64
                                   ",\"unhinted\":%" PRIu64,
                                   now.ira_valid, now.ira_rejected, now.ira_no_sync, now.ira_unhinted);
                m = add < 0 ? -1 : m + add;
            }
            if (now.ira_feed && m > 0 && (size_t)m < sizeof json) {
                int add = snprintf(
                    json + m, sizeof json - (size_t)m,
                    ",\"sent\":%" PRIu64 ",\"held\":%" PRIu64 ",\"confirmed\":%" PRIu64
                    ",\"unconfirmed_dropped\":%" PRIu64 ",\"thinned\":%" PRIu64 ",\"send_errors\":%" PRIu64
                    ",\"no_time\":%" PRIu64 ",\"decode_time\":%" PRIu64 ",\"contradicted\":%" PRIu64,
                    now.ira_sent, now.ira_held, now.ira_confirmed, now.ira_unconfirmed_dropped, now.ira_thinned,
                    now.ira_send_errors, now.ira_no_time, now.ira_decode_time, now.ira_contradicted);
                m = add < 0 ? -1 : m + add;
            }
            if (m > 0 && (size_t)m < sizeof json) {
                int add = snprintf(json + m, sizeof json - (size_t)m, "}}\n");
                m = add < 0 ? -1 : m + add;
            }
        }
        if (n > 0 && (size_t)n < sizeof text)
            n += snprintf(text + n, sizeof text - (size_t)n, "\n");
        last = now;
        if (n > 0)
            replace_file(s, "iri_status.txt", text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
        if (m > 0)
            replace_file(s, "iri_status.json", json, (size_t)m < sizeof json ? (size_t)m : sizeof json - 1);
        /* Drain the rings into fixed line buffers and rewrite the files when something arrived. */
        bool frames = false, events = false;
        unsigned head = __atomic_load_n(&s->fragments.head, __ATOMIC_ACQUIRE);
        for (unsigned t = __atomic_load_n(&s->fragments.tail, __ATOMIC_RELAXED); t != head; ++t) {
            format_fragment(&s->fragments.slots[t % FRAME_RING], s->frame_lines[s->frame_next]);
            s->frame_next = (s->frame_next + 1) % FRAME_LINES;
            if (s->frame_count < FRAME_LINES)
                ++s->frame_count;
            __atomic_store_n(&s->fragments.tail, t + 1, __ATOMIC_RELEASE);
            frames = true;
        }
        head = __atomic_load_n(&s->events.head, __ATOMIC_ACQUIRE);
        for (unsigned t = __atomic_load_n(&s->events.tail, __ATOMIC_RELAXED); t != head; ++t) {
            format_event(&s->events.slots[t % EVENT_RING], s->event_lines[s->event_next]);
            s->event_next = (s->event_next + 1) % EVENT_LINES;
            if (s->event_count < EVENT_LINES)
                ++s->event_count;
            __atomic_store_n(&s->events.tail, t + 1, __ATOMIC_RELEASE);
            events = true;
        }
        static char out[FRAME_LINES * LINE_BYTES];
        if (frames || tick == 1) {
            size_t used = 0;
            for (unsigned k = 0; k < s->frame_count; ++k) {
                const char *line = s->frame_lines[(s->frame_next + FRAME_LINES - s->frame_count + k) % FRAME_LINES];
                size_t length = strlen(line);
                /* NOLINTNEXTLINE(bugprone-not-null-terminated-result): file bytes, written with their length */
                memcpy(out + used, line, length);
                used += length;
            }
            replace_file(s, "iri_frames.txt", out, used);
        }
        static char event_out[EVENT_LINES * EVENT_BYTES];
        if (events || tick == 1) {
            size_t used = 0;
            for (unsigned k = 0; k < s->event_count; ++k) {
                const char *line = s->event_lines[(s->event_next + EVENT_LINES - s->event_count + k) % EVENT_LINES];
                size_t length = strlen(line);
                /* NOLINTNEXTLINE(bugprone-not-null-terminated-result): file bytes, written with their length */
                memcpy(event_out + used, line, length);
                used += length;
            }
            replace_file(s, "iri_acars.txt", event_out, used);
        }
        ++s->ticks;
        if (stopping)
            break;
    }
    return NULL;
}

struct status *status_start(const char *directory, int cpu)
{
    struct status *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    snprintf(s->directory, sizeof s->directory, "%s", directory ? directory : "/tmp");
    s->cpu = cpu;
    s->published.pps_state = -1; /* no PPS line until the decode thread has seen PPS records */
    pthread_mutex_init(&s->registers_lock, NULL);
    if (pthread_create(&s->thread, NULL, run, s) != 0) {
        free(s);
        return NULL;
    }
    s->started = true;
    if (cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET((size_t)cpu, &set);
        pthread_setaffinity_np(s->thread, sizeof set, &set);
    }
    return s;
}

void status_set_registers(struct status *s, const struct status_registers *r)
{
    if (!s)
        return;
    pthread_mutex_lock(&s->registers_lock);
    if (r && r->read) {
        s->registers = *r;
        s->have_registers = true;
    } else {
        s->have_registers = false; /* detach before the mapping goes away */
    }
    pthread_mutex_unlock(&s->registers_lock);
}

void status_set_feeder(struct status *s, const struct feeder *feeder)
{
    if (!s)
        return;
    pthread_mutex_lock(&s->registers_lock);
    s->feeder = feeder;
    pthread_mutex_unlock(&s->registers_lock);
}

void status_stop(struct status *s, const char *command)
{
    if (!s)
        return;
    __atomic_store_n(&s->stopping, true, __ATOMIC_RELEASE);
    if (s->started)
        pthread_join(s->thread, NULL);
    fprintf(stderr,
            "%s: status_files=%s status_ticks=%" PRIu64 " status_write_failures=%" PRIu64
            " status_fragment_ring_drops=%" PRIu64 " status_event_ring_drops=%" PRIu64 "\n",
            command, s->directory, s->ticks, s->write_failures, s->fragments.dropped, s->events.dropped);
    pthread_mutex_destroy(&s->registers_lock);
    free(s);
}
