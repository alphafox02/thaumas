// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
// iri_ring: control of the Thaumas FPGA core and a simple reader of its ring (see docs/FPGA_INTERFACE.md).
//   iri_ring auto                         start capture
//   iri_ring trim on|off                  shorten long bursts while the ring is filling
//   iri_ring info
//   iri_ring init                         set up the ring and enable the core (no automatic capture)
//   iri_ring dump <seconds> <file>        raw records -> file (refused while the decoder owns the ring)
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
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

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: iri_ring info | init | auto | trim on|off | dump SECONDS FILE\n");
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
        printf("sample idx %" PRIu64 "  rate %.3f MS/s  pps idx %u:%u count %u\n", b, (b - a) / 0.1 / 1e6,
               rd(R_PIDX_HI), rd(R_PIDX_LO), rd(R_PCNT));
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
