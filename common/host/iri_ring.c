// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
// iri_ring: control of the Thaumas FPGA core and a simple reader of its ring (see docs/FPGA_INTERFACE.md).
//   iri_ring auto                         start capture
//   iri_ring trim on|off                  shorten long bursts while the ring is filling
//   iri_ring info
//   iri_ring init                         set up the ring and enable the core (no automatic capture)
//   iri_ring dump <seconds> <file>        raw records -> file (refused while the decoder owns the ring)
//   iri_ring ppsclock                     steer the system clock to the GPS PPS (runs until killed); with a
//                                         GPS serial line, also reads the GPS (fix, time, position)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define REG_PHYS  0x43C10000u
#define RING_PHYS 0x3C000000u
#define RING_SIZE (32u << 20)
#define RING_LOCK "/tmp/thaumas-decoder-ring.lock" /* the decoder holds this while it reads the ring */

/* CTRL bits used here; see docs/FPGA_INTERFACE.md. */
#define CTRL_ENABLE  1u
#define CTRL_RESET   2u
#define CTRL_CAPTURE 4u

enum {
    R_ID = 0x00,
    R_VER = 0x04,
    R_CTRL = 0x08,
    R_STATUS = 0x0C,
    R_BASE = 0x10,
    R_MASK = 0x14,
    R_WPTR = 0x18,
    R_RPTR = 0x1C,
    R_SIDX_LO = 0x20,
    R_SIDX_HI = 0x24,
    R_PIDX_LO = 0x28,
    R_PIDX_HI = 0x2C,
    R_PCNT = 0x30,
    R_DROPS = 0x34,
    R_BUSY = 0x68,
    R_EPOCH = 0x70,
    R_TRIM = 0x78,
    R_GPS_RX = 0x84, /* GPS serial input (FPGA builds that have it): reading pops a byte */
    R_GPS_STAT = 0x88,
    R_GPS_CFG = 0x8C, /* reads 0xDEADBEEF in builds without the GPS input */
    R_GPS_BYTES = 0x90
};

static volatile uint32_t *regs;
static volatile uint64_t *ring;

static uint32_t rd(unsigned o)
{
    return regs[o / 4];
}
static void wr(unsigned o, uint32_t v)
{
    regs[o / 4] = v;
}

static void map_all(int want_ring)
{
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) {
        perror("/dev/mem");
        exit(1);
    }
    regs = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, REG_PHYS);
    if (regs == MAP_FAILED) {
        perror("mmap regs");
        exit(1);
    }
    if (want_ring) {
        ring = mmap(NULL, RING_SIZE, PROT_READ, MAP_SHARED, fd, RING_PHYS);
        if (ring == MAP_FAILED) {
            perror("mmap ring");
            exit(1);
        }
    }
    if (rd(R_ID) != 0x1D1D0001u) {
        fprintf(stderr, "iri_core not found (ID %08x)\n", rd(R_ID));
        exit(1);
    }
}

/* Reset the core and point it at an empty ring, then write `ctrl`. */
static void start(uint32_t ctrl)
{
    wr(R_CTRL, 0);
    wr(R_CTRL, CTRL_RESET);
    usleep(1000);
    wr(R_CTRL, 0);
    wr(R_BASE, RING_PHYS);
    wr(R_MASK, RING_SIZE - 1);
    wr(R_RPTR, 0);
    wr(R_CTRL, ctrl);
}

static uint64_t sidx(void)
{
    uint32_t hi, lo;
    do {
        hi = rd(R_SIDX_HI);
        lo = rd(R_SIDX_LO);
    } while (hi != rd(R_SIDX_HI));
    return ((uint64_t)hi << 32) | lo;
}

/* PPS: the core counts rising edges on its PPS input and keeps the sample index of the last one. */
#define PPS_STATE   "/tmp/iri_pps.state" /* reference edge for the clock measurement: epoch count index */
#define TICKS_PER_S 12500000.0

static void pps_read(uint32_t *cnt, uint64_t *idx)
{
    uint32_t c, hi, lo;
    do {
        c = rd(R_PCNT);
        do {
            hi = rd(R_PIDX_HI);
            lo = rd(R_PIDX_LO);
        } while (hi != rd(R_PIDX_HI));
    } while (c != rd(R_PCNT));
    *cnt = c;
    *idx = ((uint64_t)hi << 32) | lo;
}

