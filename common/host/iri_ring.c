// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
// iri_ring: control of the Thaumas FPGA core and a simple reader of its ring (see docs/FPGA_INTERFACE.md).
//   iri_ring auto                         start capture
//   iri_ring trim on|off                  shorten long bursts while the ring is filling
//   iri_ring info
//   iri_ring init                         set up the ring and enable the core (no automatic capture)
//   iri_ring dump <seconds> <file>        raw records -> file (refused while the decoder owns the ring)
//   iri_ring ppsclock                     steer the system clock to the GPS PPS (runs until killed)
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
    R_TRIM = 0x78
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

#define TIME_SYNCED "/tmp/iri_time_synced" /* written by iri_sntp once network time has set the clock */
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

static double mono_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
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

/* Steer the system clock to the PPS edges.  Network time names each second (the clock must be within
   0.4 s of it); the edge says where the second starts.  First the system clock's rate error is measured
   over ACQ edges and corrected, then the clock is stepped onto the edge once, then the kernel PLL is fed
   one offset per edge.  Without PPS, or before network time, it does nothing. */
#define ACQ 8
static int ppsclock(void)
{
    map_all(0);
    int lock = open("/tmp/iri_ppsclock.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) == -1) {
        fprintf(stderr, "ppsclock: already running\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    uint32_t epoch = rd(R_EPOCH), cnt, lcnt;
    uint64_t idx, lidx;
    pps_read(&lcnt, &lidx);
    double last_edge = mono_now(), acq_t[ACQ], acq_off[ACQ];
    int nacq = 0, locked = 0;
    for (;;) {
        usleep(50000);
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
        if (bad || access(TIME_SYNCED, F_OK) != 0) {
            nacq = 0;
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
        tx.modes = ADJ_OFFSET | ADJ_STATUS | ADJ_NANO;
        tx.status = STA_PLL | STA_NANO;
        tx.offset = (long)(-off * 1e9);
        if (adj(&tx))
            return 1;
        ppsclock_state("locked", off, ppm, tx.freq / 65536.0);
    }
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
