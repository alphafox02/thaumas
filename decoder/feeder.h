/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef FEEDER_H
#define FEEDER_H

/* Feeder: sends validated ACARS to aggregators from its own
 * thread through a bounded drop-oldest queue, so the reader and decode worker never wait on the
 * network. Toolkit-format JSON (one validated block per message) goes to "feed" endpoints over TCP
 * (one object per line, e.g. airframes.io) or UDP (one object per datagram, e.g. acarshub);
 * application-format JSON (one event, the libacars tree) goes to --feed-json UDP endpoints. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

enum feed_kind { FEED_TOOLKIT_TCP, FEED_TOOLKIT_UDP, FEED_APPLICATION_UDP };
enum { FEED_MAX_ENDPOINTS = 4 };

struct feed_endpoint {
    enum feed_kind kind;
    char host[256];
    uint16_t port;
};

struct feeder_config {
    struct feed_endpoint endpoints[FEED_MAX_ENDPOINTS];
    unsigned count;
    const char *station;    /* NULL: no station_id */
    const char *sync_file;  /* if set, it must exist for the clock to count as synced */
    unsigned queue;         /* messages; 0 = 1000 */
    int cpu;                /* pin the feeder thread; -1 = no pinning */
    FILE *log;              /* TCP connect and connection-loss lines; NULL = stderr */
    unsigned retry_seconds; /* TCP reconnect interval; 0 = 10 s (tests set less) */
};

/* One validated ACARS block as received (toolkit format). Strings are NUL-terminated copies. */
struct feed_block {
    bool uplink;    /* carried in an Iridium uplink frame (air-to-ground ACARS) */
    bool block_end; /* false for ETB ("more") */
    char mode, block_id, ack;
    char tail[8]; /* leading dots stripped */
    char label[3];
    char flight[8], message_number[8]; /* empty if absent */
    const char *text;                  /* parity stripped */
    size_t text_length;
    double freq_hz;
    double level_db;
    char header_hex[17]; /* the optional 8-byte Iridium prefix, or "" */
};

struct feeder;

struct feeder *feeder_start(const struct feeder_config *config);
/* Producers (decode thread). Never block on the network; may drop the oldest queued message. */
void feeder_block(struct feeder *feeder, const struct feed_block *block);
/* acars_object: the libacars JSON object string {"acars":{...}} of one validated event. */
void feeder_application(struct feeder *feeder, const char *acars_object, double freq_hz, double level_db);
/* Drain the queue for at most FEED_STOP_DRAIN_MS (messages still queued after that are dropped), stop
 * the thread, close the sockets and print per-endpoint counters (prefix "COMMAND: feed_..."). The
 * message under way when the deadline passes can add one connection attempt (2 s DNS, 3 s connect;
 * attempts are at most one per 10 s) and its 2 s send timeout. Every message an
 * endpoint takes is exactly one of sent, dropped (not delivered: no connection, send or format
 * failure, or the stop deadline) or held_no_time; send_errors and reconnects count connection
 * events. The counters stay readable (feeder_snapshot) until feeder_free. */
enum { FEED_STOP_DRAIN_MS = 3000 };
void feeder_stop(struct feeder *feeder, const char *command, FILE *summary);
void feeder_free(struct feeder *feeder);

/* Per-endpoint counters for the status files: a consistent-enough copy (each counter read atomically),
 * safe from any thread between feeder_start and feeder_free. */
struct feed_stats {
    const char *kind; /* "tcp", "udp" or "json-udp" */
    char target[80];  /* "host:port", truncated; '"', '\\' and control characters replaced by '?' */
    uint64_t sent, dropped, held_no_time, reconnects, errors;
    int connected; /* TCP: 1 while a connection is open, else 0; UDP: -1 (connectionless). Read first:
                    * reconnects and errors include the change that set it. */
};
/* Fills up to max entries and returns how many; *queue_dropped (if not NULL) gets feed_queue_dropped. */
unsigned feeder_snapshot(const struct feeder *feeder, struct feed_stats *out, unsigned max, uint64_t *queue_dropped);

/* Feed TCP sockets: TCP_NODELAY, a 2 s send timeout, and dead-peer detection. TCP_USER_TIMEOUT closes
 * the connection once written data has gone unacknowledged for 30 s, which bounds what a silently
 * dead peer can swallow. Keepalive (60 s idle, then probes every 10 s, 3 probes) finds a dead peer on
 * an idle connection before the next lines are written into it. Returns false if any option failed. */
enum {
    FEED_TCP_USER_TIMEOUT_MS = 30000,
    FEED_KEEPALIVE_IDLE_S = 60,
    FEED_KEEPALIVE_INTERVAL_S = 10,
    FEED_KEEPALIVE_COUNT = 3
};
bool feeder_tune_tcp_socket(int fd);

/* The feeds' time gate: the system clock is past 2025 and SYNC_FILE (if not NULL) exists. */
bool feeder_clock_synced(const char *sync_file);
/* HOST as a dotted quad, or an A record from the first nameserver in /etc/resolv.conf (2 s timeout). */
struct in_addr;
bool feeder_resolve_ipv4(const char *host, struct in_addr *out);

/* Parse "tcp:HOST:PORT", "udp:HOST:PORT" (toolkit) or, with application = true, "udp:HOST:PORT". */
bool feeder_parse_endpoint(const char *text, bool application, struct feed_endpoint *endpoint);

#endif
