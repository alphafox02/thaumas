/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
/* Randomized fuzz test of the ring-alert decoder (recover_ira, decode_ira_header), meant to run
 * under AddressSanitizer and UndefinedBehaviorSanitizer. Not
 * coverage-guided: seeded random and structured inputs, with invariants checked on every result.
 *
 *   ira-fuzz SEED ITERATIONS
 *
 * Build (sanitizers, all findings fatal):
 *   cc -O1 -g -std=c11 -fsanitize=address,undefined -fno-sanitize-recover=all -I. -I/usr/local/include/libacars-2 \
 *      tools/ira-fuzz.c offline_decode.c feeder.c status.c pps_clock.c -L/usr/local/lib -lacars-2 -lm -pthread
 */
#define _POSIX_C_SOURCE 200809L

#include "offline_decode.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { MAX_SAMPLES = 32768, SPS = 10, UW_SYMBOLS = 12, HEADER_SYMBOLS = 48, MAX_HINTS = 16 };
static const char UW[] = "001100000011000011110011";
static const double PI = 3.14159265358979323846;

static uint64_t state;

static uint64_t next(void)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

static unsigned below(unsigned n)
{
    return n ? (unsigned)(next() % n) : 0;
}

static double uniform(void)
{
    return (double)(next() >> 11) / 9007199254740992.0;
}

static double gauss(void)
{
    double u = uniform() + 1e-12, v = uniform();
    return sqrt(-2 * log(u)) * cos(2 * PI * v);
}

static void fail(const char *what, uint64_t iteration)
{
    fprintf(stderr, "ira-fuzz: FAILED at iteration %" PRIu64 ": %s\n", iteration, what);
    exit(1);
}

/* Header fields -> 96 interleaved header bits (the inverse of decode_ira_header). */
struct fields {
    unsigned sat, beam, rai, unk, sb;
    int x, y, z;
};

static uint32_t codeword(uint32_t data21)
{
    uint32_t word = data21 << 10, remainder = word;
    for (int bit = 30; bit >= 10; --bit)
        if ((remainder >> bit) & 1u)
            remainder ^= (uint32_t)0x4b7 << (bit - 10);
    word |= remainder;
    unsigned ones = 0;
    for (uint32_t w = word; w; w &= w - 1)
        ++ones;
    return word << 1 | (ones & 1u); /* bits 0..31, bit 0 most significant */
}

static void encode(const struct fields *f, uint32_t words[3])
{
    uint64_t data = (uint64_t)f->sat << 56 | (uint64_t)f->beam << 50 | (uint64_t)(f->x & 0xfff) << 38 |
                    (uint64_t)(f->y & 0xfff) << 26 | (uint64_t)(f->z & 0xfff) << 14 | (uint64_t)f->rai << 7 |
                    (uint64_t)f->unk << 5 | f->sb;
    for (int c = 0; c < 3; ++c)
        words[c] = codeword((uint32_t)(data >> (21 * (2 - c))) & 0x1fffff);
}

static void interleave(const uint32_t words[3], char header[2 * HEADER_SYMBOLS])
{
    for (int c = 0; c < 3; ++c)
        for (int k = 0; k < 16; ++k) {
            size_t h = (size_t)(47 - c - 3 * k);
            header[2 * h] = (char)('0' + ((words[c] >> (31 - 2 * k)) & 1u));
            header[2 * h + 1] = (char)('0' + ((words[c] >> (30 - 2 * k)) & 1u));
        }
}

static struct fields plausible_fields(void)
{
    struct fields f = {.sat = below(128), .beam = below(48), .rai = 48, .unk = below(4), .sb = below(32)};
    double radius = below(2) ? 1788 : 1592, a = gauss(), b = gauss(), c = gauss();
    double norm = sqrt(a * a + b * b + c * c) + 1e-12;
    f.x = (int)lround(radius * a / norm);
    f.y = (int)lround(radius * b / norm);
    f.z = (int)lround(radius * c / norm);
    return f;
}

