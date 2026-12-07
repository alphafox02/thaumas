/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _GNU_SOURCE

#include "feeder.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum {
    DEFAULT_QUEUE = 1000,
    RECONNECT_SECONDS = 10,
    SERVICE_MS = 1000, /* feeder thread tick while idle: TCP connect and peer-close checks */
    CONNECT_TIMEOUT_MS = 3000,
    SEND_TIMEOUT_S = 2,
    DNS_TIMEOUT_MS = 2000
};
static const time_t VALID_CLOCK_FROM = 1735689600; /* 2025-01-01T00:00:00Z */

enum message_kind { MESSAGE_BLOCK, MESSAGE_APPLICATION };

struct message {
    enum message_kind kind;
    struct feed_block block; /* block.text points at text */
    char *text;              /* block text, or the application acars object */
    double freq_hz, level_db;
};

struct endpoint {
    struct feed_endpoint config;
    int fd;
    struct sockaddr_in address;
    bool resolved, connected_once, warned;
    /* __atomic: TCP socket open (status files). Stored with release after the counters that go with
     * the change (reconnects, errors), and read first with acquire by feeder_snapshot, so a snapshot
     * that sees the new state also sees those counts. */
    bool connected;
    /* TCP, feeder thread only: last connect attempt (monotonic seconds, 0 = none yet); while down
     * (after a failed first connect or a lost connection): since when, the attempts, the drop count
     * when it went down and the first reason, for one log line each way. */
    uint64_t last_attempt;
    unsigned retry_seconds; /* RECONNECT_SECONDS unless the config sets it (tests) */
    bool down, lost;        /* lost: the outage began with a lost connection, not a failed connect */
    uint64_t down_since, dropped_at_down;
    unsigned down_attempts;
    uint64_t connect_failures;
    FILE *log;              /* the feeder's log stream */
    char down_reason[96];   /* why it went down: the loss, or the first failed connect */
    char first_failure[96]; /* after a loss: the first failed reconnect, or "" */
    /* __atomic (COUNT): written by the feeder thread and, for dropped, by producers under the mutex;
     * read by the status thread through feeder_snapshot */
    uint64_t sent, errors, reconnects, dropped, held_no_time;
};

#define COUNT(counter) __atomic_fetch_add(&(counter), 1, __ATOMIC_RELAXED)
#define LOAD(counter)  __atomic_load_n(&(counter), __ATOMIC_RELAXED)

static const char *const kinds[] = {"tcp", "udp", "json-udp"};

struct feeder {
    struct feeder_config config;
    struct endpoint endpoints[FEED_MAX_ENDPOINTS];
    struct message *queue;
    unsigned capacity, head, count;
    uint64_t queue_dropped, queued;       /* __atomic (COUNT) */
    bool wants_blocks, wants_application; /* set at start: some endpoint takes that kind */
    pthread_t thread;
    pthread_mutex_t mutex;
    pthread_cond_t ready; /* CLOCK_MONOTONIC */
    bool stopping, started, has_tcp;
    char station[64];
    char sync_file[256];
};

/* --- JSON ------------------------------------------------------------------------------------ */

struct buffer {
    char *data;
    size_t length, capacity;
    bool failed; /* sticky: a piece could not be added, so the message is incomplete and is not sent */
};

static void put(struct buffer *b, const char *text, size_t length)
{
    if (b->failed)
        return;
    if (b->length + length + 1 > b->capacity) {
        size_t capacity = b->capacity ? b->capacity : 512;
        while (capacity < b->length + length + 1)
            capacity *= 2;
        char *grown = realloc(b->data, capacity);
        if (!grown) {
            b->failed = true;
            return;
        }
        b->data = grown;
        b->capacity = capacity;
    }
    memcpy(b->data + b->length, text, length);
    b->length += length;
    b->data[b->length] = '\0';
}

static void puts_b(struct buffer *b, const char *text)
{
    put(b, text, strlen(text));
}