static void pps_save(uint32_t epoch, uint32_t cnt, uint64_t idx)
{
    int fd = open(PPS_STATE ".new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    dprintf(fd, "%u %u %" PRIu64 "\n", epoch, cnt, idx);
    if (close(fd) == 0)
        rename(PPS_STATE ".new", PPS_STATE);
}

/* Clock error from edges `secs` seconds apart, or nonzero if they are not a steady 1 PPS (±100 ppm). */
static int pps_ppm(uint64_t ticks, double secs, double *ppm)
{
    if (!(secs >= 1.0))
        return 1;
    *ppm = ((double)ticks / (secs * TICKS_PER_S) - 1.0) * 1e6;
    return !(*ppm > -100.0 && *ppm < 100.0);
}

/* The saved reference: "epoch count index". */
static int pps_load(uint32_t *epoch, uint32_t *cnt, uint64_t *idx)
{
    char line[96], *p, *e;
    FILE *f = fopen(PPS_STATE, "r");
    if (!f)
        return 0;
    int ok = fgets(line, sizeof line, f) != NULL;
    fclose(f);
    if (!ok)
        return 0;
    errno = 0;
    unsigned long long v[3];
    p = line;
    for (int i = 0; i < 3; i++) {
        v[i] = strtoull(p, &e, 10);
        if (e == p || errno)
            return 0;
        p = e;
    }
    if (v[0] > UINT32_MAX || v[1] > UINT32_MAX)
        return 0;
    *epoch = (uint32_t)v[0];
    *cnt = (uint32_t)v[1];
    *idx = v[2];
    return 1;
}

#define TIME_SYNCED "/tmp/iri_time_synced" /* written once the clock is set: by iri_sntp, or by ppsclock from the GPS */
#define PPS_CLOCK   "/tmp/iri_pps_clock"   /* written by `iri_ring ppsclock` at every edge while it steers */

/* System clock minus GPS time at the edge `idx` (which fell on a whole GPS second), in seconds, or NAN
   if the reads were interrupted. Meaningful while the system clock is within half a second of GPS. */
static double sys_offset(uint64_t idx, double ticks_per_s)
{
    for (int i = 0; i < 5; i++) {
        struct timespec ts;
        uint64_t a = sidx();
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t b = sidx();
        if (b - a > 1250) /* more than 100 us between the reads: preempted, try again */
            continue;
        double since = (double)(a - idx) + (double)(b - a) * 0.5; /* ticks from the edge to the clock read */
        double frac = ts.tv_nsec * 1e-9 - since / ticks_per_s;    /* whole seconds drop out */
        return frac - floor(frac + 0.5);
    }
    return NAN;
}

/* PPS_CLOCK written within the last few seconds: the clock is being steered. */
static int pps_steering(void)
{
    struct stat st;
    return stat(PPS_CLOCK, &st) == 0 && time(NULL) - st.st_mtime <= 5;
}

static double mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static void pps_info(void)
{
    uint32_t epoch = rd(R_EPOCH), cnt, rcnt, repoch;
    uint64_t idx, ridx;
    pps_read(&cnt, &idx);
    uint64_t now = sidx(); /* read after the edge, so now >= idx */
    if (cnt == 0) {
        printf("pps: none\n");
        return;
    }
    double age = (double)(now - idx) / TICKS_PER_S;
    if (age > 2.5) {
        printf("pps: lost, last pulse %.0f s ago (%u pulses since capture start)\n", age, cnt);
        unlink(PPS_STATE);
        return;
    }
    /* Measure against the reference edge saved by an earlier call; on the first call, wait for the next edge. */
    int have = pps_load(&repoch, &rcnt, &ridx) && repoch == epoch && cnt > rcnt && idx > ridx;
    if (!have) {
        rcnt = cnt;
        ridx = idx;
        for (int i = 0; i < 25 && cnt == rcnt; i++) {
            usleep(50000);
            pps_read(&cnt, &idx);
        }
    }
    double ppm;
    if (cnt == rcnt || pps_ppm(idx - ridx, (double)(cnt - rcnt), &ppm)) {
        printf("pps: ok, %u pulses, clock error: measuring\n", cnt);
        pps_save(epoch, cnt, idx);
        return;
    }
    printf("pps: ok, %u pulses, clock %+.2f ppm (measured over %u s)\n", cnt, ppm, cnt - rcnt);
    if (access(TIME_SYNCED, F_OK) == 0) {
        double off = sys_offset(idx, TICKS_PER_S * (1.0 + ppm * 1e-6));
        if (!isnan(off)) {
            int us = fabs(off) < 1e-3;
            printf("system clock vs GPS: %+.1f %s (negative: behind)%s\n", us ? off * 1e6 : off * 1e3, us ? "us" : "ms",
                   pps_steering() ? ", steered by PPS" : "");
        }
    }
    if (!have)
        pps_save(epoch, rcnt, ridx);
    else if (cnt - rcnt > 600) /* keep the reference for up to 10 minutes, then start a new one */
        pps_save(epoch, cnt, idx);
}


static void ppsclock_state(const char *state, double off, double ppm, double freq)
{
    int fd = open(PPS_CLOCK ".new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    dprintf(fd, "%ld %s offset %+.1f us osc %+.3f ppm sysclock %+.3f ppm\n", (long)time(NULL), state, off * 1e6, ppm,
            freq);
    if (close(fd) == 0)
        rename(PPS_CLOCK ".new", PPS_CLOCK);
}

static int adj(struct timex *tx)
{
    if (adjtimex(tx) == -1) {
        perror("ppsclock: adjtimex");
        return -1;
    }
    return 0;
}

/* GPS serial input: NMEA sentences from the GPS module's TX line, read only by `iri_ring ppsclock`
   (each read of GPS_RX takes the byte away).  It gives the fix status, which guards the PPS steering,
   the time, which can set the clock without network time, and the position. */
#define GPS_STATE     "/tmp/iri_gps"           /* written by `iri_ring ppsclock` once a second while NMEA arrives */
#define PPSCLOCK_LOCK "/tmp/iri_ppsclock.lock" /* held by `iri_ring ppsclock` while it runs */
#define GPS_STALE     3.0                      /* seconds without a valid sentence before the GPS counts as silent */
#define EARLIEST_UNIX 1767225600               /* 2026-01-01: an earlier GPS time is not trusted */

static int gps_present(void)
{
    return rd(R_GPS_CFG) != 0xDEADBEEFu;
}

struct gps {
    char line[96];
    int len;
    uint64_t start_sidx, start_pidx; /* sample index and last PPS edge when the current sentence began */
    uint32_t start_pcnt;
    double last_nmea, last_rmc, last_gga; /* monotonic times of the last valid sentence, RMC and GGA */
    int rmc_fix;                          /* the last RMC said A (valid) */
    int quality, sats, mode;              /* GGA fix quality and satellites, GSA mode (1 none, 2 2D, 3 3D) */
    double lat, lon, alt;                 /* degrees (north, east positive) and metres, from GGA */
    int have_pos;
    long long utc;   /* the GPS time of the last valid RMC (Unix seconds), or -1 */
    double sys_diff; /* system clock minus GPS time at that RMC's PPS edge, in seconds, or NAN */
    unsigned bad;    /* sentences with a wrong checksum */
};

static int nmea_field(const char *s, int n, char *out, size_t size)
{
    for (int i = 0; i < n; i++) {
        s = strchr(s, ',');
        if (!s)
            return 0;
        s++;
    }
    size_t k = strcspn(s, ",*");
    if (k >= size)
        return 0;
    memcpy(out, s, k);
    out[k] = 0;
    return 1;
}

/* Whole-string conversions: 0 unless all of `v` is a number. */
static int to_double(const char *v, double *out)
{
    char *e;
    errno = 0;
    double x = strtod(v, &e);
    if (e == v || *e || errno)
        return 0;
    *out = x;
    return 1;
}
static int to_long(const char *v, int base, long *out)
{
    char *e;
    errno = 0;
    long x = strtol(v, &e, base);
    if (e == v || *e || errno)
        return 0;
    *out = x;
    return 1;
}
/* Two decimal digits at p, or -1. */
static int two_digits(const char *p)
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9')
        return -1;
    return (p[0] - '0') * 10 + (p[1] - '0');
}