static bool same_fields(const struct fields *f, const struct ira_header *h)
{
    return f->sat == h->sat && f->beam == h->beam && f->rai == h->rai && f->unk == h->unk && f->sb == h->sb &&
           f->x == h->x && f->y == h->y && f->z == h->z;
}

/* decode_ira_header on encoded headers with 0-3 errors in one codeword (extended BCH, d = 6). */
static void fuzz_header(uint64_t iteration)
{
    struct fields f = plausible_fields();
    uint32_t words[3];
    encode(&f, words);
    int c = (int)below(3), errors = (int)below(4);
    uint32_t mask = 0;
    while ((int)__builtin_popcount(mask) < errors)
        mask |= UINT32_C(1) << below(32);
    words[c] ^= mask;
    if (below(4) == 0) /* and sometimes one error in another codeword */
        words[(c + 1) % 3] ^= UINT32_C(1) << below(32);
    char bits[2 * IRA_FRAME_SYMBOLS + 1];
    memcpy(bits, UW, 24);
    interleave(words, bits + 24);
    bits[(size_t)2 * IRA_FRAME_SYMBOLS] = '\0';
    struct ira_header h;
    const char *reject = decode_ira_header(bits, IRA_FRAME_SYMBOLS, &h);
    if (errors <= 2 && (reject || !same_fields(&f, &h)))
        fail("up to two errors per codeword must decode to the original fields", iteration);
    if (errors == 3 && !reject)
        fail("three errors in a codeword must be rejected", iteration);
    if (errors <= 2 && h.corrected[c] != (unsigned)errors)
        fail("corrected count", iteration);
    /* Random bits and any symbol count: never out of bounds, invariants on success. */
    for (int i = 0; i < 2 * IRA_FRAME_SYMBOLS; ++i)
        bits[i] = (char)('0' + (int)below(2));
    reject = decode_ira_header(bits, below(IRA_FRAME_SYMBOLS + 8), &h);
    if (!reject && (h.rai != 48 || h.corrected[0] > 2 || h.corrected[1] > 2 || h.corrected[2] > 2))
        fail("random header accepted with bad invariants", iteration);
}