static void printf_b(struct buffer *b, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void printf_b(struct buffer *b, const char *format, ...)
{
    char text[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof text)
        b->failed = true;
    else
        put(b, text, (size_t)n);
}

/* JSON string: quotes, backslash and control characters escaped (as \uXXXX, DEL included). */
static void json_string(struct buffer *b, const char *text, size_t length)
{
    put(b, "\"", 1);
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == '"' || c == '\\') {
            char escaped[2] = {'\\', (char)c};
            put(b, escaped, 2);
        } else if (c < 0x20 || c >= 0x7f) {
            char escaped[8];
            snprintf(escaped, sizeof escaped, "\\u%04x", c);
            put(b, escaped, 6);
        } else {
            put(b, (const char *)&c, 1);
        }
    }
    put(b, "\"", 1);
}

/* freq in both formats is whole Hz, as the reference tools emit it: typed consumers expect an integer. */
static long long freq_json(double freq_hz)
{
    return llround(freq_hz);
}

static void format_toolkit(const struct feeder *feeder, const struct message *m, struct buffer *b, time_t now)
{
    const struct feed_block *k = &m->block;
    struct tm utc;
    gmtime_r(&now, &utc);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
    puts_b(b, "{\"app\":{\"name\":\"iridium-toolkit\",\"version\":\"thaumas-decoder\"},"
              "\"source\":{\"transport\":\"iridium\",\"protocol\":\"acars\"");
    if (feeder->station[0]) {
        puts_b(b, ",\"station_id\":");
        json_string(b, feeder->station, strlen(feeder->station));
    }
    printf_b(b, "},\"acars\":{\"timestamp\":\"%s\",\"errors\":0,\"link_direction\":\"%s\",\"block_end\":%s,\"mode\":",
             stamp, k->uplink ? "uplink" : "downlink", k->block_end ? "true" : "false");
    json_string(b, &k->mode, 1);
    puts_b(b, ",\"tail\":");
    json_string(b, k->tail, strlen(k->tail));
    /* The acknowledgement label is '_' + DEL on the wire; aggregators and the reference feeds name it
     * "_d" (as libacars and our events do), and airframes.io shows the raw form as "_". */
    char label[sizeof k->label];
    snprintf(label, sizeof label, "%s", k->label);
    for (char *c = label; *c; ++c)
        if (*c == 0x7f)
            *c = 'd';
    puts_b(b, ",\"label\":");
    json_string(b, label, strlen(label));
    puts_b(b, ",\"block_id\":");
    json_string(b, &k->block_id, 1);
    puts_b(b, ",\"ack\":");
    json_string(b, &k->ack, 1);
    if (k->flight[0]) {
        puts_b(b, ",\"flight\":");
        json_string(b, k->flight, strlen(k->flight));
    }
    if (k->message_number[0]) {
        puts_b(b, ",\"message_number\":");
        json_string(b, k->message_number, strlen(k->message_number));
    }
    puts_b(b, ",\"text\":");
    json_string(b, k->text ? k->text : "", k->text_length);
    printf_b(b, "},\"freq\":%lld,\"level\":%.2f,\"header\":\"%s\"}", freq_json(k->freq_hz), k->level_db, k->header_hex);
}

static void format_application(const struct feeder *feeder, const struct message *m, struct buffer *b)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    puts_b(b, "{\"iridium\":{\"app\":{\"name\":\"thaumas-decoder\",\"ver\":\"0.1\"}");
    if (feeder->station[0]) {
        puts_b(b, ",\"station\":");
        json_string(b, feeder->station, strlen(feeder->station));
    }
    printf_b(b, ",\"t\":{\"sec\":%lld,\"usec\":%ld},\"freq\":%lld,\"sig_level\":%.2f,", (long long)now.tv_sec,
             (long)now.tv_usec, freq_json(m->freq_hz), m->level_db);
    /* m->text is {"acars":{...}}: splice its members into this object. */
    const char *open = strchr(m->text, '{'), *close = strrchr(m->text, '}');
    if (open && close && close > open)
        put(b, open + 1, (size_t)(close - open - 1));
    puts_b(b, "}}");
}

/* --- Network --------------------------------------------------------------------------------- */