static double nmea_degrees(const char *v, const char *hemi)
{
    double x;
    if (!*hemi || !to_double(v, &x))
        return NAN;
    double d = floor(x / 100.0);
    d += (x - d * 100.0) / 60.0;
    return (*hemi == 'S' || *hemi == 'W') ? -d : d;
}

/* The GPS time of an RMC sentence's whole second, or -1. */
static long long nmea_utc(const char *hms, const char *dmy)
{
    if (strlen(hms) < 6 || strlen(dmy) != 6)
        return -1;
    int h = two_digits(hms), mi = two_digits(hms + 2), sec = two_digits(hms + 4);
    int d = two_digits(dmy), mo = two_digits(dmy + 2), y = two_digits(dmy + 4);
    if (hms[6] == '.') /* the sentence must be for a whole second */
        for (const char *p = hms + 7; *p; p++)
            if (*p != '0')
                return -1;
    if (h < 0 || mi < 0 || sec < 0 || y < 0 || y > 79 || h > 23 || mi > 59 || sec > 60 || d < 1 || d > 31 || mo < 1 ||
        mo > 12)
        return -1;
    /* two-digit year, read as 2000-2079; with EARLIEST_UNIX that leaves 2026-2079 */
    struct tm tm = {.tm_sec = sec, .tm_min = mi, .tm_hour = h, .tm_mday = d, .tm_mon = mo - 1, .tm_year = 100 + y};
    long long t = (long long)timegm(&tm);
    return t >= EARLIEST_UNIX ? t : -1;
}

/* Who last set the clock: 1 network time, 2 this program from the GPS, 0 nobody yet. */
static int time_source(void)
{
    char line[160] = "", src[64] = "";
    FILE *f = fopen(TIME_SYNCED, "r");
    if (!f)
        return 0;
    if (!fgets(line, sizeof line, f))
        line[0] = 0;
    fclose(f);
    if (sscanf(line, "%*s %*s %63s", src) == 1 && !strcmp(src, "GPS"))
        return 2;
    return 1;
}