/* One burst: a synthetic ring alert (clean, noisy, shifted, truncated, damaged) or garbage. */
static size_t make_burst(struct fpga_iq_sample *s, size_t *uw_sample, struct fields *f, bool *clean)
{
    size_t count;
    *clean = false;
    *uw_sample = 0;
    unsigned kind = below(10);
    if (kind == 0) { /* noise, any length, any scale */
        count = below(MAX_SAMPLES + 1);
        double scale = below(2) ? 32767 : uniform() * 3000;
        for (size_t i = 0; i < count; ++i) {
            s[i].i = (int16_t)fmax(-32768, fmin(32767, gauss() * scale));
            s[i].q = (int16_t)fmax(-32768, fmin(32767, gauss() * scale));
        }
        return count;
    }
    if (kind == 1) { /* degenerate: silence, full scale, a tone, extremes */
        count = below(MAX_SAMPLES + 1);
        unsigned pattern = below(4);
        double w = (uniform() - 0.5) * 2 * PI;
        for (size_t i = 0; i < count; ++i) {
            int16_t v = (int16_t)(pattern == 1 ? INT16_MAX : pattern == 2 ? INT16_MIN : 0);
            if (pattern == 3) {
                s[i].i = (int16_t)lround(32000 * cos(w * (double)i));
                s[i].q = (int16_t)lround(32000 * sin(w * (double)i));
            } else {
                s[i].i = v;
                s[i].q = pattern == 2 ? INT16_MAX : v;
            }
        }
        return count;
    }
    /* A ring alert: preamble, UW, header, random paging, tail; RRC-shaped DQPSK. */
    *f = plausible_fields();
    uint32_t words[3];
    encode(f, words);
    char bits[2 * 444 + 1];
    memcpy(bits, UW, sizeof UW); /* with its terminator, overwritten below */
    interleave(words, bits + 24);
    for (int i = 24 + 2 * HEADER_SYMBOLS; i < 2 * 444; ++i)
        bits[i] = (char)('0' + (int)below(2));
    int preamble = 16 + (int)below(80), symbols = (int)(sizeof bits - 1) / 2, tail = (int)below(32);
    double offset = below(3) ? (uniform() - 0.5) * 2 * 3000 : 0, noise = below(3) ? uniform() * 1500 : 0;
    double amplitude = 500 + uniform() * 20000, phase = uniform() * 2 * PI;
    *clean = offset == 0 && noise == 0;
    int total = preamble + symbols + tail;
    count = (size_t)total * SPS + 80;
    if (count > MAX_SAMPLES)
        count = MAX_SAMPLES;
    static double re[MAX_SAMPLES + 200], im[MAX_SAMPLES + 200];
    memset(re, 0, sizeof re);
    memset(im, 0, sizeof im);
    double symbol_phase = phase;
    for (int j = 0; j < total; ++j) {
        if (j >= preamble && j < preamble + symbols) {
            int k = 2 * (j - preamble);
            static const double steps[4] = {0, -PI / 2, PI / 2, PI}; /* 00, 01, 10, 11 */
            symbol_phase += steps[(bits[k] - '0') * 2 + (bits[k + 1] - '0')];
        }
        for (int t = -40; t <= 40; ++t) {
            long at = 40 + (long)j * SPS + t;
            if (at < 0 || at >= (long)count)
                continue;
            double x = t / 10.0, h;
            if (t == 0)
                h = 1 - 0.4 + 4 * 0.4 / PI;
            else if (fabs(fabs(x) - 1 / (4 * 0.4)) < 1e-9)
                h = 0.4 / sqrt(2) * ((1 + 2 / PI) * sin(PI / (4 * 0.4)) + (1 - 2 / PI) * cos(PI / (4 * 0.4)));
            else
                h = (sin(PI * x * 0.6) + 4 * 0.4 * x * cos(PI * x * 1.4)) / (PI * x * (1 - pow(4 * 0.4 * x, 2)));
            re[at] += h * cos(symbol_phase);
            im[at] += h * sin(symbol_phase);
        }
    }
    for (size_t n = 0; n < count; ++n) {
        double w = 2 * PI * offset * (double)n / 250000;
        double a = (re[n] * cos(w) - im[n] * sin(w)) * amplitude / 3,
               b = (re[n] * sin(w) + im[n] * cos(w)) * amplitude / 3;
        a += gauss() * noise;
        b += gauss() * noise;
        s[n].i = (int16_t)fmax(-32768, fmin(32767, a));
        s[n].q = (int16_t)fmax(-32768, fmin(32767, b));
    }
    /* The first UW symbol is the phase after the preamble's last symbol, at sample 40 + preamble * 10. */
    *uw_sample = 40 + (size_t)preamble * SPS;
    if (below(4) == 0) { /* damage: zeroed spans, spikes, saturation */
        *clean = false;
        for (unsigned d = below(8); d; --d) {
            size_t at = below((unsigned)count + 1), span = below(200);
            for (size_t n = at; n < at + span && n < count; ++n) {
                unsigned how = below(3);
                s[n].i = (int16_t)(how == 0 ? 0 : how == 1 ? 32767 : -32768);
                s[n].q = (int16_t)(how == 0 ? 0 : -32768);
            }
        }
    }
    if (below(4) == 0) { /* truncation anywhere, header included */
        *clean = false;
        count = below((unsigned)count + 1);
    }
    return count;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fputs("usage: ira-fuzz SEED ITERATIONS\n", stderr);
        return 2;
    }
    state = strtoull(argv[1], NULL, 10) * 0x9e3779b97f4a7c15ull | 1;
    uint64_t iterations = strtoull(argv[2], NULL, 10), syncs = 0, valid = 0, clean = 0, clean_exact = 0;
    static struct fpga_iq_sample samples[MAX_SAMPLES];
    static const char *const reasons[] = {"truncated", "bch", "parity", "rai", "position", "corrections"};
    for (uint64_t it = 0; it < iterations; ++it) {
        fuzz_header(it);
        if (it % 8)
            continue; /* bursts cost more: one in eight iterations */
        size_t start = 0;
        struct fields f = {0};
        bool is_clean;
        size_t count = make_burst(samples, &start, &f, &is_clean);
        size_t hints[MAX_HINTS], hint_count = below(MAX_HINTS + 1);
        for (size_t k = 0; k < hint_count; ++k) {
            unsigned choice = below(4);
            hints[k] = choice == 0   ? below(MAX_SAMPLES + 4096)                    /* anywhere, even past the end */
                       : choice == 1 ? start + below(41) - (start >= 20 ? 20u : 0u) /* near the frame start */
                                     : start;
        }
        if (is_clean && hint_count == 0) {
            hints[0] = start;
            hint_count = 1;
        }
        struct ira_candidate read;
        memset(&read, 0x5a, sizeof read); /* garbage in the result before the call */
        bool found = recover_ira(samples, count, hints, hint_count, &read);
        if (!found)
            continue;
        ++syncs;
        if (read.symbols < 12 || read.symbols > IRA_FRAME_SYMBOLS || strlen(read.bits) != 2 * read.symbols ||
            strspn(read.bits, "01") != 2 * read.symbols || read.sync_sample >= count + 10)
            fail("sync read invariants", it);
        if (read.reject) {
            bool known = false;
            for (size_t r = 0; r < sizeof reasons / sizeof reasons[0]; ++r)
                known |= strcmp(read.reject, reasons[r]) == 0;
            if (!known)
                fail("unknown reject reason", it);
            if (read.has_frame_frequency)
                fail("a rejected read has no frame frequency", it);
        } else {
            ++valid;
            const struct ira_header *h = &read.header;
            double radius = sqrt((double)h->x * h->x + (double)h->y * h->y + (double)h->z * h->z);
            if (h->rai != 48 || h->sat > 127 || h->beam > 63 || h->unk > 3 || h->sb > 31 || h->corrected[0] > 1 ||
                h->corrected[1] > 1 || h->corrected[2] > 1 ||
                !((radius >= 1770 && radius <= 1810) || (radius >= 1580 && radius <= 1605)) ||
                h->satellite != (radius > 1700) || read.symbols != IRA_FRAME_SYMBOLS)
                fail("valid header invariants", it);
            /* The frame frequency: within the coarse and fine search of the read's own, a sane span and
             * a finite sigma no smaller than the floor. */
            if (!read.has_frame_frequency || read.frame_symbols < IRA_FRAME_SYMBOLS || read.frame_symbols > 444 ||
                !isfinite(read.frame_residual_hz) || fabs(read.frame_residual_hz - read.residual_hz) > 860 ||
                !isfinite(read.frame_sigma_hz) || read.frame_sigma_hz < 1.4 || !(read.frame_crlb_hz >= 0))
                fail("frame frequency invariants", it);
        }
        if (is_clean && count >= start + (size_t)70 * SPS && hints[0] == start) {
            ++clean;
            if (!read.reject && same_fields(&f, &read.header) &&
                read.header.corrected[0] + read.header.corrected[1] + read.header.corrected[2] == 0)
                ++clean_exact;
            else
                fail("a clean ring alert at its hint must decode exactly", it);
        }
    }
    printf("ira-fuzz: iterations=%" PRIu64 " headers=%" PRIu64 " bursts=%" PRIu64 " syncs=%" PRIu64 " valid=%" PRIu64
           " clean=%" PRIu64 " clean_exact=%" PRIu64 " OK\n",
           iterations, iterations, (iterations + 7) / 8, syncs, valid, clean, clean_exact);
    return 0;
}