static int wait_fd(int fd, short events, int timeout_ms)
{
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        int n = poll(&p, 1, timeout_ms);
        if (n < 0 && errno == EINTR)
            continue;
        return n;
    }
}

/* Minimal IPv4 resolver (the static build cannot use getaddrinfo): an A query to the first
 * nameserver in /etc/resolv.conf. */
bool feeder_resolve_ipv4(const char *host, struct in_addr *out)
{
    if (inet_pton(AF_INET, host, out) == 1)
        return true;
    FILE *conf = fopen("/etc/resolv.conf", "r");
    char line[256], server[64] = "";
    while (conf && fgets(line, sizeof line, conf))
        if (sscanf(line, " nameserver %63s", server) == 1)
            break;
    if (conf)
        fclose(conf);
    struct sockaddr_in ns = {.sin_family = AF_INET, .sin_port = htons(53)};
    if (!server[0] || inet_pton(AF_INET, server, &ns.sin_addr) != 1)
        return false;
    uint8_t query[512];
    size_t n = 0;
    uint16_t id = (uint16_t)(getpid() ^ time(NULL));
    const uint8_t head[] = {(uint8_t)(id >> 8), (uint8_t)id, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0};
    memcpy(query, head, sizeof head);
    n = sizeof head;
    for (const char *label = host; *label;) {
        const char *dot = strchr(label, '.');
        size_t length = dot ? (size_t)(dot - label) : strlen(label);
        if (!length || length > 63 || n + length + 6 > sizeof query)
            return false;
        query[n++] = (uint8_t)length;
        /* NOLINTNEXTLINE(bugprone-not-null-terminated-result): DNS label bytes, length-prefixed */
        memcpy(query + n, label, length);
        n += length;
        label += length + (dot ? 1 : 0);
    }
    const uint8_t tail[] = {0, 0, 1, 0, 1};
    memcpy(query + n, tail, sizeof tail);
    n += sizeof tail;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    bool ok = false;
    uint8_t reply[1024];
    if (sendto(fd, query, n, 0, (struct sockaddr *)&ns, sizeof ns) == (ssize_t)n &&
        wait_fd(fd, POLLIN, DNS_TIMEOUT_MS) > 0) {
        ssize_t got = recv(fd, reply, sizeof reply, 0);
        if (got > 12 && reply[0] == query[0] && reply[1] == query[1] && (reply[3] & 0x0f) == 0) {
            size_t at = n; /* answers follow the echoed question */
            unsigned answers = (unsigned)reply[6] << 8 | reply[7];
            for (unsigned a = 0; a < answers && at + 12 <= (size_t)got; ++a) {
                if ((reply[at] & 0xc0) == 0xc0) {
                    at += 2;
                } else {
                    while (at < (size_t)got && reply[at])
                        at += reply[at] + 1;
                    ++at;
                }
                if (at + 10 > (size_t)got)
                    break;
                unsigned type = (unsigned)reply[at] << 8 | reply[at + 1];
                unsigned length = (unsigned)reply[at + 8] << 8 | reply[at + 9];
                at += 10;
                if (type == 1 && length == 4 && at + 4 <= (size_t)got) {
                    memcpy(out, reply + at, 4);
                    ok = true;
                    break;
                }
                at += length;
            }
        }
    }
    close(fd);
    return ok;
}

static bool resolve(struct endpoint *e)
{
    struct in_addr address;
    if (!feeder_resolve_ipv4(e->config.host, &address))
        return false;
    e->address = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(e->config.port), .sin_addr = address};
    e->resolved = true;
    return true;
}

static void tcp_close(struct endpoint *e)
{
    if (e->fd >= 0)
        close(e->fd);
    e->fd = -1;
    __atomic_store_n(&e->connected, false, __ATOMIC_RELEASE);
}

static uint64_t monotonic_seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec;
}

/* One line when an endpoint goes down (the first failed connect, or a lost connection) and one when
 * it connects again; nothing per attempt or per dropped block. */