static void gps_write_state(const struct gps *g)
{
    int fd = open(GPS_STATE ".new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    const char *fix = !g->rmc_fix ? "none" : g->mode == 2 ? "2d" : "3d";
    dprintf(fd, "%ld fix %s sats %d quality %d utc %lld", (long)time(NULL), fix, g->sats, g->quality, g->utc);
    if (!isnan(g->sys_diff))
        dprintf(fd, " sysdiff %+.6f", g->sys_diff);
    if (g->have_pos)
        dprintf(fd, " lat %.6f lon %.6f alt %.1f", g->lat, g->lon, g->alt);
    dprintf(fd, " bad %u\n", g->bad);
    if (close(fd) == 0)
        rename(GPS_STATE ".new", GPS_STATE);
}

/* Set the system clock so that the PPS edge `pidx` falls on the GPS second `utc`. */
static int gps_set_clock(long long utc, uint64_t pidx, double ticks_per_s, double old_diff)
{
    struct timespec ts;
    uint64_t a = sidx();
    double t = (double)utc + (double)(a - pidx) / ticks_per_s;
    ts.tv_sec = (time_t)floor(t);
    ts.tv_nsec = (long)((t - floor(t)) * 1e9);
    if (clock_settime(CLOCK_REALTIME, &ts) == -1) {
        perror("ppsclock: clock_settime");
        return -1;
    }
    int fd = open(TIME_SYNCED ".new", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd >= 0) {
        dprintf(fd, "%lld %+.6f GPS nmea\n", (long long)ts.tv_sec, isnan(old_diff) ? 0.0 : -old_diff);
        if (close(fd) == 0)
            rename(TIME_SYNCED ".new", TIME_SYNCED);
    }
    char b[32] = "?";
    struct tm tm;
    time_t tt = (time_t)utc;
    if (gmtime_r(&tt, &tm))
        strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tm);
    if (isnan(old_diff))
        printf("ppsclock: clock set from the GPS: %s UTC at the last pulse\n", b);
    else
        printf("ppsclock: clock set from the GPS: %s UTC at the last pulse (it was %+.3f s off)\n", b, old_diff);
    return 0;
}

/* One finished sentence.  Returns 1 when the clock was set from the GPS. */
static int gps_sentence(struct gps *g, double now, double ticks_per_s)
{
    char *star = strrchr(g->line, '*');
    if (g->line[0] != '$' || !star || strlen(star) < 3)
        return 0;
    unsigned sum = 0;
    for (const char *p = g->line + 1; p < star; p++)
        sum ^= (unsigned char)*p;
    char hex[3] = {star[1], star[2], 0};
    long want;
    if (!to_long(hex, 16, &want) || (unsigned long)want != sum) {
        g->bad++;
        return 0;
    }
    g->last_nmea = now;
    const char *type = g->line + 3; /* after "$" and the two-letter talker (GP, GN, GL, ...) */
    char a[24], b[24], c[24], d[24];
    long v;
    double x;
    if (strncmp(type, "GGA,", 4) == 0) {
        g->last_gga = now;
        g->quality = nmea_field(g->line, 6, a, sizeof a) && to_long(a, 10, &v) ? (int)v : 0;
        g->sats = nmea_field(g->line, 7, a, sizeof a) && to_long(a, 10, &v) ? (int)v : 0;
        if (g->quality > 0 && nmea_field(g->line, 2, a, sizeof a) && nmea_field(g->line, 3, b, sizeof b) &&
            nmea_field(g->line, 4, c, sizeof c) && nmea_field(g->line, 5, d, sizeof d)) {
            g->lat = nmea_degrees(a, b);
            g->lon = nmea_degrees(c, d);
            g->alt = nmea_field(g->line, 9, a, sizeof a) && to_double(a, &x) ? x : NAN;
            g->have_pos = !isnan(g->lat) && !isnan(g->lon);
        } else {
            g->have_pos = 0;
        }
        return 0;
    }
    if (strncmp(type, "GSA,", 4) == 0) {
        g->mode = nmea_field(g->line, 2, a, sizeof a) && to_long(a, 10, &v) ? (int)v : 0;
        return 0;
    }
    if (strncmp(type, "RMC,", 4) != 0)
        return 0;
    g->last_rmc = now;
    g->rmc_fix = nmea_field(g->line, 2, a, sizeof a) && !strcmp(a, "A");
    g->utc = -1;
    g->sys_diff = NAN;
    int stepped = 0;
    if (g->rmc_fix && nmea_field(g->line, 1, a, sizeof a) && nmea_field(g->line, 9, b, sizeof b))
        g->utc = nmea_utc(a, b);
    /* The RMC for second T follows the pulse that starts T: name that pulse, if the sentence began
       within 0.95 s after it. */
    double since = (double)(g->start_sidx - g->start_pidx) / ticks_per_s;
    if (g->utc >= 0 && g->start_pcnt > 0 && since >= 0.0 && since < 0.95) {
        struct timespec ts;
        uint64_t s0 = sidx();
        clock_gettime(CLOCK_REALTIME, &ts);
        if (s0 - g->start_pidx > (uint64_t)(2.0 * ticks_per_s)) /* capture restarted meanwhile */
            return 0;
        double gps_now = (double)g->utc + (double)(s0 - g->start_pidx) / ticks_per_s;
        g->sys_diff = ((double)ts.tv_sec + ts.tv_nsec * 1e-9) - gps_now;
        int src = time_source();
        /* The GPS names the second when nothing else has set the clock, or when it set it last.  When
           network time set it, a difference is only reported: a GPS can give UTC a few seconds off after
           a cold start, until it has the current leap-second count. */
        if (src != 1 && (src == 0 || fabs(g->sys_diff) >= 0.4)) {
            if (gps_set_clock(g->utc, g->start_pidx, ticks_per_s, src == 0 ? NAN : g->sys_diff) == 0) {
                stepped = 1;
                g->sys_diff = 0.0;
            }
        }
    }
    gps_write_state(g);
    return stepped;
}

