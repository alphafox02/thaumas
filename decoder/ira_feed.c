/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _GNU_SOURCE

#include "ira_feed.h"

#include "feeder.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const double TICKS_PER_SECOND = 12500000.0;

/* Signed seconds from B to A on the sample-index axis (exact for any pair within an epoch). */
static double seconds_between(uint64_t a, uint64_t b)
{
    return a >= b ? (double)(a - b) / TICKS_PER_SECOND : -((double)(b - a) / TICKS_PER_SECOND);
}

static bool corroborates(const struct ira_feed_decode *a, const struct ira_feed_decode *b)
{
    if (a->epoch != b->epoch || a->sat != b->sat || a->satellite != b->satellite ||
        (!a->satellite && a->beam != b->beam))
        return false;
    double dt = fabs(seconds_between(a->sync_index, b->sync_index));
    if (dt > IRA_FEED_CONFIRM_SECONDS)
        return false;
    double dx = a->x - b->x, dy = a->y - b->y, dz = a->z - b->z;
    return sqrt(dx * dx + dy * dy + dz * dz) <= 2 * dt + 3;
}

static void reset_thinning(struct ira_gate *gate)
{
    for (unsigned sat = 0; sat < 128; ++sat)
        for (unsigned beam = 0; beam < 65; ++beam)
            gate->last_sent[sat][beam] = -1;
}

void ira_gate_init(struct ira_gate *gate, double interval_s,
                   void (*emit)(void *context, const struct ira_feed_decode *decode), void *context)
{
    memset(gate, 0, sizeof *gate);
    gate->emit = emit;
    gate->context = context;
    gate->interval_s = interval_s;
    reset_thinning(gate);
}

/* Thinning, then the send. Times are seconds since the epoch began (the sample-index axis). */
static void emit(struct ira_gate *gate, const struct ira_feed_decode *decode)
{
    if (gate->interval_s > 0 && decode->sat < 128 && decode->beam < 64) {
        double *last = &gate->last_sent[decode->sat][decode->satellite ? 64 : decode->beam];
        double now = (double)decode->sync_index / TICKS_PER_SECOND;
        if (*last >= 0 && fabs(now - *last) < gate->interval_s) {
            ++gate->counts.thinned;
            return;
        }
        *last = now;
    }
    gate->emit(gate->context, decode);
}

static void remove_held(struct ira_gate *gate, unsigned index)
{
    --gate->held_count;
    memmove(&gate->held[index], &gate->held[index + 1], (gate->held_count - index) * sizeof gate->held[0]);
}

static void drop_all_held(struct ira_gate *gate)
{
    gate->counts.unconfirmed_dropped += gate->held_count;
    gate->held_count = 0;
}

void ira_gate_advance(struct ira_gate *gate, uint64_t sync_index, uint32_t epoch)
{
    if (gate->has_epoch && epoch != gate->epoch) { /* the sample index restarted: nothing compares */
        drop_all_held(gate);
        gate->recent_count = 0;
        gate->recent_next = 0;
        reset_thinning(gate);
    }
    gate->has_epoch = true;
    gate->epoch = epoch;
    for (unsigned i = 0; i < gate->held_count;) {
        if (seconds_between(sync_index, gate->held[i].sync_index) > IRA_FEED_CONFIRM_SECONDS) {
            ++gate->counts.unconfirmed_dropped;
            remove_held(gate, i);
        } else {
            ++i;
        }
    }
}

void ira_gate_decode(struct ira_gate *gate, const struct ira_feed_decode *decode)
{
    ira_gate_advance(gate, decode->sync_index, decode->epoch);
    /* Held decodes this one corroborates go first, late, with their own times. */
    bool confirmed = false;
    for (unsigned i = 0; i < gate->held_count;) {
        if (corroborates(&gate->held[i], decode)) {
            struct ira_feed_decode late = gate->held[i];
            remove_held(gate, i);
            ++gate->counts.confirmed;
            confirmed = true;
            emit(gate, &late);
        } else {
            ++i;
        }
    }
    if (!decode->corrected) {
        emit(gate, decode);
    } else {
        ++gate->counts.held;
        for (unsigned i = 0; !confirmed && i < gate->recent_count; ++i)
            confirmed = corroborates(&gate->recent[i], decode);
        if (confirmed) {
            ++gate->counts.confirmed;
            emit(gate, decode);
        } else {
            if (gate->held_count == IRA_FEED_HOLD) { /* full: the oldest is dropped */
                ++gate->counts.unconfirmed_dropped;
                remove_held(gate, 0);
            }
            gate->held[gate->held_count++] = *decode;
        }
    }
    gate->recent[gate->recent_next] = *decode;
    gate->recent_next = (gate->recent_next + 1) % IRA_FEED_RECENT;
    if (gate->recent_count < IRA_FEED_RECENT)
        ++gate->recent_count;
}

void ira_gate_finish(struct ira_gate *gate)
{
    drop_all_held(gate);
    gate->recent_count = 0;
    gate->recent_next = 0;
    gate->has_epoch = false;
    reset_thinning(gate);
}

/* --- Network --------------------------------------------------------------------------------- */

struct ira_feed {
    struct ira_gate gate;
    int fd;
    struct sockaddr_in address;
    char target[300];
    char station[64];
    char sync_file[256];
    FILE *log;
    bool warned;
};

/* JSON string: quotes, backslash and control characters escaped (as feeder.c does). */
static bool json_string(char *out, size_t size, size_t *n, const char *text)
{
    if (*n + 1 >= size)
        return false;
    out[(*n)++] = '"';
    for (const unsigned char *c = (const unsigned char *)text; *c; ++c) {
        if (*n + 7 >= size)
            return false;
        if (*c == '"' || *c == '\\') {
            out[(*n)++] = '\\';
            out[(*n)++] = (char)*c;
        } else if (*c < 0x20 || *c >= 0x7f) {
            *n += (size_t)snprintf(out + *n, size - *n, "\\u%04x", *c);
        } else {
            out[(*n)++] = (char)*c;
        }
    }
    if (*n + 1 >= size)
        return false;
    out[(*n)++] = '"';
    out[*n] = '\0';
    return true;
}