static void tcp_down(struct endpoint *e, const char *what, const char *reason)
{
    if (e->down)
        return;
    e->down = true;
    e->down_since = monotonic_seconds();
    e->dropped_at_down = LOAD(e->dropped);
    e->down_attempts = 0;
    e->first_failure[0] = '\0';
    snprintf(e->down_reason, sizeof e->down_reason, "%s", reason);
    fprintf(e->log, "feed: tcp:%s:%u %s (%s); retrying every %u s, blocks are dropped until connected\n",
            e->config.host, (unsigned)e->config.port, what, reason, e->retry_seconds);
}

static void tcp_lost(struct endpoint *e, const char *reason)
{
    COUNT(e->errors);
    tcp_close(e);
    if (!e->down)
        e->lost = true;
    tcp_down(e, "connection lost", reason);
}

static void tcp_connect_failed(struct endpoint *e, const char *reason)
{
    ++e->connect_failures;
    if (!e->down)
        e->lost = false;
    tcp_down(e, e->connected_once ? "reconnect failed" : "connect failed", reason);
    if (e->lost && !e->first_failure[0]) /* a loss logged its own reason; keep the attempt's too */
        snprintf(e->first_failure, sizeof e->first_failure, "%s", reason);
    ++e->down_attempts;
}

bool feeder_tune_tcp_socket(int fd)
{
    int one = 1, idle = FEED_KEEPALIVE_IDLE_S, interval = FEED_KEEPALIVE_INTERVAL_S, count = FEED_KEEPALIVE_COUNT;
    unsigned user_timeout = FEED_TCP_USER_TIMEOUT_MS;
    struct timeval timeout = {.tv_sec = SEND_TIMEOUT_S};
    bool ok = setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) == 0;
    ok &= setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0;
    ok &= setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &user_timeout, sizeof user_timeout) == 0;
    ok &= setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one) == 0;
    ok &= setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle) == 0;
    ok &= setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof interval) == 0;
    ok &= setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof count) == 0;
    return ok;
}

/* The line when an endpoint is back. After a failed connect, "first:" is that connect's reason;
 * after a lost connection, the loss is named first and "first:" is the first failed reconnect's. */
static void log_reconnected(const struct endpoint *e)
{
    char attempts[128];
    const char *plural = e->down_attempts == 1 ? "" : "s";
    if (e->lost && !e->down_attempts)
        snprintf(attempts, sizeof attempts, "0 failed attempts");
    else
        snprintf(attempts, sizeof attempts, "%u failed attempt%s, first: %s", e->down_attempts, plural,
                 e->lost ? e->first_failure : e->down_reason);
    fprintf(e->log,
            "feed: tcp:%s:%u connected after %" PRIu64 " s down (%s%s%s%s; %" PRIu64 " blocks dropped meanwhile)\n",
            e->config.host, (unsigned)e->config.port, monotonic_seconds() - e->down_since, e->lost ? "lost: " : "",
            e->lost ? e->down_reason : "", e->lost ? "; " : "", attempts, LOAD(e->dropped) - e->dropped_at_down);
}

/* At most one attempt per RECONNECT_SECONDS (monotonic), with a 3 s connect timeout; then
 * feeder_tune_tcp_socket. Called for each block and by the feeder thread's idle tick. */
static void tcp_connect(struct endpoint *e)
{
    uint64_t now = monotonic_seconds() + 1; /* + 1: 0 means no attempt yet */
    if (e->fd >= 0 || (e->last_attempt && now - e->last_attempt < e->retry_seconds))
        return;
    e->last_attempt = now;
    if (!resolve(e)) {
        tcp_connect_failed(e, "name lookup failed");
        return;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        tcp_connect_failed(e, "no socket");
        return;
    }
    int r = connect(fd, (struct sockaddr *)&e->address, sizeof e->address);
    int error = r < 0 ? errno : 0;
    if (r < 0 && errno == EINPROGRESS) {
        int ready = wait_fd(fd, POLLOUT, CONNECT_TIMEOUT_MS);
        socklen_t size = sizeof error;
        if (ready <= 0)
            error = ETIMEDOUT;
        else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0)
            error = errno;
        r = error ? -1 : 0;
    }
    if (r < 0) {
        char reason[80];
        snprintf(reason, sizeof reason, "connect: %s", strerror(error));
        close(fd);
        tcp_connect_failed(e, reason);
        return;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    feeder_tune_tcp_socket(fd); /* best effort: a missing option only weakens dead-peer detection */
    e->fd = fd;
    if (e->connected_once)
        COUNT(e->reconnects);
    __atomic_store_n(&e->connected, true, __ATOMIC_RELEASE);
    if (e->down)
        log_reconnected(e);
    else if (!e->connected_once)
        fprintf(e->log, "feed: tcp:%s:%u connected\n", e->config.host, (unsigned)e->config.port);
    e->down = false;
    e->connected_once = true;
}