/* Read what the GPS sent since the last call.  Returns 1 when the clock was set from the GPS. */
static int gps_poll(struct gps *g, double ticks_per_s)
{
    uint32_t pcnt;
    uint64_t pidx;
    pps_read(&pcnt, &pidx);
    uint64_t snow = sidx(); /* after the PPS read, so never before the edge */
    double now = mono_now();
    int stepped = 0;
    for (int n = 0; n < 2048; n++) {
        uint32_t v = rd(R_GPS_RX);
        if (!(v & 0x100))
            break;
        char ch = (char)(v & 0xFF);
        if (ch == '$') {
            g->len = 0;
            g->start_sidx = snow;
            g->start_pidx = pidx;
            g->start_pcnt = pcnt;
        }
        if (ch == '\r' || ch == '\n') {
            if (g->len > 0) {
                g->line[g->len] = 0;
                stepped |= gps_sentence(g, now, ticks_per_s);
            }
            g->len = 0;
            continue;
        }
        if (g->len < (int)sizeof g->line - 1)
            g->line[g->len++] = ch;
        else
            g->len = 0; /* too long for NMEA: drop it */
    }
    return stepped;
}

/* What the GPS says about itself: 0 silent or unknown (no GPS serial line, nothing valid for GPS_STALE s,
   or no RMC or GGA yet), 1 no fix, 2 fix.  RMC decides; GGA's fix quality stands in without it. */
static int gps_status(const struct gps *g, double now)
{
    if (g->last_nmea == 0 || now - g->last_nmea > GPS_STALE)
        return 0;
    if (g->last_rmc > 0 && now - g->last_rmc <= GPS_STALE)
        return g->rmc_fix ? 2 : 1;
    if (g->last_gga > 0 && now - g->last_gga <= GPS_STALE)
        return g->quality > 0 ? 2 : 1;
    return 0;
}

/* Steer the system clock to the PPS edges.  Network time names each second (the clock must be within
   0.4 s of it); the edge says where the second starts.  First the system clock's rate error is measured
   over ACQ edges and corrected, then the clock is stepped onto the edge once, then the kernel PLL is fed
   one offset per edge.  Without PPS, or before network time, it does nothing.
   With a GPS serial line: while the GPS reports no fix its pulses come from its own oscillator, so
   steering stops; and the GPS time can set the clock when there is no network time (see gps_sentence).
   A GPS that sends nothing, or a build without the input, leaves the steering as above. */