/* Count what snprintf added at *N; false if it did not all fit. */
static bool append(size_t size, size_t *n, int added)
{
    if (added < 0 || (size_t)added >= size - *n)
        return false;
    *n += (size_t)added;
    return true;
}

bool ira_feed_format(const struct ira_feed_decode *d, const char *station, char *out, size_t size, size_t *length)
{
    size_t n = 0;
    if (!size ||
        !append(size, &n, snprintf(out, size, "{\"iridium\":{\"app\":{\"name\":\"thaumas-decoder\",\"ver\":\"0.1\"}")))
        return false;
    if (station && station[0]) {
        if (!append(size, &n, snprintf(out + n, size - n, ",\"station\":")) || !json_string(out, size, &n, station))
            return false;
    }
    int64_t sec = d->utc_ns / 1000000000, usec = d->utc_ns % 1000000000 / 1000;
    if (usec < 0) {
        --sec;
        usec += 1000000;
    }
    double radial = sqrt((double)d->x * d->x + (double)d->y * d->y);
    double lat = atan2(d->z, radial) * 180 / M_PI, lon = atan2(d->y, d->x) * 180 / M_PI;
    if (!append(size, &n,
                snprintf(out + n, size - n,
                         ",\"t\":{\"sec\":%lld,\"usec\":%lld},\"freq\":%lld,\"sig_level\":%.2f,\"ira\":{\"sat\":%u,"
                         "\"beam\":%u,\"position_type\":\"%s\",\"lat\":%.3f,\"lon\":%.3f,\"xyz_km\":[%d,%d,%d],"
                         "\"sb\":%u,\"corrected_bits\":%u",
                         (long long)sec, (long long)usec, llround(d->freq_hz), d->level_db, d->sat, d->beam,
                         d->satellite ? "satellite" : "footprint", lat, lon, 4 * d->x, 4 * d->y, 4 * d->z, d->sb,
                         d->corrected)))
        return false;
    if (d->freq_sigma_hz > 0 &&
        !append(size, &n, snprintf(out + n, size - n, ",\"freq_sigma_hz\":%.1f", d->freq_sigma_hz)))
        return false;
    if (!append(size, &n, snprintf(out + n, size - n, "}}}\n")))
        return false;
    *length = n;
    return true;
}

static void send_decode(void *context, const struct ira_feed_decode *decode)
{
    struct ira_feed *feed = context;
    if (!feeder_clock_synced(feed->sync_file[0] ? feed->sync_file : NULL)) {
        ++feed->gate.counts.no_time; /* never sent later with a stale clock */
        return;
    }
    char line[1024];
    size_t length = 0;
    if (!ira_feed_format(decode, feed->station, line, sizeof line, &length)) {
        ++feed->gate.counts.send_errors;
        return;
    }
    ssize_t sent = sendto(feed->fd, line, length, MSG_DONTWAIT | MSG_NOSIGNAL, (const struct sockaddr *)&feed->address,
                          sizeof feed->address);
    if (sent != (ssize_t)length) {
        ++feed->gate.counts.send_errors;
        if (!feed->warned) {
            fprintf(feed->log, "feed-ira: send to %s failed: %s (warning once)\n", feed->target,
                    sent < 0 ? strerror(errno) : "short send");
            feed->warned = true;
        }
        return;
    }
    ++feed->gate.counts.sent;
}

struct ira_feed *ira_feed_start(const struct ira_feed_config *config, FILE *log)
{
    struct feed_endpoint endpoint;
    if (!feeder_parse_endpoint(config->endpoint, true, &endpoint)) {
        fprintf(log, "feed-ira: %s is not udp:HOST:PORT\n", config->endpoint);
        return NULL;
    }
    struct in_addr address;
    if (!feeder_resolve_ipv4(endpoint.host, &address)) {
        fprintf(log, "feed-ira: cannot resolve %s\n", endpoint.host);
        return NULL;
    }
    struct ira_feed *feed = calloc(1, sizeof *feed);
    if (!feed)
        return NULL;
    feed->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (feed->fd < 0) {
        fprintf(log, "feed-ira: socket: %s\n", strerror(errno));
        free(feed);
        return NULL;
    }
    feed->address = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(endpoint.port), .sin_addr = address};
    snprintf(feed->target, sizeof feed->target, "%s:%u", endpoint.host, (unsigned)endpoint.port);
    if (config->station)
        snprintf(feed->station, sizeof feed->station, "%s", config->station);
    if (config->sync_file)
        snprintf(feed->sync_file, sizeof feed->sync_file, "%s", config->sync_file);
    feed->log = log;
    ira_gate_init(&feed->gate, config->interval_s, send_decode, feed);
    return feed;
}

void ira_feed_decode(struct ira_feed *feed, const struct ira_feed_decode *decode)
{
    ira_gate_decode(&feed->gate, decode);
}

void ira_feed_advance(struct ira_feed *feed, uint64_t sync_index, uint32_t epoch)
{
    ira_gate_advance(&feed->gate, sync_index, epoch);
}

void ira_feed_finish(struct ira_feed *feed)
{
    ira_gate_finish(&feed->gate);
}

struct ira_feed_counts ira_feed_counts(const struct ira_feed *feed)
{
    return feed->gate.counts;
}

void ira_feed_free(struct ira_feed *feed)
{
    if (!feed)
        return;
    close(feed->fd);
    free(feed);
}