/* Aggregators never send to us, so a readable socket means the peer closed (FIN) or reset it.
 * Without this check the first line after a peer close is accepted by the kernel and lost
 * (counted as sent, never received). Data the peer sent is discarded, at
 * most 32 KiB a call, so a peer that keeps sending cannot hold the feeder here. */
static bool tcp_peer_closed(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN | POLLRDHUP};
    if (poll(&p, 1, 0) <= 0)
        return false;
    if (p.revents & (POLLERR | POLLHUP | POLLRDHUP | POLLNVAL))
        return true;
    char scratch[512];
    for (unsigned reads = 0; reads < 64; ++reads) {
        ssize_t n = recv(fd, scratch, sizeof scratch, MSG_DONTWAIT);
        if (n > 0)
            continue;
        return n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
    }
    return false;
}

static void send_tcp(struct endpoint *e, const struct buffer *line)
{
    if (e->fd >= 0 && tcp_peer_closed(e->fd))
        tcp_lost(e, "closed by the peer");
    tcp_connect(e);
    if (e->fd < 0) {
        COUNT(e->dropped);
        return;
    }
    size_t done = 0;
    while (done < line->length) {
        ssize_t n = send(e->fd, line->data + done, line->length - done, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            char reason[80];
            snprintf(reason, sizeof reason, "send: %s", n < 0 ? strerror(errno) : "nothing sent");
            COUNT(e->dropped);
            tcp_lost(e, reason);
            return;
        }
        done += (size_t)n;
    }
    COUNT(e->sent);
}

static void send_udp(struct endpoint *e, const struct buffer *datagram)
{
    if (e->fd < 0) {
        e->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (e->fd < 0) {
            COUNT(e->errors);
            COUNT(e->dropped);
            return;
        }
    }
    if (!e->resolved && !resolve(e)) {
        COUNT(e->dropped);
        return;
    }
    if (sendto(e->fd, datagram->data, datagram->length, MSG_DONTWAIT, (struct sockaddr *)&e->address,
               sizeof e->address) != (ssize_t)datagram->length) {
        COUNT(e->errors);
        COUNT(e->dropped);
        if (!e->warned) {
            fprintf(stderr, "feed: UDP send to %s:%u failed: %s (warning once)\n", e->config.host,
                    (unsigned)e->config.port, strerror(errno));
            e->warned = true;
        }
        return;
    }
    COUNT(e->sent);
}

/* --- Thread ---------------------------------------------------------------------------------- */

static bool clock_valid(const struct feeder *feeder, time_t now)
{
    return now >= VALID_CLOCK_FROM && (!feeder->sync_file[0] || access(feeder->sync_file, F_OK) == 0);
}

bool feeder_clock_synced(const char *sync_file)
{
    return time(NULL) >= VALID_CLOCK_FROM && (!sync_file || access(sync_file, F_OK) == 0);
}

static void free_message(struct message *m)
{
    free(m->text);
    m->text = NULL;
}

/* Each endpoint that takes M's kind counts it as dropped. */
static void drop_message(struct feeder *feeder, const struct message *m)
{
    for (unsigned i = 0; i < feeder->config.count; ++i) {
        struct endpoint *e = &feeder->endpoints[i];
        if ((m->kind == MESSAGE_BLOCK) == (e->config.kind != FEED_APPLICATION_UDP))
            COUNT(e->dropped);
    }
}