#define ACQ       8
#define ACQ_JUMP  0.002 /* s: a larger change between edges during acquisition is a clock step */
#define LOCK_JUMP 0.05  /* s: a larger offset while locked is a clock step, not drift */
static int ppsclock(void)
{
    map_all(0);
    int lock = open(PPSCLOCK_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) == -1) {
        fprintf(stderr, "ppsclock: already running\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint32_t epoch = rd(R_EPOCH), cnt, lcnt;
    uint64_t idx, lidx;
    pps_read(&lcnt, &lidx);
    double last_edge = mono_now(), acq_t[ACQ], acq_off[ACQ], ppm_now = 0.0;
    int nacq = 0, locked = 0, have_gps = gps_present(), gps_was = -1;
    struct gps g = {.utc = -1, .sys_diff = NAN};
    if (have_gps) {
        wr(R_GPS_CFG, (rd(R_GPS_CFG) & 0x3FFFFu) | 0x80000000u); /* empty the FIFO: start on fresh data */
        unlink(GPS_STATE);
    }
    for (;;) {
        usleep(50000);
        if (have_gps) {
            if (gps_poll(&g, TICKS_PER_S * (1.0 + ppm_now * 1e-6))) {
                locked = 0; /* the clock was stepped: acquire again */
                nacq = 0;
                unlink(PPS_CLOCK);
            }
            int gs = gps_status(&g, mono_now());
            if (gs != gps_was) {
                static const char *const what[] = {"silent: steering on the pulses alone", "no fix: not steering",
                                                   "fix: steering allowed"};
                if (gps_was >= 0 || gs != 0)
                    printf("ppsclock: GPS %s\n", what[gs]);
                if (gs == 0)
                    unlink(GPS_STATE);
                if (gs == 1) { /* no fix: stop at once, not at the next pulse */
                    locked = 0;
                    nacq = 0;
                    unlink(PPS_CLOCK);
                }
                gps_was = gs;
            }
        }
        uint32_t e = rd(R_EPOCH);
        pps_read(&cnt, &idx);
        if (e != epoch || cnt < lcnt) { /* capture restarted: indices start again */
            epoch = e;
            lcnt = cnt;
            lidx = idx;
            nacq = 0;
            continue;
        }
        if (cnt == lcnt) {
            if (locked && mono_now() - last_edge > 3.0) {
                printf("ppsclock: pulses stopped, the clock keeps its last rate\n");
                locked = 0;
                nacq = 0;
                unlink(PPS_CLOCK);
            }
            continue;
        }
        double ppm;
        int bad = pps_ppm(idx - lidx, (double)(cnt - lcnt), &ppm);
        lcnt = cnt;
        lidx = idx;
        last_edge = mono_now();
        if (!bad)
            ppm_now = ppm;
        if (bad || access(TIME_SYNCED, F_OK) != 0) {
            nacq = 0;
            continue;
        }
        if (have_gps && gps_status(&g, last_edge) == 1) { /* the GPS says it has no fix */
            if (locked)
                printf("ppsclock: the GPS has no fix: not steering, the clock keeps its last rate\n");
            locked = 0;
            nacq = 0;
            unlink(PPS_CLOCK);
            continue;
        }
        double off = sys_offset(idx, TICKS_PER_S * (1.0 + ppm * 1e-6));
        if (isnan(off))
            continue;
        if (fabs(off) > 0.4) { /* too near half a second to name the second safely */
            if (locked)
                printf("ppsclock: system clock %+.3f s from the edge, not steering\n", off);
            locked = 0;
            nacq = 0;
            unlink(PPS_CLOCK);
            continue;
        }
        struct timex tx = {0};
        if (!locked) {
            /* A jump between edges means something stepped the clock: the rate cannot be measured across
               it, so start again.  A real clock moves by microseconds per second. */
            if (nacq > 0 && fabs(off - acq_off[nacq - 1]) > ACQ_JUMP)
                nacq = 0;
            acq_t[nacq] = last_edge;
            acq_off[nacq] = off;
            if (++nacq < ACQ)
                continue;
            /* least-squares slope of the offset: the system clock's rate error */
            double mt = 0, mo = 0, stt = 0, sto = 0;
            for (int i = 0; i < ACQ; i++) {
                mt += acq_t[i] / ACQ;
                mo += acq_off[i] / ACQ;
            }
            for (int i = 0; i < ACQ; i++) {
                stt += (acq_t[i] - mt) * (acq_t[i] - mt);
                sto += (acq_t[i] - mt) * (acq_off[i] - mo);
            }
            double slope = sto / stt; /* s per s; positive: the system clock runs fast */
            nacq = 0;
            if (fabs(slope) > 500e-6) /* no real oscillator is this far off: a disturbed measurement */
                continue;
            if (adj(&tx)) /* read the current frequency */
                return 1;
            double freq = tx.freq / 65536.0 - slope * 1e6;
            if (fabs(freq) > 400) {
                printf("ppsclock: system clock rate error %+.1f ppm is out of range, not steering\n", -freq);
                continue;
            }
            memset(&tx, 0, sizeof tx);
            tx.modes = ADJ_FREQUENCY | ADJ_SETOFFSET | ADJ_NANO;
            tx.freq = (long)(freq * 65536.0);
            /* step onto the latest edge, allowing for the time the acquisition took since then */
            double step = -(off + slope * (mono_now() - last_edge));
            tx.time.tv_sec = (time_t)floor(step);
            tx.time.tv_usec = (suseconds_t)((step - floor(step)) * 1e9); /* nanoseconds with ADJ_NANO */
            if (adj(&tx))
                return 1;
            memset(&tx, 0, sizeof tx);
            tx.modes = ADJ_STATUS | ADJ_TIMECONST | ADJ_NANO;
            tx.status = STA_PLL | STA_NANO;
            tx.constant = 2;
            if (adj(&tx))
                return 1;
            printf("ppsclock: locked: stepped %+.3f ms, system clock rate corrected by %+.2f ppm\n", step * 1e3,
                   -slope * 1e6);
            locked = 1;
            ppsclock_state("locked", 0.0, ppm, freq);
            continue;
        }
        if (fabs(off) > LOCK_JUMP) { /* stepped from outside (or a lost lock): measure the rate again */
            printf("ppsclock: system clock %+.3f s from the edge while locked: acquiring again\n", off);
            locked = 0;
            nacq = 0;
            unlink(PPS_CLOCK);
            continue;
        }
        tx.modes = ADJ_OFFSET | ADJ_STATUS | ADJ_NANO;
        tx.status = STA_PLL | STA_NANO;
        tx.offset = (long)(-off * 1e9);
        if (adj(&tx))
            return 1;
        ppsclock_state("locked", off, ppm, tx.freq / 65536.0);
    }
}

/* The word after " key " in a state line ("key value key value ..."); with key NULL, the first word. */
static int kv_word(const char *line, const char *key, char *out, size_t size)
{
    const char *p = line;
    if (key) {
        char pat[24];
        snprintf(pat, sizeof pat, " %s ", key);
        p = strstr(line, pat);
        if (!p)
            return 0;
        p += strlen(pat);
    }
    size_t k = strcspn(p, " ");
    if (k == 0 || k >= size)
        return 0;
    memcpy(out, p, k);
    out[k] = 0;
    return 1;
}

/* `iri_ring ppsclock` holds its lock while it runs. */
static int ppsclock_running(void)
{
    int fd = open(PPSCLOCK_LOCK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) == -1 && errno == EWOULDBLOCK;
    close(fd);
    return held;
}

/* The GPS as `iri_ring ppsclock` last saw it.  Nothing is printed for builds without the GPS input. */
static void gps_info(void)
{
    if (rd(R_GPS_CFG) == 0xDEADBEEFu)
        return;
    char line[256] = "", fix[8] = "", w[32];
    long t = 0, sats = 0, quality = 0, utc = -1;
    FILE *f = fopen(GPS_STATE, "r");
    if (f) {
        if (!fgets(line, sizeof line, f))
            line[0] = 0;
        fclose(f);
    }
    char *nl = strchr(line, '\n');
    if (nl)
        *nl = 0;
    int fresh = kv_word(line, NULL, w, sizeof w) && to_long(w, 10, &t) && labs(time(NULL) - t) <= 5 &&
                kv_word(line, "fix", fix, sizeof fix) && kv_word(line, "sats", w, sizeof w) && to_long(w, 10, &sats) &&
                kv_word(line, "quality", w, sizeof w) && to_long(w, 10, &quality) &&
                kv_word(line, "utc", w, sizeof w) && to_long(w, 10, &utc);
    if (!fresh) {
        uint32_t b0 = rd(R_GPS_BYTES);
        usleep(1200000); /* a GPS sends at least once a second */
        if (rd(R_GPS_BYTES) == b0)
            printf("gps: no serial data (the GPS TX line is optional: see the board's GPS wiring)\n");
        else if (!ppsclock_running())
            printf("gps: serial data, read once iri_ring ppsclock runs (it starts at boot)\n");
        else
            printf("gps: serial data but no valid NMEA (9600 baud expected)\n");
        return;
    }
    if (!strcmp(fix, "none")) {
        printf("gps: no fix, %ld satellites in use\n", sats);
        return;
    }
    char when[40] = "";
    struct tm tm;
    time_t tt = (time_t)utc;
    if (utc >= 0 && gmtime_r(&tt, &tm))
        strftime(when, sizeof when, ", %Y-%m-%d %H:%M:%S UTC", &tm);
    printf("gps: %s fix, %ld satellites%s%s\n", !strcmp(fix, "2d") ? "2D" : "3D", sats, quality == 2 ? " (DGPS)" : "",
           when);
    double d, lat, lon, alt;
    if (kv_word(line, "sysdiff", w, sizeof w) && to_double(w, &d) && fabs(d) >= 0.4)
        printf("gps: its time differs from the system clock by %+.0f s%s\n", -d,
               time_source() == 1 ? " (network time is used; a GPS can be off by the leap seconds after a cold start)"
                                  : "");
    if (kv_word(line, "lat", w, sizeof w) && to_double(w, &lat) && kv_word(line, "lon", w, sizeof w) &&
        to_double(w, &lon) && kv_word(line, "alt", w, sizeof w) && to_double(w, &alt))
        printf("gps position: %.6f %s, %.6f %s, %.0f m\n", fabs(lat), lat < 0 ? "S" : "N", fabs(lon),
               lon < 0 ? "W" : "E", alt);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: iri_ring info | init | auto | trim on|off | dump SECONDS FILE | ppsclock\n");
        return 1;
    }
    const char *c = argv[1];
    if (!strcmp(c, "info")) {
        map_all(0);
        printf("id %08x ver %08x ctrl %08x status %08x\n", rd(R_ID), rd(R_VER), rd(R_CTRL), rd(R_STATUS));
        printf("ring base %08x mask %08x wptr %u rptr %u drops %u\n", rd(R_BASE), rd(R_MASK), rd(R_WPTR), rd(R_RPTR),
               rd(R_DROPS));
        printf("busy (bursts not captured) %u  epoch %u\n", rd(R_BUSY), rd(R_EPOCH));
        printf("trim %s\n", (rd(R_TRIM) & 1) ? "on" : "off");
        uint64_t a = sidx();
        usleep(100000);
        uint64_t b = sidx();
        printf("sample idx %" PRIu64 "  rate %.3f MS/s\n", b, (b - a) / 0.1 / 1e6);
        pps_info();
        gps_info();
    } else if (!strcmp(c, "ppsclock")) {
        return ppsclock();
    } else if (!strcmp(c, "init")) {
        map_all(0);
        start(CTRL_ENABLE);
        printf("enabled, ring %08x size %u\n", RING_PHYS, RING_SIZE);
    } else if (!strcmp(c, "auto")) {
        /* start capture (the bitstream's own capture settings are used) */
        map_all(0);
        start(CTRL_ENABLE | CTRL_CAPTURE);
        printf("capture on\n");
    } else if (!strcmp(c, "trim")) {
        /* trim on|off */
        map_all(0);
        if (argc > 2) {
            uint32_t t = rd(R_TRIM);
            if (!strcmp(argv[2], "on"))
                t |= 1;
            else if (!strcmp(argv[2], "off"))
                t &= ~1u;
            /* a change takes effect only after a restart: stop the core; `iri_ring auto` starts it again */
            if (((t ^ rd(R_TRIM)) & 1) && (rd(R_CTRL) & CTRL_ENABLE)) {
                wr(R_CTRL, 0);
                fprintf(stderr, "core stopped for the trim mode change: run `iri_ring auto` before capturing\n");
            }
            wr(R_TRIM, t);
        }
        printf("trim %s\n", (rd(R_TRIM) & 1) ? "on" : "off");
    } else if (!strcmp(c, "dump") && argc >= 4) {
        char *end;
        double secs = strtod(argv[2], &end);
        if (end == argv[2] || *end || !(secs > 0)) {
            fprintf(stderr, "dump: SECONDS must be a number above 0\n");
            return 1;
        }
        /* The ring has one reader.  Take the decoder's lock so the two never move RPTR together. */
        int lock = open(RING_LOCK, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) == -1) {
            fprintf(stderr, "dump: the ring is in use (stop the decoder first: iri_cfg.sh stop-decoder)\n");
            return 1;
        }
        map_all(1);
        if ((rd(R_CTRL) & (CTRL_ENABLE | CTRL_CAPTURE)) != (CTRL_ENABLE | CTRL_CAPTURE)) {
            fprintf(stderr, "dump: capture is off (iri_ring auto)\n");
            return 1;
        }
        FILE *f = fopen(argv[3], "wb");
        if (!f) {
            perror(argv[3]);
            return 1;
        }
        uint32_t epoch = rd(R_EPOCH);
        uint32_t rp = rd(R_WPTR); /* start from now */
        wr(R_RPTR, rp);
        struct timespec t0, t;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        uint64_t bytes = 0;
        int failed = 0;
        static uint8_t buf[1 << 20];
        while (!failed) {
            uint32_t wp = rd(R_WPTR);
            if (rd(R_EPOCH) != epoch) {
                fprintf(stderr, "dump: the core was restarted during the dump\n");
                failed = 1;
                break;
            }
            if (wp - rp > RING_SIZE) {
                fprintf(stderr, "dump: write pointer out of range (wptr %u rptr %u)\n", wp, rp);
                failed = 1;
                break;
            }
            while (wp != rp) {
                uint32_t off = rp & (RING_SIZE - 1);
                uint32_t n = wp - rp;
                if (n > RING_SIZE - off)
                    n = RING_SIZE - off;
                if (n > sizeof buf)
                    n = sizeof buf;
                memcpy(buf, (const uint8_t *)ring + off, n);
                if (fwrite(buf, 1, n, f) != n) {
                    perror(argv[3]);
                    failed = 1;
                    break;
                }
                rp += n;
                bytes += n;
                wr(R_RPTR, rp);
            }
            clock_gettime(CLOCK_MONOTONIC, &t);
            if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) * 1e-9 > secs)
                break;
            usleep(2000);
        }
        if (fclose(f) != 0 && !failed) {
            perror(argv[3]);
            failed = 1;
        }
        fprintf(stderr, "%s %" PRIu64 " bytes, drops %u status %08x\n", failed ? "dump FAILED after" : "dumped", bytes,
                rd(R_DROPS), rd(R_STATUS));
        return failed;
    } else {
        fprintf(stderr, "bad command\n");
        return 1;
    }
    return 0;
}
