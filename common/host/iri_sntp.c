// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
/* iri_sntp: minimal SNTP client (RFC 4330) for the PlutoSky, which has no NTP daemon.
 *   iri_sntp [-n] [-t timeout_ms] [-r retries] [-s samples] [-m marker] [-k pps_file] host[:port]
 * After a successful clock set it writes the marker file (default /tmp/iri_time_synced):
 * one line "<unix time> <offset s> <server> sntp", replaced atomically.  A feeder may send
 * only while that file exists (the board has no RTC; the clock starts at 1970).
 * host should be an IPv4 address: the static build cannot use NSS for name lookup.
 * Takes up to `samples` good replies (mode 4, stratum 1..15, server synchronised, matching originate
 * timestamp, non-zero receive and transmit times; `retries` extra tries for lost or bad ones), keeps
 * the one with the shortest round trip, computes offset = ((t2-t1)+(t3-t4))/2 and sets the clock with
 * settimeofday (unless -n), refusing a time before 2026 or past what time_t holds.  The round trip is
 * timed with the monotonic clock.  Exit 0 on success.  Prints offset and round-trip delay.
 * -k: while pps_file was written in the last 5 s, the clock is being steered to a GPS PPS, which is
 * more accurate than SNTP: the clock is then set only if it is 0.4 s or more from the server's time. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <poll.h>
#include <time.h>
#include <errno.h>

#define NTP_UNIX_DELTA 2208988800LL
#define EARLIEST_UNIX  1767225600.0 /* 2026-01-01: a server that says earlier is wrong */

static const char usage[] = "usage: iri_sntp [-n] [-t ms] [-r n] [-s samples] [-m marker] [-k pps_file] host[:port]\n";

/* Whole decimal number in [lo, hi], or -1 (atoi would quietly turn "abc" into 0). */
static long number(const char *text, long lo, long hi)
{
    char *end;
    errno = 0;
    long v = strtol(text, &end, 10);
    if (errno || end == text || *end || v < lo || v > hi)
        return -1;
    return v;
}

static double now_d(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}
static double mono_d(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}
static void put_ts(uint8_t *p, double t)
{
    uint64_t s = (uint64_t)t;
    uint32_t f = (uint32_t)((t - (double)s) * 4294967296.0);
    uint32_t hs = htonl((uint32_t)(s + (uint64_t)NTP_UNIX_DELTA)), hf = htonl(f);
    memcpy(p, &hs, 4);
    memcpy(p + 4, &hf, 4);
}
/* NTP time to Unix seconds; 0 if unset.  Seconds with the top bit clear are read as era 1 (from
 * 2036-02-07), as RFC 4330 section 3 suggests, which keeps this right until 2104. */
static double get_ts(const uint8_t *p)
{
    uint32_t s, f;
    memcpy(&s, p, 4);
    memcpy(&f, p + 4, 4);
    s = ntohl(s);
    f = ntohl(f);
    if (!s && !f)
        return 0;
    int64_t secs = (int64_t)s + ((s & 0x80000000u) ? 0 : (INT64_C(1) << 32));
    return (double)(secs - NTP_UNIX_DELTA) + f / 4294967296.0;
}