static void deliver(struct feeder *feeder, struct message *m)
{
    time_t now = time(NULL);
    bool valid = clock_valid(feeder, now);
    struct buffer line = {0};
    for (unsigned i = 0; i < feeder->config.count; ++i) {
        struct endpoint *e = &feeder->endpoints[i];
        bool wants =
            m->kind == MESSAGE_BLOCK ? e->config.kind != FEED_APPLICATION_UDP : e->config.kind == FEED_APPLICATION_UDP;
        if (!wants)
            continue;
        if (!valid) {
            COUNT(e->held_no_time); /* discarded, never sent later with a stale timestamp */
            continue;
        }
        line.length = 0;
        line.failed = false;
        if (m->kind == MESSAGE_BLOCK)
            format_toolkit(feeder, m, &line, now);
        else
            format_application(feeder, m, &line);
        if (e->config.kind == FEED_TOOLKIT_TCP)
            put(&line, "\n", 1);
        if (!line.data || line.failed) {
            COUNT(e->dropped);
            continue;
        }
        if (e->config.kind == FEED_TOOLKIT_TCP) {
            send_tcp(e, &line);
        } else {
            send_udp(e, &line);
        }
    }
    free(line.data);
}

static uint64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

/* Idle tick (feeder thread, mutex not held): TCP endpoints connect without waiting for a block,
 * and a connection the peer closed is noticed and replaced before the next block needs it. */
static void service_tcp(struct feeder *feeder)
{
    for (unsigned i = 0; i < feeder->config.count; ++i) {
        struct endpoint *e = &feeder->endpoints[i];
        if (e->config.kind != FEED_TOOLKIT_TCP)
            continue;
        if (e->fd >= 0 && tcp_peer_closed(e->fd))
            tcp_lost(e, "closed by the peer");
        tcp_connect(e);
    }
}

static void *run(void *data)
{
    struct feeder *feeder = data;
    /* Below decoder priority; pinned by feeder_start. */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    uint64_t deadline = 0;     /* set when the stop request is first seen */
    uint64_t next_service = 0; /* monotonic ms: the first tick is at once (connect at start) */
    pthread_mutex_lock(&feeder->mutex);
    for (;;) {
        while (!feeder->count && !feeder->stopping) {
            if (!feeder->has_tcp) {
                pthread_cond_wait(&feeder->ready, &feeder->mutex);
                continue;
            }
            uint64_t now = monotonic_ms();
            if (now >= next_service) {
                pthread_mutex_unlock(&feeder->mutex);
                service_tcp(feeder);
                pthread_mutex_lock(&feeder->mutex);
                next_service = monotonic_ms() + SERVICE_MS;
                continue;
            }
            struct timespec until = {.tv_sec = (time_t)(next_service / 1000),
                                     .tv_nsec = (long)(next_service % 1000) * 1000000};
            pthread_cond_timedwait(&feeder->ready, &feeder->mutex, &until);
        }
        if (!feeder->count)
            break;
        bool stopping = feeder->stopping;
        struct message m = feeder->queue[feeder->head];
        feeder->queue[feeder->head].text = NULL;
        feeder->head = (feeder->head + 1) % feeder->capacity;
        --feeder->count;
        pthread_mutex_unlock(&feeder->mutex);
        if (stopping && !deadline)
            deadline = monotonic_ms() + FEED_STOP_DRAIN_MS;
        m.block.text = m.kind == MESSAGE_BLOCK ? m.text : NULL;
        if (stopping && monotonic_ms() >= deadline)
            drop_message(feeder, &m);
        else
            deliver(feeder, &m);
        free_message(&m);
        pthread_mutex_lock(&feeder->mutex);
    }
    pthread_mutex_unlock(&feeder->mutex);
    return NULL;
}

static void enqueue(struct feeder *feeder, struct message *m)
{
    pthread_mutex_lock(&feeder->mutex);
    if (feeder->count == feeder->capacity) {
        /* Drop the oldest; the endpoints that wanted it count it as dropped. */
        struct message *old = &feeder->queue[feeder->head];
        drop_message(feeder, old);
        free_message(old);
        feeder->head = (feeder->head + 1) % feeder->capacity;
        --feeder->count;
        COUNT(feeder->queue_dropped);
    }
    feeder->queue[(feeder->head + feeder->count) % feeder->capacity] = *m;
    ++feeder->count;
    COUNT(feeder->queued);
    pthread_cond_signal(&feeder->ready);
    pthread_mutex_unlock(&feeder->mutex);
}

struct feeder *feeder_start(const struct feeder_config *config)
{
    struct feeder *feeder = calloc(1, sizeof *feeder);
    if (!feeder)
        return NULL;
    feeder->config = *config;
    feeder->capacity = config->queue ? config->queue : DEFAULT_QUEUE;
    feeder->queue = calloc(feeder->capacity, sizeof *feeder->queue);
    if (!feeder->queue) {
        free(feeder);
        return NULL;
    }
    if (config->station)
        snprintf(feeder->station, sizeof feeder->station, "%s", config->station);
    if (config->sync_file)
        snprintf(feeder->sync_file, sizeof feeder->sync_file, "%s", config->sync_file);
    feeder->config.station = NULL;
    feeder->config.sync_file = NULL;
    for (unsigned i = 0; i < config->count; ++i) {
        feeder->endpoints[i] =
            (struct endpoint){.config = config->endpoints[i],
                              .fd = -1,
                              .retry_seconds = config->retry_seconds ? config->retry_seconds : RECONNECT_SECONDS,
                              .log = config->log ? config->log : stderr};
        if (config->endpoints[i].kind == FEED_APPLICATION_UDP)
            feeder->wants_application = true;
        else
            feeder->wants_blocks = true;
        feeder->has_tcp |= config->endpoints[i].kind == FEED_TOOLKIT_TCP;
    }
    pthread_mutex_init(&feeder->mutex, NULL);
    pthread_condattr_t attributes;
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&feeder->ready, &attributes);
    pthread_condattr_destroy(&attributes);
    if (pthread_create(&feeder->thread, NULL, run, feeder) != 0) {
        free(feeder->queue);
        free(feeder);
        return NULL;
    }
    feeder->started = true;
    if (feeder->sync_file[0]) {
        /* The marker holds "<unix_time> <offset_s> <server:port> <source>"; report it, don't age it. */
        char line[256] = "";
        FILE *marker = fopen(feeder->sync_file, "r");
        if (marker && fgets(line, sizeof line, marker)) {
            char *line_end = strpbrk(line, "\r\n");
            if (line_end)
                *line_end = '\0';
        }
        if (marker)
            fclose(marker);
        if (marker)
            fprintf(stderr, "feed: time marker %s: %s\n", feeder->sync_file, line);
        else
            fprintf(stderr, "feed: no time marker at %s: discarding feed messages until a clock sync writes it\n",
                    feeder->sync_file);
    }
    if (config->cpu >= 0) {
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET((size_t)config->cpu, &set);
        pthread_setaffinity_np(feeder->thread, sizeof set, &set);
    }
    return feeder;
}

static char *copy(const char *text, size_t length)
{
    char *out = malloc(length + 1);
    if (out) {
        memcpy(out, text, length);
        out[length] = '\0';
    }
    return out;
}

/* A kind no endpoint takes is not queued: it would only take queue room from the kinds that are sent. */
void feeder_block(struct feeder *feeder, const struct feed_block *block)
{
    if (!feeder || !feeder->wants_blocks)
        return;
    struct message m = {.kind = MESSAGE_BLOCK, .block = *block};
    m.text = copy(block->text ? block->text : "", block->text ? block->text_length : 0);
    if (!m.text)
        return;
    m.block.text = NULL;
    enqueue(feeder, &m);
}

void feeder_application(struct feeder *feeder, const char *acars_object, double freq_hz, double level_db)
{
    if (!feeder || !feeder->wants_application)
        return;
    struct message m = {.kind = MESSAGE_APPLICATION, .freq_hz = freq_hz, .level_db = level_db};
    m.text = copy(acars_object, strlen(acars_object));
    if (m.text)
        enqueue(feeder, &m);
}