int main(int argc, char **argv)
{
    int set = 1, tmo = 1500, retries = 3, samples = 4, c;
    const char *marker = "/tmp/iri_time_synced", *pps = NULL;
    while ((c = getopt(argc, argv, "nt:r:m:s:k:")) != -1) {
        switch (c) {
        case 'n':
            set = 0;
            break;
        case 't':
            tmo = (int)number(optarg, 1, 60000);
            break;
        case 'r':
            retries = (int)number(optarg, 1, 100);
            break;
        case 's':
            samples = (int)number(optarg, 1, 100);
            break;
        case 'm':
            marker = optarg;
            break;
        case 'k':
            pps = optarg;
            break;
        default:
            tmo = -1;
        }
        if (tmo < 0 || retries < 0 || samples < 0) {
            fputs(usage, stderr);
            return 2;
        }
    }
    if (optind >= argc) {
        fputs(usage, stderr);
        return 2;
    }
    char host[256], port[16] = "123";
    snprintf(host, sizeof host, "%s", argv[optind]);
    char *colon = strrchr(host, ':');
    if (colon) {
        *colon = 0;
        snprintf(port, sizeof port, "%s", colon + 1);
    }
    long port_number = number(port, 1, 65535);
    if (port_number < 0) {
        fprintf(stderr, "iri_sntp: bad port %s\n", port);
        return 2;
    }
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port_number)};
    if (!inet_aton(host, &sa.sin_addr)) { /* numeric first: no NSS needed */
        struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *res;
        if (getaddrinfo(host, port, &hints, &res)) {
            fprintf(stderr, "iri_sntp: cannot resolve %s (use an IP)\n", host);
            return 1;
        }
        sa = *(struct sockaddr_in *)res->ai_addr;
        freeaddrinfo(res);
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa)) {
        perror("iri_sntp: socket");
        return 1;
    }
    double best_off = 0, best_dly = 1e9;
    int good = 0, best_stratum = 0;
    for (int a = 0; a < retries + samples - 1 && good < samples; a++) {
        uint8_t q[48] = {0}, r[68];
        q[0] = (0 << 6) | (4 << 3) | 3; /* LI 0, VN 4, mode 3 (client) */
        double t1 = now_d(), m1 = mono_d();
        put_ts(q + 40, t1); /* transmit timestamp = the request's originate */
        if (send(fd, q, 48, 0) != 48) {
            perror("iri_sntp: send");
            continue;
        }
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, tmo) <= 0) {
            fprintf(stderr, "iri_sntp: timeout (try %d)\n", a + 1);
            continue;
        }
        ssize_t n = recv(fd, r, sizeof r, 0);
        double t4 = t1 + (mono_d() - m1); /* the board clock may be stepped meanwhile; the elapsed time is not */
        if (n < 48)
            continue;
        int leap = r[0] >> 6, mode = r[0] & 7, stratum = r[1];
        if (mode != 4 || stratum < 1 || stratum > 15 || leap == 3 || memcmp(r + 24, q + 40, 8) != 0) {
            fprintf(stderr, "iri_sntp: bad reply (mode %d stratum %d leap %d)\n", mode, stratum, leap);
            continue;
        }
        double t2 = get_ts(r + 32), t3 = get_ts(r + 40);
        if (t2 == 0 || t3 == 0)
            continue;
        double off = ((t2 - t1) + (t3 - t4)) / 2, dly = (t4 - t1) - (t3 - t2);
        good++;
        if (dly < best_dly) {
            best_dly = dly;
            best_off = off;
            best_stratum = stratum;
        }
        if (good < samples)
            usleep(200000);
    }
    if (good) {
        double off = best_off, dly = best_dly;
        int stratum = best_stratum;
        printf("server %s:%s stratum %d offset %+.6f s delay %.6f s (best of %d)\n", host, port, stratum, off, dly,
               good);
        struct stat st;
        if (set && pps && stat(pps, &st) == 0 && time(NULL) - st.st_mtime <= 5 && off > -0.4 && off < 0.4) {
            printf("clock steered by PPS: not set\n");
            set = 0;
        }
        if (set) {
            double t = now_d() + off;
            double latest = sizeof(time_t) == 4 ? 2147483647.0 : 9.0e18;
            if (!(t >= EARLIEST_UNIX && t < latest)) {
                fprintf(stderr, "iri_sntp: server time %.0f is out of range: clock not set\n", t);
                return 1;
            }
            struct timeval tv = {(time_t)t, (suseconds_t)((t - (time_t)t) * 1e6)};
            if (settimeofday(&tv, NULL)) {
                perror("iri_sntp: settimeofday");
                return 1;
            }
            time_t tt = tv.tv_sec;
            struct tm tm;
            char b[32] = "?";
            if (gmtime_r(&tt, &tm))
                strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
            printf("clock set to %s\n", b);
            if (marker && *marker) {
                char tmp[512];
                snprintf(tmp, sizeof tmp, "%s.tmp", marker);
                FILE *f = fopen(tmp, "w");
                int ok = f && fprintf(f, "%ld %+.6f %s:%s sntp\n", (long)tv.tv_sec, off, host, port) > 0;
                if (f && fclose(f) != 0)
                    ok = 0;
                if (!ok || rename(tmp, marker) != 0) {
                    perror("iri_sntp: marker");
                    unlink(tmp);
                    return 1; /* the clock is set, but feeds wait for the marker: report it */
                }
            }
        }
        return 0;
    }
    return 1;
}