void feeder_stop(struct feeder *feeder, const char *command, FILE *summary)
{
    if (!feeder)
        return;
    pthread_mutex_lock(&feeder->mutex);
    feeder->stopping = true;
    pthread_cond_signal(&feeder->ready);
    pthread_mutex_unlock(&feeder->mutex);
    if (feeder->started)
        pthread_join(feeder->thread, NULL);
    fprintf(summary, "%s: feed_queued=%" PRIu64 " feed_queue_dropped=%" PRIu64 "\n", command, feeder->queued,
            feeder->queue_dropped);
    for (unsigned i = 0; i < feeder->config.count; ++i) {
        struct endpoint *e = &feeder->endpoints[i];
        fprintf(summary,
                "%s: feed_endpoint=%u kind=%s target=%s:%u feed_sent=%" PRIu64 " feed_send_errors=%" PRIu64
                " feed_reconnects=%" PRIu64 " feed_dropped=%" PRIu64 " feed_held_no_time=%" PRIu64
                " feed_connect_failures=%" PRIu64 "\n",
                command, i, kinds[e->config.kind], e->config.host, (unsigned)e->config.port, e->sent, e->errors,
                e->reconnects, e->dropped, e->held_no_time, e->connect_failures);
        if (e->fd >= 0)
            close(e->fd);
        e->fd = -1;
        __atomic_store_n(&e->connected, false, __ATOMIC_RELEASE);
    }
}

void feeder_free(struct feeder *feeder)
{
    if (!feeder)
        return;
    for (unsigned i = 0; i < feeder->count; ++i)
        free_message(&feeder->queue[(feeder->head + i) % feeder->capacity]);
    free(feeder->queue);
    pthread_cond_destroy(&feeder->ready);
    pthread_mutex_destroy(&feeder->mutex);
    free(feeder);
}

unsigned feeder_snapshot(const struct feeder *feeder, struct feed_stats *out, unsigned max, uint64_t *queue_dropped)
{
    if (queue_dropped)
        *queue_dropped = feeder ? LOAD(feeder->queue_dropped) : 0;
    if (!feeder)
        return 0;
    unsigned count = feeder->config.count < max ? feeder->config.count : max;
    for (unsigned i = 0; i < count; ++i) {
        const struct endpoint *e = &feeder->endpoints[i];
        struct feed_stats *s = &out[i];
        s->kind = kinds[e->config.kind];
        snprintf(s->target, sizeof s->target, "%s:%u", e->config.host, (unsigned)e->config.port);
        for (char *c = s->target; *c; ++c)
            if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20 || (unsigned char)*c >= 0x7f)
                *c = '?';
        /* connected first (acquire): the counters below are at least as new as that state */
        s->connected = e->config.kind == FEED_TOOLKIT_TCP ? __atomic_load_n(&e->connected, __ATOMIC_ACQUIRE) : -1;
        s->sent = LOAD(e->sent);
        s->dropped = LOAD(e->dropped);
        s->held_no_time = LOAD(e->held_no_time);
        s->reconnects = LOAD(e->reconnects);
        s->errors = LOAD(e->errors);
    }
    return count;
}

bool feeder_parse_endpoint(const char *text, bool application, struct feed_endpoint *endpoint)
{
    bool tcp = strncmp(text, "tcp:", 4) == 0, udp = strncmp(text, "udp:", 4) == 0;
    if ((!tcp && !udp) || (application && tcp))
        return false;
    const char *host = text + 4, *colon = strrchr(host, ':');
    if (!colon || colon == host || (size_t)(colon - host) >= sizeof endpoint->host)
        return false;
    char *end = NULL;
    unsigned long port = strtoul(colon + 1, &end, 10);
    if (!*(colon + 1) || *end || !port || port > 65535)
        return false;
    *endpoint = (struct feed_endpoint){.kind = application ? FEED_APPLICATION_UDP
                                               : tcp       ? FEED_TOOLKIT_TCP
                                                           : FEED_TOOLKIT_UDP,
                                       .port = (uint16_t)port};
    memcpy(endpoint->host, host, (size_t)(colon - host));
    endpoint->host[colon - host] = '\0';
    return true;
}
