/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#define _POSIX_C_SOURCE 200809L

#include "offline_decode.h"
#include "feeder.h"
#include "pps_clock.h"
#include "status.h"

#include <inttypes.h>
#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <libacars/acars.h>

enum {
    SAMPLES_PER_SYMBOL = 10,
    FRAME_SYMBOLS = DOWNLINK_FRAME_BITS / 2,
    SYNC_SYMBOLS = 12,
    DOWNLINK_SYNC = 0x3030f3,
    UPLINK_SYNC = 0xcc3cfc,
    SYNC_MASK = 0xffffff,
};

static unsigned differential_bits(const struct fpga_iq_sample *pair, uint64_t *axis, uint64_t *error)
{
    const struct fpga_iq_sample *next = pair + SAMPLES_PER_SYMBOL;
    int64_t real = (int64_t)next->i * pair->i + (int64_t)next->q * pair->q;
    int64_t imag = (int64_t)next->q * pair->i - (int64_t)next->i * pair->q;
    uint64_t abs_real = (uint64_t)llabs(real);
    uint64_t abs_imag = (uint64_t)llabs(imag);
    if (abs_real >= abs_imag) {
        *axis = abs_real;
        *error = abs_imag;
        return real >= 0 ? 0 : 3;
    }
    *axis = abs_imag;
    *error = abs_real;
    return imag >= 0 ? 2 : 1;
}

bool downlink_frame_bits(const struct fpga_iq_sample *samples, size_t count, char bits[DOWNLINK_FRAME_BITS + 1])
{
    if (count <= (size_t)FRAME_SYMBOLS * SAMPLES_PER_SYMBOL)
        return false;

    double best_quality = 0;
    size_t best_start = 0;
    for (size_t phase = 0; phase < SAMPLES_PER_SYMBOL; ++phase) {
        uint32_t sync = 0;
        size_t sync_span = (size_t)(SYNC_SYMBOLS - 1) * SAMPLES_PER_SYMBOL;
        size_t remaining_frame = (size_t)(FRAME_SYMBOLS - SYNC_SYMBOLS + 1) * SAMPLES_PER_SYMBOL;
        for (size_t sample = phase; sample < count - remaining_frame; sample += SAMPLES_PER_SYMBOL) {
            uint64_t axis, error;
            sync = ((sync << 2) | differential_bits(samples + sample, &axis, &error)) & SYNC_MASK;
            if (sample - phase < sync_span || sync != DOWNLINK_SYNC)
                continue;
            size_t start = sample - sync_span;
            uint64_t axis_sum = 0, error_sum = 0;
            for (size_t i = start; i <= sample; i += SAMPLES_PER_SYMBOL) {
                differential_bits(samples + i, &axis, &error);
                axis_sum += axis;
                error_sum += error;
            }
            double quality = (double)axis_sum / (double)(axis_sum + error_sum);
            if (quality > best_quality) {
                best_quality = quality;
                best_start = start;
            }
        }
    }
    if (best_quality == 0)
        return false;

    for (size_t symbol = 0; symbol < FRAME_SYMBOLS; ++symbol) {
        uint64_t axis, error;
        unsigned pair = differential_bits(samples + best_start + symbol * SAMPLES_PER_SYMBOL, &axis, &error);
        bits[2 * symbol] = (char)('0' + (pair >> 1));
        bits[2 * symbol + 1] = (char)('0' + (pair & 1));
    }
    bits[DOWNLINK_FRAME_BITS] = '\0';
    return true;
}

static uint32_t bit_value(const uint8_t *bits, size_t count)
{
    uint32_t value = 0;
    for (size_t i = 0; i < count; ++i)
        value = (value << 1) | bits[i];
    return value;
}

static uint16_t ida_crc(const uint8_t *bytes, size_t count)
{
    uint16_t crc = UINT16_MAX;
    for (size_t i = 0; i < count; ++i) {
        crc ^= (uint16_t)((unsigned)bytes[i] << 8);
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint16_t)(((unsigned)crc << 1) ^ ((crc & 0x8000) ? 0x1021u : 0));
    }
    return crc;
}

enum { IDA_WORD_BITS = 31, IDA_PARITY_BITS = 11, IDA_BCH_GENERATOR = 0xdd9 };

static unsigned ida_syndrome(uint32_t word)
{
    for (int bit = IDA_WORD_BITS - 1; bit >= IDA_PARITY_BITS; --bit) {
        if ((word >> bit) & 1u)
            word ^= (uint32_t)IDA_BCH_GENERATOR << (bit - IDA_PARITY_BITS);
    }
    return (unsigned)word;
}

static uint32_t ida_error_mask(unsigned syndrome)
{
    static uint32_t corrections[1 << IDA_PARITY_BITS];
    static bool ready;
    if (!ready) {
        for (unsigned i = 0; i < IDA_WORD_BITS; ++i) {
            uint32_t first = UINT32_C(1) << i;
            corrections[ida_syndrome(first)] = first;
            for (unsigned j = 0; j < i; ++j) {
                uint32_t mask = first | (UINT32_C(1) << j);
                corrections[ida_syndrome(mask)] = mask;
            }
        }
        ready = true;
    }
    return corrections[syndrome];
}

static unsigned sync_errors(const char *bits, uint32_t sync)
{
    unsigned errors = 0;
    for (unsigned i = 0; i < 2 * SYNC_SYMBOLS; ++i)
        errors += bits[i] != '0' + (int)((sync >> (2 * SYNC_SYMBOLS - 1 - i)) & 1u);
    return errors;
}

enum {
    IDA_DATA_OFFSET = 72,
    IDA_PAIR_BITS = 62,
    IDA_GROUPS = 5,
    IDA_LANE_BITS = 20,
    /* Group 0 (both lanes, parity included) lies below this bit; see ida_prefix_possible. */
    IDA_PREFIX_SYMBOLS = (IDA_DATA_OFFSET + IDA_PAIR_BITS) / 2
};

/* Gather one systematic 20-bit lane and, with repair, BCH-correct it. False if uncorrectable. */
static bool decode_lane(const char *bits, int group, int lane, bool repair, uint32_t *systematic_word,
                        unsigned *corrected)
{
    /* Each pair carries two systematic 20-bit lanes. Pairs alternate dibit phase. */
    static const int parity_positions[][IDA_PARITY_BITS] = {
        {19, 14, 15, 10, 11, 6, 7, 2, 3, -2, -1},
        {16, 17, 12, 13, 8, 9, 4, 5, 0, 1, -4},
    };
    int base = IDA_DATA_OFFSET + group * IDA_PAIR_BITS + 2 * lane;
    uint32_t word = 0;
    for (int bit = 0; bit < IDA_LANE_BITS; ++bit) {
        int pos;
        if (group & 1)
            pos = 56 - 4 * (bit / 2) + bit % 2;
        else
            pos = bit ? 54 - 4 * ((bit - 1) / 2) + (bit - 1) % 2 : 59;
        word = (word << 1) | (uint32_t)(bits[base + pos] - '0');
    }
    if (repair) {
        for (int bit = 0; bit < IDA_PARITY_BITS; ++bit)
            word = (word << 1) | (uint32_t)(bits[base + parity_positions[group & 1][bit]] - '0');
        unsigned syndrome = ida_syndrome(word);
        uint32_t mask = syndrome ? ida_error_mask(syndrome) : 0;
        if (syndrome && !mask)
            return false;
        if (mask)
            *corrected += (mask & (mask - 1)) ? 2u : 1u;
        word = (word ^ mask) >> IDA_PARITY_BITS;
    }
    *systematic_word = word;
    return true;
}

/* A necessary condition for extract_ida(bits, true, sync) that reads only the first
 * IDA_PREFIX_SYMBOLS symbols: sync errors, both group-0 lanes and the length field. */
static bool ida_prefix_possible(const char *bits, uint32_t sync)
{
    uint32_t word;
    unsigned corrected = 0;
    if (sync_errors(bits, sync) > 4 || !decode_lane(bits, 0, 0, true, &word, &corrected))
        return false;
    size_t length = (word >> (IDA_LANE_BITS - 16)) & 0x1f; /* systematic bits 11-15 */
    if (length == 0 || length > IDA_PAYLOAD_BYTES)
        return false;
    return decode_lane(bits, 0, 1, true, &word, &corrected);
}

static bool extract_ida(const char *bits, bool repair, uint32_t sync, struct ida_fragment *fragment)
{
    enum { GROUPS = IDA_GROUPS, LANE_BITS = IDA_LANE_BITS, HEADER_BYTES = 4 };
    if (strlen(bits) != DOWNLINK_FRAME_BITS || sync_errors(bits, sync) > (repair ? 4u : 0u))
        return false;
    for (size_t i = 0; i < DOWNLINK_FRAME_BITS; ++i) {
        if (bits[i] != '0' && bits[i] != '1')
            return false;
    }

    uint8_t systematic[GROUPS * 2 * LANE_BITS];
    unsigned corrected = 0;
    for (int group = 0; group < GROUPS; ++group) {
        for (int lane = 0; lane < 2; ++lane) {
            uint32_t word;
            if (!decode_lane(bits, group, lane, repair, &word, &corrected))
                return false;
            for (int bit = 0; bit < LANE_BITS; ++bit)
                systematic[(2 * group + lane) * LANE_BITS + bit] = (uint8_t)((word >> (LANE_BITS - bit - 1)) & 1u);
        }
    }

    size_t length = bit_value(systematic + 11, 5);
    if (length == 0 || length > IDA_PAYLOAD_BYTES)
        return false;
    uint32_t header = bit_value(systematic, LANE_BITS);
    uint8_t covered[HEADER_BYTES + IDA_PAYLOAD_BYTES] = {
        (uint8_t)(header >> 12),
        (uint8_t)(header >> 4),
        (uint8_t)(header << 4),
        0,
    };
    for (size_t i = 0; i < IDA_PAYLOAD_BYTES; ++i)
        covered[HEADER_BYTES + i] = (uint8_t)bit_value(systematic + LANE_BITS + 8 * i, 8);
    if (ida_crc(covered, sizeof covered) != bit_value(systematic + 180, 16))
        return false;

    *fragment = (struct ida_fragment){
        .header = header,
        .length = length,
        .sequence = bit_value(systematic + 5, 3),
        .continuation = systematic[3] != 0,
        .corrected_bits = corrected,
    };
    memcpy(fragment->payload, covered + HEADER_BYTES, length);
    return true;
}

bool downlink_ida_fragment(const char *bits, struct ida_fragment *fragment)
{
    return extract_ida(bits, false, DOWNLINK_SYNC, fragment);
}

struct complex_sample {
    double i, q, magnitude;
};

struct sync_candidate {
    size_t sample;
    double i, q, energy, quality;
};

enum { FILTER_RADIUS = 4 * SAMPLES_PER_SYMBOL };
static const double pi = 3.14159265358979323846;

static void compute_matched_filter_taps(double taps[FILTER_RADIUS + 1])
{
    const double rolloff = 0.4;
    taps[0] = 1 - rolloff + 4 * rolloff / pi;
    for (size_t k = 1; k <= FILTER_RADIUS; ++k) {
        double t = (double)k / SAMPLES_PER_SYMBOL;
        double scale = 4 * rolloff * t;
        taps[k] = (sin(pi * t * (1 - rolloff)) + scale * cos(pi * t * (1 + rolloff))) / (pi * t * (1 - scale * scale));
    }
}

/* The taps are a constant; compute them once (identical values) instead of per hinted burst. */
static double shared_taps[FILTER_RADIUS + 1];
static pthread_once_t shared_taps_once = PTHREAD_ONCE_INIT;

static void init_shared_taps(void)
{
    compute_matched_filter_taps(shared_taps);
}

static void matched_filter_taps(double taps[FILTER_RADIUS + 1])
{
    pthread_once(&shared_taps_once, init_shared_taps);
    memcpy(taps, shared_taps, sizeof shared_taps);
}

static struct complex_sample filter_sample(const struct fpga_iq_sample *input, size_t count, size_t i,
                                           const double taps[FILTER_RADIUS + 1])
{
    double re = taps[0] * input[i].i;
    double im = taps[0] * input[i].q;
    if (i >= FILTER_RADIUS && i + FILTER_RADIUS < count) {
        /* Interior: the same integer sums and the same accumulation order, without edge selects. */
        for (size_t k = 1; k <= FILTER_RADIUS; ++k) {
            int i_sum = input[i - k].i + input[i + k].i;
            int q_sum = input[i - k].q + input[i + k].q;
            re += taps[k] * i_sum;
            im += taps[k] * q_sum;
        }
        return (struct complex_sample){.i = re, .q = im};
    }
    for (size_t k = 1; k <= FILTER_RADIUS; ++k) {
        int i_sum = i >= k ? input[i - k].i : 0;
        int q_sum = i >= k ? input[i - k].q : 0;
        if (i + k < count) {
            i_sum += input[i + k].i;
            q_sum += input[i + k].q;
        }
        re += taps[k] * i_sum;
        im += taps[k] * q_sum;
    }
    return (struct complex_sample){.i = re, .q = im};
}

static void matched_filter(const struct fpga_iq_sample *input, size_t count, struct complex_sample *output)
{
    double taps[FILTER_RADIUS + 1];
    matched_filter_taps(taps);
    for (size_t i = 0; i < count; ++i) {
        output[i] = filter_sample(input, count, i, taps);
    }
}

static struct complex_sample differential(struct complex_sample a, struct complex_sample b)
{
    double re = b.i * a.i + b.q * a.q;
    double im = b.q * a.i - b.i * a.q;
    return (struct complex_sample){re, im, sqrt(re * re + im * im)};
}

/* differential() without the magnitude, for symbols that are only sliced. */
static struct complex_sample differential_iq(struct complex_sample a, struct complex_sample b)
{
    return (struct complex_sample){b.i * a.i + b.q * a.q, b.q * a.i - b.i * a.q, 0};
}

static struct sync_candidate fit_sync(const struct complex_sample *diff, size_t index, uint32_t sync)
{
    struct sync_candidate result = {.sample = index};
    /* Both observed sync words use the two real-axis rotations. */
    for (size_t j = 0; j < SYNC_SYMBOLS; ++j) {
        struct complex_sample d = diff[j * SAMPLES_PER_SYMBOL];
        int sign = ((sync >> (2 * (SYNC_SYMBOLS - 1 - j))) & 3) == 3 ? -1 : 1;
        result.i += sign * d.i;
        result.q += sign * d.q;
        result.energy += d.magnitude;
    }
    return result;
}

static void slice_symbol(struct complex_sample d, double i, double q, char *bits)
{
    double re = d.i * i + d.q * q;
    double im = d.q * i - d.i * q;
    unsigned pair = fabs(re) >= fabs(im) ? (re >= 0 ? 0 : 3) : (im >= 0 ? 2 : 1);
    bits[0] = (char)('0' + (pair >> 1));
    bits[1] = (char)('0' + (pair & 1));
}

static bool validate_frame(const struct sync_candidate *candidate, double phase, uint32_t sync,
                           struct recovered_ida *result)
{
    result->bits[DOWNLINK_FRAME_BITS] = '\0';
    if (!extract_ida(result->bits, true, sync, &result->fragment))
        return false;
    result->sync_sample = candidate->sample + SAMPLES_PER_SYMBOL;
    result->residual_hz = (int)lround(phase * 25000.0 / (2 * pi));
    result->sync_bit_errors = sync_errors(result->bits, sync);
    result->sync_energy = candidate->energy;
    return true;
}

bool recover_downlink_ida(const struct fpga_iq_sample *samples, size_t count, struct recovered_ida *result)
{
    enum { CANDIDATES = 16, FRAME_SPAN = FRAME_SYMBOLS * SAMPLES_PER_SYMBOL };
    if (count <= FRAME_SPAN)
        return false;
    struct complex_sample *diff = malloc(count * sizeof *diff);
    if (!diff)
        return false;
    matched_filter(samples, count, diff);
    for (size_t i = 0; i < count - SAMPLES_PER_SYMBOL; ++i) {
        diff[i] = differential(diff[i], diff[i + SAMPLES_PER_SYMBOL]);
    }

    /* The mean sync-window energy over all starts is at most the peak, so a window below mean / 7
     * would fail the peak / 7 test below anyway. Rejecting it now keeps near-silent windows, which
     * can correlate perfectly (noise-free lead-in), from filling the candidate list. Window energy is
     * the sum of SYNC_SYMBOLS magnitudes spaced one symbol apart, so its mean over the starts is a
     * sum of contiguous range means of the magnitudes. */
    const size_t starts = count - FRAME_SPAN;
    double mean_energy = 0;
    {
        double *prefix = malloc((count + 1) * sizeof *prefix);
        if (!prefix) {
            free(diff);
            return false;
        }
        prefix[0] = 0;
        for (size_t i = 0; i < count; ++i)
            prefix[i + 1] = prefix[i] + diff[i].magnitude;
        for (size_t j = 0; j < SYNC_SYMBOLS; ++j) {
            size_t first = j * SAMPLES_PER_SYMBOL;
            mean_energy += prefix[first + starts] - prefix[first];
        }
        mean_energy /= (double)starts;
        free(prefix);
    }
    const double energy_floor = mean_energy / 7 * (1 - 1e-9);

    struct sync_candidate best[CANDIDATES] = {0};
    double peak_energy = 0;
    for (size_t start = 0; start < starts; ++start) {
        struct sync_candidate candidate = fit_sync(diff + start, start, DOWNLINK_SYNC);
        if (candidate.energy > peak_energy)
            peak_energy = candidate.energy;
        if (!candidate.energy || candidate.energy < energy_floor || candidate.i <= 0 ||
            fabs(candidate.q) >= 3.6 * candidate.i)
            continue;
        double quality = sqrt(candidate.i * candidate.i + candidate.q * candidate.q) / candidate.energy;
        if (quality < 0.83 || quality <= best[CANDIDATES - 1].quality)
            continue;
        size_t index = CANDIDATES - 1;
        while (index && quality > best[index - 1].quality) {
            best[index] = best[index - 1];
            --index;
        }
        candidate.quality = quality;
        best[index] = candidate;
    }

    bool found = false;
    for (size_t i = 0; i < CANDIDATES && best[i].quality; ++i) {
        const struct sync_candidate *candidate = &best[i];
        if (candidate->energy < peak_energy / 7)
            continue;
        for (size_t j = 0; j < FRAME_SYMBOLS; ++j) {
            struct complex_sample d = diff[candidate->sample + j * SAMPLES_PER_SYMBOL];
            slice_symbol(d, candidate->i, candidate->q, result->bits + 2 * j);
        }
        if (validate_frame(candidate, atan2(candidate->q, candidate->i), DOWNLINK_SYNC, result)) {
            found = true;
            break;
        }
    }
    free(diff);
    return found;
}

enum { HINT_RADIUS = 2 * SAMPLES_PER_SYMBOL, HINT_CANDIDATES = 6 };

struct hint_filter {
    const struct fpga_iq_sample *samples;
    size_t count;
    const double *real_taps;
    const double *imag_taps;
};

static struct complex_sample hint_filtered_sample(const struct hint_filter *filter, size_t i)
{
    if (!filter->imag_taps)
        return filter_sample(filter->samples, filter->count, i, filter->real_taps);

    const struct fpga_iq_sample *samples = filter->samples;
    double re = filter->real_taps[0] * samples[i].i;
    double im = filter->real_taps[0] * samples[i].q;
    if (i >= FILTER_RADIUS && i + FILTER_RADIUS < filter->count) {
        /* Interior: identical arithmetic and order, without edge selects. */
        for (size_t k = 1; k <= FILTER_RADIUS; ++k) {
            struct fpga_iq_sample left = samples[i - k], right = samples[i + k];
            re += filter->real_taps[k] * (right.i + left.i) + filter->imag_taps[k] * (right.q - left.q);
            im += filter->real_taps[k] * (right.q + left.q) + filter->imag_taps[k] * (left.i - right.i);
        }
        return (struct complex_sample){.i = re, .q = im};
    }
    for (size_t k = 1; k <= FILTER_RADIUS; ++k) {
        struct fpga_iq_sample left = i >= k ? samples[i - k] : (struct fpga_iq_sample){0};
        struct fpga_iq_sample right = i + k < filter->count ? samples[i + k] : (struct fpga_iq_sample){0};
        re += filter->real_taps[k] * (right.i + left.i) + filter->imag_taps[k] * (right.q - left.q);
        im += filter->real_taps[k] * (right.q + left.q) + filter->imag_taps[k] * (left.i - right.i);
    }
    return (struct complex_sample){.i = re, .q = im};
}

static bool try_hint_window(const struct hint_filter *filter, size_t first, size_t last, uint32_t sync, double center,
                            double *coarse_phase, struct recovered_ida *result)
{
    enum { SPAN_MAX = 2 * HINT_RADIUS + SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1 };
    struct complex_sample diff[SPAN_MAX], filtered[SPAN_MAX];
    size_t span = last - first + (size_t)SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1;
    for (size_t i = 0; i < span; ++i)
        filtered[i] = diff[i] = hint_filtered_sample(filter, first + i);
    for (size_t i = 0; i < span - SAMPLES_PER_SYMBOL; ++i)
        diff[i] = differential(diff[i], diff[i + SAMPLES_PER_SYMBOL]);

    struct sync_candidate best[HINT_CANDIDATES] = {0};
    double peak_energy = 0;
    const double min_cos = cos(0.6 * pi); /* 7.5 kHz at 25 ksymbols/s. */
    double center_i = cos(center), center_q = sin(center);
    for (size_t i = first; i <= last; ++i) {
        struct sync_candidate c = fit_sync(diff + (i - first), i, sync);
        if (c.energy > peak_energy)
            peak_energy = c.energy;
        const double threshold = sync == UPLINK_SYNC ? 0.74 : 0.78;
        /* hypot(i, q) <= |i| + |q|: below this bound the quality test below fails anyway. */
        if (!c.energy || fabs(c.i) + fabs(c.q) < threshold * c.energy * (1 - 1e-9))
            continue;
        double correlation = hypot(c.i, c.q);
        if (c.i * center_i + c.q * center_q < min_cos * correlation)
            continue;
        c.quality = correlation / c.energy;
        if (c.quality < threshold || c.quality <= best[HINT_CANDIDATES - 1].quality)
            continue;
        size_t j = HINT_CANDIDATES - 1;
        while (j && c.quality > best[j - 1].quality) {
            best[j] = best[j - 1];
            --j;
        }
        best[j] = c;
    }
    if (!best[0].quality)
        return false;
    if (coarse_phase)
        *coarse_phase = atan2(best[0].q, best[0].i);

    const int refinements[] = {0, -100, 100, -200, 200, -300, 300};
    for (size_t i = 0; i < HINT_CANDIDATES && best[i].quality; ++i) {
        const struct sync_candidate *candidate = &best[i];
        if (candidate->energy < peak_energy / 7)
            continue;
        /* Symbols are computed lazily and in stages; each stage is a necessary condition of
         * validate_frame, so the result is unchanged:
         *   1. sync: symbols 0-11, already differentiated in diff[] for this window;
         *   2. BCH group 0 and length (ida_prefix_possible): symbols 35-66 (frame bits 70-133);
         *   3. the rest, only if a refinement passes both.
         * Filtered samples are memoised per candidate and reused from the window when inside it. */
        enum { SYNC_END = SYNC_SYMBOLS, GROUP0_FIRST = 35, GROUP0_END = IDA_PREFIX_SYMBOLS };
        struct complex_sample samples_at[FRAME_SYMBOLS + 1], symbols[FRAME_SYMBOLS];
        bool have_sample[FRAME_SYMBOLS + 1] = {false}, have_symbol[FRAME_SYMBOLS] = {false};
        size_t base = candidate->sample - first;
        for (size_t j = 0; j < SYNC_END; ++j) {
            symbols[j] = diff[base + j * SAMPLES_PER_SYMBOL];
            have_symbol[j] = true;
        }
#define SAMPLE_AT(k)                                                                                                   \
    (have_sample[k]                                                                                                    \
         ? samples_at[k]                                                                                               \
         : (have_sample[k] = true,                                                                                     \
            samples_at[k] = base + (k) * SAMPLES_PER_SYMBOL < span                                                     \
                                ? filtered[base + (k) * SAMPLES_PER_SYMBOL]                                            \
                                : hint_filtered_sample(filter, candidate->sample + (k) * SAMPLES_PER_SYMBOL)))
#define ENSURE_SYMBOLS(from, to)                                                                                       \
    do {                                                                                                               \
        for (size_t j_ = (from); j_ < (to); ++j_)                                                                      \
            if (!have_symbol[j_]) {                                                                                    \
                struct complex_sample a_ = SAMPLE_AT(j_);                                                              \
                struct complex_sample b_ = SAMPLE_AT(j_ + 1);                                                          \
                symbols[j_] = differential_iq(a_, b_);                                                                 \
                have_symbol[j_] = true;                                                                                \
            }                                                                                                          \
    } while (0)
        double estimated = center + remainder(atan2(candidate->q, candidate->i) - center, 2 * pi);
        for (size_t a = 0; a < sizeof refinements / sizeof refinements[0]; ++a) {
            double phase = estimated + refinements[a] * (2 * pi / 25000.0);
            if (fabs(phase - center) > 0.6 * pi)
                continue;
            double re = cos(phase), im = sin(phase);
            for (size_t j = 0; j < SYNC_END; ++j)
                slice_symbol(symbols[j], re, im, result->bits + 2 * j);
            if (sync_errors(result->bits, sync) > 4)
                continue;
            ENSURE_SYMBOLS(GROUP0_FIRST, GROUP0_END);
            for (size_t j = GROUP0_FIRST; j < GROUP0_END; ++j)
                slice_symbol(symbols[j], re, im, result->bits + 2 * j);
            if (!ida_prefix_possible(result->bits, sync))
                continue;
            ENSURE_SYMBOLS(SYNC_END, GROUP0_FIRST);
            ENSURE_SYMBOLS(GROUP0_END, FRAME_SYMBOLS);
            for (size_t j = SYNC_END; j < GROUP0_FIRST; ++j)
                slice_symbol(symbols[j], re, im, result->bits + 2 * j);
            for (size_t j = GROUP0_END; j < FRAME_SYMBOLS; ++j)
                slice_symbol(symbols[j], re, im, result->bits + 2 * j);
#undef ENSURE_SYMBOLS
#undef SAMPLE_AT
            if (validate_frame(candidate, phase, sync, result))
                return true;
        }
    }
    return false;
}

static struct hint_filter centered_filter(const struct fpga_iq_sample *samples, size_t count, const double *taps,
                                          double phase, double *real_taps, double *imag_taps)
{
    for (size_t k = 0; k <= FILTER_RADIUS; ++k) {
        double tap_phase = phase * (double)k / SAMPLES_PER_SYMBOL;
        real_taps[k] = taps[k] * cos(tap_phase);
        imag_taps[k] = taps[k] * sin(tap_phase);
    }
    return (struct hint_filter){.samples = samples, .count = count, .real_taps = real_taps, .imag_taps = imag_taps};
}

static bool recover_shifted_hint(const struct hint_filter *filter, size_t first, size_t last, uint32_t sync,
                                 struct recovered_ida *result)
{
    /* Try both sides of the symbol-rate frequency alias with recentered filters. */
    const double centers[] = {-0.5 * pi, 0.5 * pi, -pi, pi};
    double real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
    struct recovered_ida candidate;
    double best_energy = 0;
    for (size_t i = 0; i < sizeof centers / sizeof centers[0]; ++i) {
        double center = centers[i];
        struct hint_filter shifted =
            centered_filter(filter->samples, filter->count, filter->real_taps, center, real_taps, imag_taps);
        if (try_hint_window(&shifted, first, last, sync, center, NULL, &candidate) &&
            candidate.sync_energy > best_energy) {
            *result = candidate;
            best_energy = candidate.sync_energy;
        }
    }
    return best_energy != 0;
}

static void slice_phase_tracked(const struct complex_sample *symbols, double phase, size_t half_window, char *bits);

/* Hint-window phase tracking (IDA_HINT_DOWNLINK_TRACKED): the wide search's phase-tracked slicer at
 * the best sync fits around a hinted frame start, for frames the plain hint slicer cannot read. A DQPSK lattice
 * test, |mean((d/|d|)^4)| over the frame's differential symbols, gates each fit to TRACK_LATTICE_MIN to
 * TRACK_LATTICE_MAX. The band was measured on captured weak-burst rings: noise
 * scored about 0.07, fits above 0.40 were frames the plain slicer had already read, and the band kept 19
 * of the 20 recoveries while tracking 30-35% of the candidates. The frame's filtered symbols are computed
 * once for the gate and the slicer.
 * With coarse_phase, also returns the sync phase the plain downlink search (try_hint_window,
 * centre 0) would estimate for this window, 0 if it finds no candidate. */
enum { TRACK_CANDIDATES = 3 };
static const double TRACK_LATTICE_MIN = 0.09, TRACK_LATTICE_MAX = 0.40;
static bool track_hint_window(const struct hint_filter *filter, size_t first, size_t last, uint32_t sync, double center,
                              double *coarse_phase, struct recovered_ida *result)
{
    enum { SPAN_MAX = 2 * HINT_RADIUS + SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1 };
    struct complex_sample diff[SPAN_MAX];
    size_t span = last - first + (size_t)SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1;
    for (size_t i = 0; i < span; ++i)
        diff[i] = hint_filtered_sample(filter, first + i);
    for (size_t i = 0; i < span - SAMPLES_PER_SYMBOL; ++i)
        diff[i] = differential(diff[i], diff[i + SAMPLES_PER_SYMBOL]);

    struct sync_candidate best[TRACK_CANDIDATES] = {0}, coarse = {0};
    double peak_energy = 0;
    const double coarse_cos = cos(0.6 * pi), coarse_threshold = sync == UPLINK_SYNC ? 0.74 : 0.78;
    for (size_t i = first; i <= last; ++i) {
        struct sync_candidate c = fit_sync(diff + (i - first), i, sync);
        if (c.energy > peak_energy)
            peak_energy = c.energy;
        if (!c.energy || fabs(c.i) + fabs(c.q) < 0.74 * c.energy * (1 - 1e-9))
            continue;
        double correlation = hypot(c.i, c.q);
        c.quality = correlation / c.energy;
        if (coarse_phase && c.quality >= coarse_threshold && c.i >= coarse_cos * correlation &&
            c.quality > coarse.quality)
            coarse = c;
        if (c.quality < 0.74 || c.quality <= best[TRACK_CANDIDATES - 1].quality)
            continue;
        size_t j = TRACK_CANDIDATES - 1;
        while (j && c.quality > best[j - 1].quality) {
            best[j] = best[j - 1];
            --j;
        }
        best[j] = c;
    }
    if (coarse_phase)
        *coarse_phase = coarse.quality ? atan2(coarse.q, coarse.i) : 0;

    const size_t half_windows[] = {2, 3, 6, 11, 20};
    for (size_t i = 0; i < TRACK_CANDIDATES && best[i].quality; ++i) {
        if (best[i].energy < peak_energy / 7)
            continue;
        struct complex_sample symbols[FRAME_SYMBOLS + 1];
        for (size_t k = 0; k <= FRAME_SYMBOLS; ++k)
            symbols[k] = hint_filtered_sample(filter, best[i].sample + k * SAMPLES_PER_SYMBOL);
        double lattice_i = 0, lattice_q = 0;
        for (size_t k = 1; k <= FRAME_SYMBOLS; ++k) {
            struct complex_sample d = differential_iq(symbols[k - 1], symbols[k]);
            double a = d.i, b = d.q, power = a * a + b * b;
            if (power > 0) {
                double a2 = a * a - b * b, b2 = 2 * a * b;
                lattice_i += (a2 * a2 - b2 * b2) / (power * power);
                lattice_q += 2 * a2 * b2 / (power * power);
            }
        }
        double lattice = hypot(lattice_i, lattice_q) / FRAME_SYMBOLS;
        if (lattice < TRACK_LATTICE_MIN || lattice > TRACK_LATTICE_MAX)
            continue;
        /* One phase refinement: the best recovery per CPU-second in offline tests. */
        double phase = center + remainder(atan2(best[i].q, best[i].i) - center, 2 * pi);
        for (size_t j = 0; j < sizeof half_windows / sizeof half_windows[0]; ++j) {
            slice_phase_tracked(symbols, phase, half_windows[j], result->bits);
            if (validate_frame(&best[i], phase, sync, result) && result->fragment.header >> 17 == 1)
                return true;
        }
    }
    return false;
}

bool recover_ida_hints(const struct fpga_iq_sample *samples, size_t count, const size_t *offsets, size_t hint_count,
                       enum ida_hint_search search, struct recovered_ida *result)
{
    const size_t frame_span = (size_t)FRAME_SYMBOLS * SAMPLES_PER_SYMBOL;
    if (count <= frame_span || !hint_count)
        return false;
    double taps[FILTER_RADIUS + 1];
    matched_filter_taps(taps);
    struct hint_filter filter = {.samples = samples, .count = count, .real_taps = taps};
    for (size_t hint = 0; hint < hint_count; ++hint) {
        size_t offset = offsets[hint];
        if (offset >= count)
            continue;
        /* The hint names the frame-start sample; the differential pair starts one symbol earlier. */
        size_t first = offset > SAMPLES_PER_SYMBOL + HINT_RADIUS ? offset - SAMPLES_PER_SYMBOL - HINT_RADIUS : 0;
        size_t last = offset + HINT_RADIUS - SAMPLES_PER_SYMBOL;
        if (last >= count - frame_span)
            last = count - frame_span - 1;
        if (first > last)
            continue;

        if (search == IDA_HINT_UPLINK) {
            bool centered = try_hint_window(&filter, first, last, UPLINK_SYNC, 0, NULL, result);
            struct recovered_ida shifted;
            if (recover_shifted_hint(&filter, first, last, UPLINK_SYNC, &shifted) &&
                (!centered || shifted.sync_energy > result->sync_energy)) {
                *result = shifted;
                return true;
            }
            if (centered)
                return true;
            continue;
        }

        if (search == IDA_HINT_DOWNLINK_SHIFTED) {
            if (recover_shifted_hint(&filter, first, last, DOWNLINK_SYNC, result))
                return true;
            continue;
        }
        double coarse = 0;
        if (search == IDA_HINT_DOWNLINK_TRACKED) {
            /* The plain search's two windows: centred, then recentred on its coarse UW phase. */
            if (track_hint_window(&filter, first, last, DOWNLINK_SYNC, 0, &coarse, result))
                return true;
            if (fabs(coarse) >= 0.15) {
                double real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
                struct hint_filter recentered = centered_filter(samples, count, taps, coarse, real_taps, imag_taps);
                if (track_hint_window(&recentered, first, last, DOWNLINK_SYNC, coarse, NULL, result))
                    return true;
            }
            continue;
        }
        if (try_hint_window(&filter, first, last, DOWNLINK_SYNC, 0, &coarse, result))
            return true;
        if (fabs(coarse) >= 0.15) {
            double real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
            struct hint_filter recentered = centered_filter(samples, count, taps, coarse, real_taps, imag_taps);
            if (try_hint_window(&recentered, first, last, DOWNLINK_SYNC, 0, NULL, result))
                return true;
        }
        if (search == IDA_HINT_DOWNLINK_WIDE && recover_shifted_hint(&filter, first, last, DOWNLINK_SYNC, result))
            return true;
    }
    return false;
}

/* Ring-alert header: the 48 symbols after the UW hold three 32-bit codewords, codeword c being header symbols
 * 47-c, 44-c, ..., 2-c in that order, two bits each. A codeword is 21 data bits, 10 BCH(31,21)
 * check bits (generator 0x4b7 in this bit order, up to 2 errors corrected) and an even-parity bit,
 * which turns a third error into a rejection. Data: sat 7, beam 6, x, y, z 12 each (two's
 * complement, 4 km), rai 7, unk 2, sb 5. */
enum { IRA_CODEWORDS = 3, IRA_WORD_BITS = 31, IRA_CHECK_BITS = 10, IRA_BCH_GENERATOR = 0x4b7, IRA_MAX_CORRECTED = 2 };

static unsigned ira_syndrome(uint32_t word)
{
    for (int bit = IRA_WORD_BITS - 1; bit >= IRA_CHECK_BITS; --bit) {
        if ((word >> bit) & 1u)
            word ^= (uint32_t)IRA_BCH_GENERATOR << (bit - IRA_CHECK_BITS);
    }
    return (unsigned)word;
}

static uint32_t ira_corrections[1 << IRA_CHECK_BITS];
static pthread_once_t ira_corrections_once = PTHREAD_ONCE_INIT;

static void init_ira_corrections(void)
{
    for (unsigned i = 0; i < IRA_WORD_BITS; ++i) {
        uint32_t first = UINT32_C(1) << i;
        ira_corrections[ira_syndrome(first)] = first;
        for (unsigned j = 0; j < i; ++j)
            ira_corrections[ira_syndrome(first | (UINT32_C(1) << j))] = first | (UINT32_C(1) << j);
    }
}

static unsigned ones(uint32_t word)
{
    unsigned count = 0;
    for (; word; word &= word - 1)
        ++count;
    return count;
}

static int ira_coordinate(uint64_t data, unsigned shift)
{
    int value = (int)((data >> shift) & 0xfff);
    return value >= 0x800 ? value - 0x1000 : value;
}

const char *decode_ira_header(const char *bits, size_t symbols, struct ira_header *header)
{
    if (symbols < IRA_FRAME_SYMBOLS)
        return "truncated";
    pthread_once(&ira_corrections_once, init_ira_corrections);
    uint64_t data = 0;
    for (unsigned c = 0; c < IRA_CODEWORDS; ++c) {
        uint32_t word = 0; /* codeword bits 0-31, bit 0 most significant */
        for (unsigned k = 0; k < 16; ++k) {
            size_t h = 47 - c - 3 * k, at = 2 * (SYNC_SYMBOLS + h);
            word = (word << 2) | (uint32_t)(bits[at] - '0') << 1 | (uint32_t)(bits[at + 1] - '0');
        }
        unsigned parity = word & 1u;
        word >>= 1;
        unsigned syndrome = ira_syndrome(word);
        uint32_t mask = syndrome ? ira_corrections[syndrome] : 0;
        if (syndrome && !mask)
            return "bch";
        unsigned corrected = ones(mask);
        word ^= mask;
        if ((ones(word) + parity) & 1u) {
            if (corrected == 2)
                return "parity"; /* a third error */
            ++corrected;         /* the parity bit itself */
        }
        header->corrected[c] = corrected;
        data = data << 21 | word >> IRA_CHECK_BITS;
    }
    header->sat = (unsigned)(data >> 56) & 0x7f;
    header->beam = (unsigned)(data >> 50) & 0x3f;
    header->x = ira_coordinate(data, 38);
    header->y = ira_coordinate(data, 26);
    header->z = ira_coordinate(data, 14);
    header->rai = (unsigned)(data >> 7) & 0x7f;
    header->unk = (unsigned)(data >> 5) & 3;
    header->sb = (unsigned)data & 0x1f;
    double radius = sqrt((double)header->x * header->x + (double)header->y * header->y + (double)header->z * header->z);
    header->satellite = radius > 1700; /* 4 km units: ~1788 orbit, ~1592 Earth surface */
    /* Plausibility: the ring-alert interval is always 48, and a position is either on
     * the orbit (1787-1789 seen) or on the Earth's surface (1591-1594 seen). Codewords alone pass
     * about one random read in 60 with corrections. */
    if (header->rai != 48)
        return "rai";
    if (header->satellite ? radius < 1770 || radius > 1810 : radius < 1580 || radius > 1605)
        return "position";
    return NULL;
}

/* How far a read got through decode_ira_header. */
static int ira_stage(const char *reject)
{
    static const char *const stages[] = {"truncated", "bch", "parity", "rai", "position"};
    for (int i = 0; i < (int)(sizeof stages / sizeof stages[0]); ++i)
        if (strcmp(reject, stages[i]) == 0)
            return i;
    return 0;
}

/* One frame-start window: try_hint_window's sync fit and thresholds; each fit is sliced for the
 * sync and the header only (never the paging after it) at try_hint_window's phase refinements. The valid read
 * with the fewest corrected bits wins (the first with none ends the search): taking the first valid
 * read accepted miscorrected slices. Without a valid read, the one that got furthest is returned
 * with its reason. The
 * IDA search is left untouched; this duplicates its selection instead of sharing it. */
static bool ira_window(const struct hint_filter *filter, double center, size_t first, size_t last, double *coarse_phase,
                       struct ira_candidate *result)
{
    enum { SPAN_MAX = 2 * HINT_RADIUS + SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1 };
    struct complex_sample diff[SPAN_MAX];
    size_t span = last - first + (size_t)SYNC_SYMBOLS * SAMPLES_PER_SYMBOL + 1;
    for (size_t i = 0; i < span; ++i)
        diff[i] = hint_filtered_sample(filter, first + i);
    for (size_t i = 0; i < span - SAMPLES_PER_SYMBOL; ++i)
        diff[i] = differential(diff[i], diff[i + SAMPLES_PER_SYMBOL]);

    struct sync_candidate best[HINT_CANDIDATES] = {0};
    double peak_energy = 0;
    const double threshold = 0.78, min_cos = cos(0.6 * pi);
    for (size_t i = first; i <= last; ++i) {
        struct sync_candidate c = fit_sync(diff + (i - first), i, DOWNLINK_SYNC);
        if (c.energy > peak_energy)
            peak_energy = c.energy;
        if (!c.energy || fabs(c.i) + fabs(c.q) < threshold * c.energy * (1 - 1e-9))
            continue;
        double correlation = hypot(c.i, c.q);
        if (c.i < min_cos * correlation)
            continue;
        c.quality = correlation / c.energy;
        if (c.quality < threshold || c.quality <= best[HINT_CANDIDATES - 1].quality)
            continue;
        size_t j = HINT_CANDIDATES - 1;
        while (j && c.quality > best[j - 1].quality) {
            best[j] = best[j - 1];
            --j;
        }
        best[j] = c;
    }
    if (coarse_phase)
        *coarse_phase = best[0].quality ? atan2(best[0].q, best[0].i) : 0;

    const int refinements[] = {0, -100, 100, -200, 200, -300, 300};
    bool have_fallback = false, have_valid = false;
    unsigned best_corrected = 0;
    int best_stage = -1;
    struct ira_candidate trial;
    for (size_t i = 0; i < HINT_CANDIDATES && best[i].quality; ++i) {
        const struct sync_candidate *candidate = &best[i];
        if (candidate->energy < peak_energy / 7)
            continue;
        /* Symbol j is the phase step from sample + j symbols to the next symbol. */
        size_t symbols = (filter->count - 1 - candidate->sample) / SAMPLES_PER_SYMBOL;
        if (symbols > IRA_FRAME_SYMBOLS)
            symbols = IRA_FRAME_SYMBOLS;
        struct complex_sample steps[IRA_FRAME_SYMBOLS];
        size_t base = candidate->sample - first;
        for (size_t j = 0; j < SYNC_SYMBOLS; ++j)
            steps[j] = diff[base + j * SAMPLES_PER_SYMBOL];
        struct complex_sample previous =
            hint_filtered_sample(filter, candidate->sample + (size_t)SYNC_SYMBOLS * SAMPLES_PER_SYMBOL);
        for (size_t j = SYNC_SYMBOLS; j < symbols; ++j) {
            struct complex_sample next = hint_filtered_sample(filter, candidate->sample + (j + 1) * SAMPLES_PER_SYMBOL);
            steps[j] = differential_iq(previous, next);
            previous = next;
        }
        double estimated = atan2(candidate->q, candidate->i);
        for (size_t a = 0; a < sizeof refinements / sizeof refinements[0]; ++a) {
            double phase = estimated + refinements[a] * (2 * pi / 25000.0), re = cos(phase), im = sin(phase);
            if (fabs(phase) > 0.6 * pi)
                continue;
            for (size_t j = 0; j < symbols; ++j)
                slice_symbol(steps[j], re, im, trial.bits + 2 * j);
            trial.bits[2 * symbols] = '\0';
            if (sync_errors(trial.bits, DOWNLINK_SYNC) > 4)
                continue;
            trial.symbols = symbols;
            trial.sync_sample = candidate->sample + SAMPLES_PER_SYMBOL;
            trial.sync_energy = candidate->energy;
            trial.residual_hz = (int)lround(phase * 25000.0 / (2 * pi));
            trial.phase = phase;
            trial.filter_center = center;
            trial.has_frame_frequency = false;
            trial.sync_bit_errors = sync_errors(trial.bits, DOWNLINK_SYNC);
            trial.reject = decode_ira_header(trial.bits, symbols, &trial.header);
            if (!trial.reject) {
                const unsigned *c = trial.header.corrected;
                unsigned corrected = c[0] + c[1] + c[2];
                if (!have_valid || corrected < best_corrected) {
                    *result = trial;
                    have_valid = true;
                    best_corrected = corrected;
                    if (!corrected)
                        return true;
                }
            } else if (!have_valid && ira_stage(trial.reject) > best_stage) {
                /* No valid read yet: keep the read that got furthest, for its reason. */
                *result = trial;
                best_stage = ira_stage(trial.reject);
            }
            have_fallback = true;
        }
    }
    return have_fallback;
}

static unsigned ira_corrected(const struct ira_candidate *read)
{
    return read->header.corrected[0] + read->header.corrected[1] + read->header.corrected[2];
}

/* Keep READ in RESULT if it is the better of the two: valid before rejected, then fewer corrected
 * bits, then the read that got further. */
static void keep_better_ira(struct ira_candidate *result, bool *found, const struct ira_candidate *read)
{
    bool better;
    if (!*found)
        better = true;
    else if (!read->reject != !result->reject)
        better = !read->reject;
    else if (!read->reject)
        better = ira_corrected(read) < ira_corrected(result);
    else
        better = ira_stage(read->reject) > ira_stage(result->reject);
    if (better)
        *result = *read;
    *found = true;
}

/* The ring alert's carrier over the whole frame: the UW alone gives 12
 * symbols and a one-symbol phase step, too short for a precise frequency. Non-data-aided, so no
 * symbol after the header is ever decided:
 *   - the matched filter's output at the read's symbol instants, from the first UW symbol to the
 *     frame's end (where the power falls below a fifth of the header's, at most IRA_BURST_SYMBOLS),
 *     derotated by the read's phase step;
 *   - the fourth power (unit amplitude times |z|^2, as Viterbi and Viterbi) removes the QPSK
 *     modulation and leaves a tone at four times the remaining offset;
 *   - that tone's periodogram peak: a coarse grid on the UW and header, then a fine grid on the
 *     whole frame around it and two parabolic steps. When the header span shows a second peak at least
 *     IRA_AMBIGUOUS of the first, more than a main lobe away, both are refined on the frame and the
 *     stronger is kept.
 * The standard deviation: the single-tone Cramer-Rao bound at the tone's measured SNR, scaled and
 * floored to match recorded residuals about each satellite's Doppler curve:
 * sqrt((IRA_CRLB_SCALE * crlb)^2 + IRA_FLOOR_HZ^2). */
enum { IRA_BURST_SYMBOLS = 12 + 432, IRA_END_BLOCK = 8, IRA_COARSE_HALF = 32 };
#define IRA_COARSE_HZ  25.0
#define IRA_LOBE_HZ    110.0
#define IRA_AMBIGUOUS  0.6
#define IRA_CRLB_SCALE 2.2
#define IRA_FLOOR_HZ   1.4

/* |sum y_k e^{-i omega k}|^2 over k < count, at OMEGA = 4 * 2 pi * HZ / 25000 (the fourth power). */
static double ira_tone_power(const struct complex_sample *y, size_t count, double hz)
{
    double omega = 4 * 2 * pi * hz / 25000.0;
    double step_i = cos(omega), step_q = -sin(omega), re = 1, im = 0, sum_i = 0, sum_q = 0;
    for (size_t k = 0; k < count; ++k) {
        sum_i += y[k].i * re - y[k].q * im;
        sum_q += y[k].q * re + y[k].i * im;
        double next = re * step_i - im * step_q;
        im = im * step_i + re * step_q;
        re = next;
    }
    return sum_i * sum_i + sum_q * sum_q;
}

/* The vertex of the parabola through (-DELTA, LEFT), (0, MID), (DELTA, RIGHT), offset from 0; 0 if MID
 * is not a maximum. */
static double ira_vertex(double left, double mid, double right, double delta)
{
    double curvature = left - 2 * mid + right;
    if (curvature >= 0 || mid < left || mid < right)
        return 0;
    return 0.5 * delta * (left - right) / curvature;
}

/* The frame's peak near CENTER_HZ (the coarse peak): a 5 Hz grid over +-50 Hz, its parabola, and one
 * more at 1.5 Hz. (A +-15 Hz grid from an interpolated coarse peak saved a sixth of the cost but moved
 * some estimates by a lobe.) */
static double ira_tone_refine(const struct complex_sample *y, size_t count, double center_hz, double *power)
{
    enum { HALF = 10 };
    double grid[2 * HALF + 1];
    int best = 0;
    for (int g = 0; g <= 2 * HALF; ++g) {
        grid[g] = ira_tone_power(y, count, center_hz + 5.0 * (g - HALF));
        if (grid[g] > grid[best])
            best = g;
    }
    double hz = center_hz + 5.0 * (best - HALF);
    if (best > 0 && best < 2 * HALF)
        hz += ira_vertex(grid[best - 1], grid[best], grid[best + 1], 5);
    double left = ira_tone_power(y, count, hz - 1.5), mid = ira_tone_power(y, count, hz);
    double right = ira_tone_power(y, count, hz + 1.5);
    double step = ira_vertex(left, mid, right, 1.5);
    *power = step != 0 ? ira_tone_power(y, count, hz + step) : mid;
    return hz + step;
}

static void ira_frame_frequency(const struct fpga_iq_sample *samples, size_t count, struct ira_candidate *read)
{
    double taps[FILTER_RADIUS + 1], real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
    matched_filter_taps(taps);
    struct hint_filter filter = {.samples = samples, .count = count, .real_taps = taps};
    if (read->filter_center != 0)
        filter = centered_filter(samples, count, taps, read->filter_center, real_taps, imag_taps);
    size_t start = read->sync_sample - SAMPLES_PER_SYMBOL; /* the first UW symbol's sample */
    size_t available = (count - 1 - start) / SAMPLES_PER_SYMBOL + 1;
    size_t n = available < IRA_BURST_SYMBOLS ? available : IRA_BURST_SYMBOLS;
    if (n < IRA_FRAME_SYMBOLS)
        return;
    struct complex_sample y[IRA_BURST_SYMBOLS];
    double power[IRA_BURST_SYMBOLS];
    double step_i = cos(read->phase), step_q = -sin(read->phase), re = 1, im = 0;
    for (size_t k = 0; k < n; ++k) {
        struct complex_sample z = hint_filtered_sample(&filter, start + k * SAMPLES_PER_SYMBOL);
        double a = z.i * re - z.q * im, b = z.q * re + z.i * im;
        double next = re * step_i - im * step_q;
        im = im * step_i + re * step_q;
        re = next;
        power[k] = a * a + b * b;
        double a2 = a * a - b * b, b2 = 2 * a * b;
        double scale = power[k] > 0 ? 1.0 / power[k] : 0; /* |z|^4 / |z|^2 */
        y[k] = (struct complex_sample){.i = (a2 * a2 - b2 * b2) * scale, .q = 2 * a2 * b2 * scale};
    }
    /* The frame's end: the first block of IRA_END_BLOCK symbols after the header whose mean power is
     * below a fifth of the header's. */
    double header_power = 0;
    for (size_t k = SYNC_SYMBOLS; k < IRA_FRAME_SYMBOLS; ++k)
        header_power += power[k];
    header_power /= IRA_FRAME_SYMBOLS - SYNC_SYMBOLS;
    for (size_t k = IRA_FRAME_SYMBOLS; k + IRA_END_BLOCK <= n; ++k) {
        double block = 0;
        for (size_t j = 0; j < IRA_END_BLOCK; ++j)
            block += power[k + j];
        if (block < 0.2 * header_power * IRA_END_BLOCK) {
            n = k;
            break;
        }
    }
    /* Coarse, on the UW and header (main lobe about 100 Hz each side): the peak, and the strongest
     * grid point more than a main lobe away from it. */
    double coarse[2 * IRA_COARSE_HALF + 1];
    int best = 0;
    for (int g = 0; g <= 2 * IRA_COARSE_HALF; ++g) {
        coarse[g] = ira_tone_power(y, IRA_FRAME_SYMBOLS, (g - IRA_COARSE_HALF) * IRA_COARSE_HZ);
        if (coarse[g] > coarse[best])
            best = g;
    }
    int runner = -1;
    for (int g = 0; g <= 2 * IRA_COARSE_HALF; ++g)
        if (fabs((g - best) * IRA_COARSE_HZ) > IRA_LOBE_HZ && (runner < 0 || coarse[g] > coarse[runner]))
            runner = g;
    double peak;
    double hz = ira_tone_refine(y, n, (best - IRA_COARSE_HALF) * IRA_COARSE_HZ, &peak);
    read->frame_ambiguous = runner >= 0 && coarse[runner] >= IRA_AMBIGUOUS * coarse[best];
    if (read->frame_ambiguous) {
        double other_peak, other = ira_tone_refine(y, n, (runner - IRA_COARSE_HALF) * IRA_COARSE_HZ, &other_peak);
        if (other_peak > peak) {
            hz = other;
            peak = other_peak;
        }
    }
    /* SNR of the fourth-power tone: its amplitude against what is left. */
    double amplitude2 = peak / ((double)n * (double)n), total = 0;
    for (size_t k = 0; k < n; ++k)
        total += y[k].i * y[k].i + y[k].q * y[k].q;
    double noise = total / (double)n - amplitude2;
    double snr = noise > 0 ? amplitude2 / noise : 1e9;
    double nn = (double)n;
    double crlb = sqrt(6 / (snr * nn * (nn * nn - 1))) / 4 * 25000.0 / (2 * pi);
    read->has_frame_frequency = true;
    read->frame_residual_hz = read->phase * 25000.0 / (2 * pi) + hz;
    read->frame_crlb_hz = crlb;
    read->frame_sigma_hz = hypot(IRA_CRLB_SCALE * crlb, IRA_FLOOR_HZ);
    read->frame_symbols = n;
}

bool recover_ira(const struct fpga_iq_sample *samples, size_t count, const size_t *offsets, size_t hint_count,
                 struct ira_candidate *result)
{
    const size_t sync_span = (size_t)SYNC_SYMBOLS * SAMPLES_PER_SYMBOL;
    if (count <= sync_span + SAMPLES_PER_SYMBOL)
        return false;
    double taps[FILTER_RADIUS + 1];
    matched_filter_taps(taps);
    struct hint_filter filter = {.samples = samples, .count = count, .real_taps = taps};
    bool found = false;
    for (size_t hint = 0; hint < hint_count; ++hint) {
        size_t offset = offsets[hint];
        if (offset >= count)
            continue;
        /* recover_ida_hints' window, clamped only so the whole sync pattern fits. */
        size_t first = offset > SAMPLES_PER_SYMBOL + HINT_RADIUS ? offset - SAMPLES_PER_SYMBOL - HINT_RADIUS : 0;
        size_t last = offset + HINT_RADIUS - SAMPLES_PER_SYMBOL;
        if (last + sync_span >= count)
            last = count - sync_span - 1;
        if (first > last)
            continue;
        /* As the plain search: centred, then through the filter recentred on the coarse UW phase
         * when that is 0.15 rad per symbol (about 600 Hz) or more. A clean header ends the search. */
        double coarse = 0;
        struct ira_candidate read;
        if (ira_window(&filter, 0, first, last, &coarse, &read)) {
            keep_better_ira(result, &found, &read);
            if (!result->reject && !ira_corrected(result))
                break;
        }
        if (fabs(coarse) >= 0.15) {
            double real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
            struct hint_filter recentered = centered_filter(samples, count, taps, coarse, real_taps, imag_taps);
            if (ira_window(&recentered, coarse, first, last, NULL, &read)) {
                keep_better_ira(result, &found, &read);
                if (!result->reject && !ira_corrected(result))
                    break;
            }
        }
    }
    /* At most two corrected bits per codeword (the BCH code's limit; the parity bit rejects a third).
     * With the parity bit a codeword then needs four errors to be accepted wrongly. Two-bit decodes
     * count as corrected, so the feed sends them only once another decode corroborates them. */
    if (found && !result->reject) {
        for (unsigned c = 0; c < IRA_CODEWORDS; ++c)
            if (result->header.corrected[c] > IRA_MAX_CORRECTED)
                result->reject = "corrections";
    }
    if (found && !result->reject)
        ira_frame_frequency(samples, count, result);
    return found;
}

enum { WIDE_CANDIDATES = 24, FRAME_SPAN = FRAME_SYMBOLS * SAMPLES_PER_SYMBOL };

static void slice_phase_tracked(const struct complex_sample *symbols, double phase, size_t half_window, char *bits)
{
    struct complex_sample rotated[FRAME_SYMBOLS + 1], fourth[FRAME_SYMBOLS + 1];
    double step_i = cos(phase), step_q = -sin(phase), re = 1, im = 0;
    for (size_t i = 0; i <= FRAME_SYMBOLS; ++i) {
        const struct complex_sample z = symbols[i];
        rotated[i] = (struct complex_sample){.i = z.i * re - z.q * im, .q = z.q * re + z.i * im};
        double next_re = re * step_i - im * step_q;
        im = im * step_i + re * step_q;
        re = next_re;

        /* The fourth power removes QPSK modulation. Weight the average by amplitude. */
        double a = rotated[i].i, b = rotated[i].q;
        double power = a * a + b * b;
        double a2 = a * a - b * b, b2 = 2 * a * b;
        double scale = power > 0 ? 1.0 / (power * sqrt(power)) : 0;
        fourth[i] = (struct complex_sample){.i = (a2 * a2 - b2 * b2) * scale, .q = 2 * a2 * b2 * scale};
    }

    double sum_i = 0, sum_q = 0;
    for (size_t i = 0; i <= half_window; ++i) {
        sum_i += fourth[i].i;
        sum_q += fourth[i].q;
    }
    double last_phase = 0, tracked = 0;
    long last_quadrant = 0;
    const unsigned dibits[] = {0, 2, 3, 1};
    for (size_t i = 0; i <= FRAME_SYMBOLS; ++i) {
        double wrapped = atan2(sum_q, sum_i);
        tracked += remainder(wrapped - last_phase, 2 * pi);
        last_phase = wrapped;
        long quadrant = lround((atan2(rotated[i].q, rotated[i].i) - tracked / 4) * (2 / pi));
        if (i) {
            unsigned pair = dibits[(unsigned)(quadrant - last_quadrant) & 3u];
            bits[2 * (i - 1)] = (char)('0' + (pair >> 1));
            bits[2 * (i - 1) + 1] = (char)('0' + (pair & 1));
        }
        last_quadrant = quadrant;
        if (i >= half_window) {
            sum_i -= fourth[i - half_window].i;
            sum_q -= fourth[i - half_window].q;
        }
        if (i + half_window < FRAME_SYMBOLS) {
            sum_i += fourth[i + half_window + 1].i;
            sum_q += fourth[i + half_window + 1].q;
        }
    }
}

static bool track_candidate(const struct hint_filter *filter, const struct sync_candidate *c, double estimated,
                            uint32_t sync, struct recovered_ida *result)
{
    struct complex_sample symbols[FRAME_SYMBOLS + 1];
    for (size_t i = 0; i <= FRAME_SYMBOLS; ++i)
        symbols[i] = hint_filtered_sample(filter, c->sample + i * SAMPLES_PER_SYMBOL);
    const size_t half_windows[] = {2, 3, 6, 11, 20};
    const int refinements[] = {0, -150, 150, -300, 300, -550, 550};
    for (size_t i = 0; i < sizeof refinements / sizeof refinements[0]; ++i) {
        double phase = estimated + refinements[i] * (2 * pi / 25000.0);
        for (size_t j = 0; j < sizeof half_windows / sizeof half_windows[0]; ++j) {
            slice_phase_tracked(symbols, phase, half_windows[j], result->bits);
            if (validate_frame(c, phase, sync, result) && result->fragment.header >> 17 == 1)
                return true;
        }
    }
    return false;
}

static bool search_filtered_burst(const struct complex_sample *diff, size_t starts, uint32_t sync, double center,
                                  const struct hint_filter *filter, struct recovered_ida *result)
{
    /* Retain one timing peak per nearby group so a strong UW cannot occupy the entire list. */
    struct sync_candidate best[WIDE_CANDIDATES] = {0};
    double peak_energy = 0;
    double center_i = cos(center), center_q = sin(center);
    const double min_cos = cos(0.4 * pi);
    for (size_t start = 0; start < starts; ++start) {
        struct sync_candidate c = fit_sync(diff + start, start, sync);
        if (c.energy > peak_energy)
            peak_energy = c.energy;
        double correlation2 = c.i * c.i + c.q * c.q;
        double in_band = c.i * center_i + c.q * center_q;
        if (!c.energy || in_band <= 0 || in_band * in_band < min_cos * min_cos * correlation2 ||
            correlation2 < 0.74 * 0.74 * c.energy * c.energy)
            continue;
        /* Prefer a coherent UW with power over peaks in quiet tails. */
        c.quality = correlation2 / c.energy;
        size_t place = WIDE_CANDIDATES;
        for (size_t i = 0; i < WIDE_CANDIDATES; ++i) {
            if (!best[i].quality || start - best[i].sample < SAMPLES_PER_SYMBOL) {
                place = i;
                break;
            }
            if (place == WIDE_CANDIDATES || best[i].quality < best[place].quality)
                place = i;
        }
        if (c.quality > best[place].quality)
            best[place] = c;
    }

    const int refinements[] = {0, -100, 100, -200, 200, -350, 350, -550, 550, -800, 800};
    bool found = false;
    for (size_t i = 0; i < WIDE_CANDIDATES; ++i) {
        const struct sync_candidate *peak = &best[i];
        if (!peak->quality || peak->energy < peak_energy / 12 || (found && peak->energy <= result->sync_energy))
            continue;
        size_t first = peak->sample > 3 ? peak->sample - 3 : 0;
        size_t last = peak->sample + 3 < starts ? peak->sample + 3 : starts - 1;
        for (size_t start = first; start <= last; ++start) {
            struct sync_candidate c = fit_sync(diff + start, start, sync);
            double estimated = center + remainder(atan2(c.q, c.i) - center, 2 * pi);
            struct recovered_ida candidate;
            for (size_t j = 0; j < sizeof refinements / sizeof refinements[0]; ++j) {
                double phase = estimated + refinements[j] * (2 * pi / 25000.0);
                double re = cos(phase), im = sin(phase);
                for (size_t k = 0; k < FRAME_SYMBOLS; ++k)
                    slice_symbol(diff[start + k * SAMPLES_PER_SYMBOL], re, im, candidate.bits + 2 * k);
                if (validate_frame(&c, phase, sync, &candidate) && candidate.fragment.header >> 17 == 1) {
                    if (!found || candidate.sync_energy > result->sync_energy)
                        *result = candidate;
                    found = true;
                    break;
                }
            }
        }
    }
    if (found)
        return true;
    for (size_t i = 0; i < WIDE_CANDIDATES; ++i) {
        const struct sync_candidate *peak = &best[i];
        if (!peak->quality || peak->energy < peak_energy / 8)
            continue;
        size_t first = peak->sample > 3 ? peak->sample - 3 : 0;
        size_t last = peak->sample + 3 < starts ? peak->sample + 3 : starts - 1;
        for (size_t start = first; start <= last; ++start) {
            struct sync_candidate c = fit_sync(diff + start, start, sync);
            if (c.i * c.i + c.q * c.q < 0.84 * 0.84 * c.energy * c.energy)
                continue;
            double estimated = center + remainder(atan2(c.q, c.i) - center, 2 * pi);
            struct recovered_ida candidate;
            if (track_candidate(filter, &c, estimated, sync, &candidate) &&
                (!found || candidate.sync_energy > result->sync_energy)) {
                *result = candidate;
                found = true;
            }
        }
    }
    return found;
}

bool recover_ida_wide(const struct fpga_iq_sample *samples, size_t count, bool allow_uplink,
                      struct recovered_ida *result, bool *uplink)
{
    if (count <= FRAME_SPAN)
        return false;
    struct complex_sample *diff = malloc(count * sizeof *diff);
    if (!diff)
        return false;
    double taps[FILTER_RADIUS + 1], real_taps[FILTER_RADIUS + 1], imag_taps[FILTER_RADIUS + 1];
    matched_filter_taps(taps);
    const double centers[] = {0, -0.5 * pi, 0.5 * pi, -pi, pi, -1.5 * pi, 1.5 * pi};
    const uint32_t syncs[] = {DOWNLINK_SYNC, UPLINK_SYNC};
    bool found = false;
    for (size_t band = 0; band < sizeof centers / sizeof centers[0]; ++band) {
        double center = centers[band];
        struct hint_filter filter = center == 0
                                        ? (struct hint_filter){.samples = samples, .count = count, .real_taps = taps}
                                        : centered_filter(samples, count, taps, center, real_taps, imag_taps);
        for (size_t i = 0; i < count; ++i)
            diff[i] = hint_filtered_sample(&filter, i);
        for (size_t i = 0; i < count - SAMPLES_PER_SYMBOL; ++i)
            diff[i] = differential(diff[i], diff[i + SAMPLES_PER_SYMBOL]);
        for (size_t direction = 0; direction < (allow_uplink ? 2u : 1u); ++direction) {
            struct recovered_ida candidate;
            if (search_filtered_burst(diff, count - FRAME_SPAN, syncs[direction], center, &filter, &candidate) &&
                (!found || candidate.sync_energy > result->sync_energy)) {
                *result = candidate;
                *uplink = direction == 1;
                found = true;
            }
        }
    }
    free(diff);
    return found;
}

int print_downlink_ida(const char *bits)
{
    struct ida_fragment fragment;
    if (!downlink_ida_fragment(bits, &fragment)) {
        fputs("decode-ida: unsupported frame or IDA checksum mismatch\n", stderr);
        return EXIT_FAILURE;
    }
    printf("{\"kind\":\"ida_fragment\",\"sequence\":%u,\"continuation\":%s,\"payload_hex\":\"", fragment.sequence,
           fragment.continuation ? "true" : "false");
    for (size_t i = 0; i < fragment.length; ++i)
        printf("%02x", (unsigned)fragment.payload[i]);
    fputs("\",\"crc_ok\":true}\n", stdout);
    return fflush(stdout) == EOF ? EXIT_FAILURE : EXIT_SUCCESS;
}

enum {
    SBD_PREFIX = 0x01,
    ACARS_STX = 0x02,
    ACARS_ETX = 0x03,
    ACARS_ETB = 0x17,
    ACARS_DEL = 0x7f,
    MODE_BYTE = 1,
    LABEL_BYTE = 10,
    BLOCK_ID_BYTE = 12,
    STX_BYTE = 13,
    TEXT_BYTE = 14,
    MAX_INPUT_BYTES = 4096,
};

enum acars_result { ACARS_REJECTED, ACARS_PENDING, ACARS_EMITTED };

static int hex_digit(char c)
{
    if ('0' <= c && c <= '9')
        return c - '0';
    if ('a' <= c && c <= 'f')
        return c - 'a' + 10;
    if ('A' <= c && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static uint16_t acars_crc(const uint8_t *bytes, size_t length)
{
    uint16_t crc = 0;
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc >> 1) ^ ((crc & 1) ? 0x8408u : 0));
    }
    return crc;
}

static bool odd_parity(uint8_t byte)
{
    unsigned parity = byte;
    parity ^= parity >> 4;
    parity ^= parity >> 2;
    parity ^= parity >> 1;
    return (parity & 1) != 0;
}

static void write_acars_string(FILE *out, const char *bytes, size_t length)
{
    fputc('"', out);
    for (size_t i = 0; i < length; ++i) {
        unsigned value = (unsigned char)bytes[i];
        if (value < 0x20 || value >= 0x7f) {
            fprintf(out, "\\u%04x", value);
        } else {
            if (value == '"' || value == '\\')
                fputc('\\', out);
            fputc((int)value, out);
        }
    }
    fputc('"', out);
}

struct acars_origin {
    uint64_t sync_index;
    uint32_t first_burst;
    uint32_t last_burst;
    uint32_t lo_hz;
    double carrier_offset_hz;
    bool uplink;
    double level_db; /* relative signal level of the first fragment (feed only) */
    bool has_header; /* the optional 8-byte Iridium prefix, for the feed's "header" */
    uint8_t header[8];
    uint8_t time_quality; /* as struct ida_origin */
    int64_t rx_time_ns;
};

/*
 * Multi-block ACARS assembly (ETB / "more").
 *
 * Only validated blocks reach this layer (parity and BCS checked per block), at
 * message rate. Blocks are chained per direction, address and label while their
 * block IDs are consecutive; ETX completes a chain. A chain that breaks (gap,
 * conflicting retransmission, block limit), times out, crosses a capture epoch
 * or is still open at the end of input is emitted as an incomplete event.
 * Memory is bounded and allocated on the first ETB block.
 */
enum {
    ACARS_CHAIN_SLOTS = 16,
    ACARS_CHAIN_BLOCKS = 16,
    ACARS_BLOCK_BYTES = 256,
    ACARS_ADDRESS_BYTE = 2,
    ACARS_KEY_BYTES = 7 + 2 + 3, /* address, label, air-to-ground message number */
};
#define ACARS_TICKS_PER_SECOND UINT64_C(12500000)
/* Observed continuation spacing is 13-22 s; allow several retransmission cycles. */
#define ACARS_CHAIN_TIMEOUT_TICKS (UINT64_C(90) * ACARS_TICKS_PER_SECOND)

struct acars_block {
    const uint8_t *wire; /* SOH through DEL, already validated */
    size_t length;
    struct acars_origin origin;
    bool has_origin;
};

enum acars_chain_state { CHAIN_FREE, CHAIN_OPEN, CHAIN_CLOSED };

struct acars_chain {
    enum acars_chain_state state;
    bool uplink, leading_gap, has_epoch, has_ticks;
    uint32_t epoch;
    uint64_t last_ticks;
    uint64_t opened; /* allocation order, for eviction */
    uint8_t key[ACARS_KEY_BYTES];
    unsigned count;
    struct acars_block blocks[ACARS_CHAIN_BLOCKS];
    uint8_t storage[ACARS_CHAIN_BLOCKS][ACARS_BLOCK_BYTES];
};

struct acars_assembler {
    struct acars_chain chains[ACARS_CHAIN_SLOTS];
    const struct acars_sink *sink;
    uint64_t serial;
    unsigned open;
};

enum acars_event_kind { ACARS_EVENT_SINGLE, ACARS_EVENT_COMPLETE, ACARS_EVENT_INCOMPLETE };

static size_t acars_terminator(size_t length)
{
    return length - 4;
}

/* Envelope, parity and BCS checks of one block. Returns NULL if valid, else the diagnostic. */
static const char *check_acars_block(const uint8_t *wire, size_t length, bool allow_etb)
{
    if (length < STX_BYTE + 4 || length > MAX_INPUT_BYTES)
        return "decode-sbd: incomplete ACARS payload";
    size_t terminator = acars_terminator(length);
    unsigned end = wire[terminator] & 0x7f;
    bool acknowledgment =
        terminator == STX_BYTE && (wire[LABEL_BYTE] & 0x7f) == '_' && (wire[LABEL_BYTE + 1] & 0x7f) == ACARS_DEL;
    if (wire[0] != SBD_PREFIX || (wire[MODE_BYTE] & 0x7f) != '2' ||
        (!acknowledgment && (terminator < TEXT_BYTE || (wire[STX_BYTE] & 0x7f) != ACARS_STX)) ||
        (end != ACARS_ETX && !(allow_etb && !acknowledgment && end == ACARS_ETB)) || wire[length - 1] != ACARS_DEL)
        return "decode-sbd: unsupported ACARS envelope";
    for (size_t i = MODE_BYTE; i <= terminator; ++i) {
        if (!odd_parity(wire[i]))
            return "decode-sbd: ACARS character parity failure";
    }
    uint16_t expected = (uint16_t)(wire[terminator + 1] | (unsigned)wire[terminator + 2] << 8);
    if (acars_crc(wire + MODE_BYTE, terminator - MODE_BYTE + 1) != expected)
        return "decode-sbd: ACARS checksum mismatch";
    return NULL;
}

static bool validate_acars_block(const uint8_t *wire, size_t length, bool allow_etb)
{
    const char *problem = check_acars_block(wire, length, allow_etb);
    if (problem) {
        fputs(problem, stderr);
        fputc('\n', stderr);
    }
    return !problem;
}

static struct timeval acars_capture_time(const struct acars_block *block)
{
    uint64_t ticks = block->has_origin ? block->origin.sync_index : 0;
    return (struct timeval){
        .tv_sec = (time_t)(ticks / ACARS_TICKS_PER_SECOND),
        .tv_usec = (suseconds_t)((ticks % ACARS_TICKS_PER_SECOND) * 1000000 / ACARS_TICKS_PER_SECOND),
    };
}

static la_msg_dir acars_direction(bool uplink)
{
    /* Iridium downlink carries ground-to-air ACARS; Iridium uplink carries air-to-ground. */
    return uplink ? LA_MSG_DIR_AIR2GND : LA_MSG_DIR_GND2AIR;
}

static const la_acars_msg *validated_acars(la_proto_node *root)
{
    la_proto_node *node = root ? la_proto_tree_find_acars(root) : NULL;
    const la_acars_msg *acars = node ? node->data : NULL;
    return acars && !acars->err && acars->crc_ok ? acars : NULL;
}

/* Parse every block alone; the merged text of a chain is the concatenation of these texts. */
static la_proto_node *parse_block(const struct acars_block *block, bool uplink)
{
    return la_acars_parse(block->wire + MODE_BYTE, (int)(block->length - MODE_BYTE), acars_direction(uplink));
}

/*
 * Feed an already ordered and validated chain to a private libacars context, for its application tree.
 * STATUSES receives libacars' reassembly status after each block. Returns the tree of the last block
 * (NULL if libacars cannot be configured or allocate, with every status LA_REASM_UNKNOWN); the caller checks for
 * LA_REASM_COMPLETE.
 */
static la_proto_node *reassemble_chain(const struct acars_block *blocks, unsigned count, bool uplink,
                                       la_reasm_status statuses[])
{
    for (unsigned i = 0; i < count; ++i)
        statuses[i] = LA_REASM_UNKNOWN; /* what the caller reports if reassembly cannot start */
    static bool configured;
    if (!configured) {
        if (!la_config_set_int("acars_bearer", LA_ACARS_BEARER_SATCOM))
            return NULL;
        configured = true;
    }
    la_reasm_ctx *context = la_reasm_ctx_new();
    if (!context)
        return NULL;
    /* One timestamp for the whole chain: our assembler already enforced the timeout. */
    struct timeval when = acars_capture_time(&blocks[count - 1]);
    la_proto_node *root = NULL;
    for (unsigned i = 0; i < count; ++i) {
        la_proto_tree_destroy(root);
        root = la_acars_parse_and_reassemble(blocks[i].wire + MODE_BYTE, (int)(blocks[i].length - MODE_BYTE),
                                             acars_direction(uplink), context, when);
        const la_acars_msg *acars = validated_acars(root);
        statuses[i] = acars ? acars->reasm_status : LA_REASM_UNKNOWN;
    }
    la_reasm_ctx_destroy(context);
    return root;
}

/*
 * libacars would not reassemble a chain our assembler validated (its sequence rules are stricter:
 * libacars reassembly.c and acars.c). Turn NODE, the last block's ACARS tree, into the tree it would
 * have produced: the joined text, and the application layer decoded from that text. Returns false,
 * with NODE unchanged, if that cannot be done.
 */
static bool tree_from_joined_text(la_proto_node *node, const char *joined, bool uplink, la_reasm_status status)
{
    char *text = node && la_proto_tree_find_acars(node) == node ? strdup(joined) : NULL;
    if (!text)
        return false;
    la_acars_msg *acars = node->data;
    free(acars->txt);
    acars->txt = text;
    acars->reasm_status = status;
    la_proto_tree_destroy(node->next);
    node->next = text[0] ? la_acars_decode_apps(acars->label, text, acars_direction(uplink)) : NULL;
    return true;
}

static void format_utc_now(char *out, size_t size)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    struct tm utc;
    time_t seconds = now.tv_sec;
    gmtime_r(&seconds, &utc);
    snprintf(out, size, "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ", utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
             utc.tm_hour, utc.tm_min, utc.tm_sec, (long)(now.tv_usec / 1000));
}

/* The warning for a refused chain, with what is needed to find its event later. */
static void warn_refused_chain(const struct acars_block *blocks, unsigned count, bool uplink, bool leading_gap,
                               uint64_t event_id, const la_acars_msg *header, const la_reasm_status statuses[])
{
    char now[64];
    format_utc_now(now, sizeof now);
    fprintf(stderr,
            "decode-sbd: libacars reassembly disagrees with the block chain; application decoded from "
            "the joined text: time=%s event=sbd-%016" PRIx64 " direction=%s reg=%s label=%s blocks=",
            now, event_id, uplink ? "uplink" : "downlink", header->reg, header->label);
    for (unsigned i = 0; i < count; ++i) {
        char id = (char)(blocks[i].wire[BLOCK_ID_BYTE] & 0x7f);
        fputc(id >= 0x20 && id < 0x7f ? id : '?', stderr);
    }
    fprintf(stderr, " leading_gap=%d libacars=\"", leading_gap ? 1 : 0);
    for (unsigned i = 0; i < count; ++i)
        fprintf(stderr, "%s%s", i ? "," : "", la_reasm_status_name_get(statuses[i]));
    fputc('"', stderr);
    if (blocks[0].has_origin)
        fprintf(stderr, " sync_sample_index=%" PRIu64, blocks[0].origin.sync_index);
    fputc('\n', stderr);
}

static void hash_bytes(uint64_t *id, const uint8_t *bytes, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        *id ^= bytes[i];
        *id *= UINT64_C(1099511628211);
    }
}

static void write_assembly(FILE *out, enum acars_event_kind kind, const struct acars_block *blocks,
                           const size_t *text_lengths, unsigned count, bool leading_gap, const char *reason,
                           const la_reasm_status *refused)
{
    fprintf(out, ",\"assembly\":{\"status\":\"%s\",\"blocks\":[",
            kind == ACARS_EVENT_INCOMPLETE ? "incomplete" : "complete");
    for (unsigned i = 0; i < count; ++i) {
        if (i)
            fputc(',', out);
        char id = (char)(blocks[i].wire[BLOCK_ID_BYTE] & 0x7f);
        write_acars_string(out, &id, 1);
    }
    fputs("],\"block_text_lengths\":[", out);
    for (unsigned i = 0; i < count; ++i)
        fprintf(out, "%s%zu", i ? "," : "", text_lengths[i]);
    fprintf(out, "],\"final_block_received\":%s,\"leading_blocks_possibly_missing\":%s",
            kind == ACARS_EVENT_INCOMPLETE ? "false" : "true", leading_gap ? "true" : "false");
    if (reason)
        fprintf(out, ",\"reason\":\"%s\"", reason);
    if (refused) {
        /* libacars refused the chain; the application tree comes from the joined text. */
        fputs(",\"libacars_reassembly\":[", out);
        for (unsigned i = 0; i < count; ++i)
            fprintf(out, "%s\"%s\"", i ? "," : "", la_reasm_status_name_get(refused[i]));
        fputc(']', out);
    }
    fputc('}', out);
}

/*
 * Emit one event for COUNT validated blocks. A single block keeps the original
 * output exactly; chains add an "assembly" object.
 */
static enum acars_result emit_acars_event(struct sbd_reassembly *state, const struct acars_sink *sink,
                                          const uint32_t *epoch, const struct acars_block *blocks, unsigned count,
                                          bool uplink, enum acars_event_kind kind, bool leading_gap, const char *reason)
{
    la_proto_node *parts[ACARS_CHAIN_BLOCKS] = {0};
    size_t text_lengths[ACARS_CHAIN_BLOCKS] = {0};
    la_proto_node *root = NULL;
    const la_acars_msg *acars = NULL;
    char *joined = NULL;
    enum acars_result result = ACARS_REJECTED;
    bool chained = kind != ACARS_EVENT_SINGLE || leading_gap;

    if (!count || count > ACARS_CHAIN_BLOCKS)
        goto done;
    const char *texts[ACARS_CHAIN_BLOCKS];
    size_t joined_length = 0;
    for (unsigned i = 0; i < count; ++i) {
        parts[i] = parse_block(&blocks[i], uplink);
        const la_acars_msg *part = validated_acars(parts[i]);
        if (!part) {
            fputs("decode-sbd: libacars did not validate the block\n", stderr);
            goto done;
        }
        texts[i] = part->txt ? part->txt : "";
        text_lengths[i] = strlen(texts[i]);
        joined_length += text_lengths[i];
    }
    joined = malloc(joined_length + 1);
    if (!joined)
        goto done;
    joined_length = 0;
    for (unsigned i = 0; i < count; ++i) {
        memcpy(joined + joined_length, texts[i], text_lengths[i]);
        joined_length += text_lengths[i];
    }
    joined[joined_length] = '\0';
    /* The last block's message; it stays valid while parts[] or root holds its tree. */
    const la_acars_msg *last_part = validated_acars(parts[count - 1]);
    if (!last_part)
        goto done;

    uint64_t id = UINT64_C(14695981039346656037);
    for (unsigned i = 0; i < count; ++i)
        hash_bytes(&id, blocks[i].wire, blocks[i].length);

    la_reasm_status statuses[ACARS_CHAIN_BLOCKS];
    bool refused = false;
    if (kind == ACARS_EVENT_COMPLETE && count > 1) {
        root = reassemble_chain(blocks, count, uplink, statuses);
        acars = validated_acars(root);
        if (!acars || acars->reasm_status != LA_REASM_COMPLETE || strcmp(acars->txt ? acars->txt : "", joined) != 0) {
            /* Keep the chain; the application tree is decoded from the joined text instead. */
            refused = true;
            warn_refused_chain(blocks, count, uplink, leading_gap, id, last_part, statuses);
            if (state)
                ++state->acars_formatter_mismatches;
            la_reasm_status last = acars ? acars->reasm_status : statuses[count - 1];
            la_proto_tree_destroy(root);
            root = NULL;
            acars = NULL;
            if (tree_from_joined_text(parts[count - 1], joined, uplink, last)) {
                root = parts[count - 1];
                parts[count - 1] = NULL;
                acars = validated_acars(root);
            }
        }
    } else if (kind != ACARS_EVENT_INCOMPLETE) {
        root = parts[count - 1];
        parts[count - 1] = NULL;
        acars = validated_acars(root);
        /* As a reassembling decoder reports a final block that opened no chain. */
        if (acars)
            ((la_acars_msg *)acars)->reasm_status = LA_REASM_SKIPPED;
    }
    /* Header fields: the merged message for a complete chain, else the last block received. */
    const la_acars_msg *header = acars ? acars : last_part;
    const char *text = acars && acars->txt ? acars->txt : joined;
    size_t text_length = text == joined ? joined_length : strlen(text);

    la_vstring *json = root ? la_proto_tree_format_json(NULL, root) : NULL;
    if (root && !json) {
        fputs("decode-sbd: could not format the application tree\n", stderr);
        goto done;
    }

    char *encoded = NULL;
    size_t encoded_length = 0;
    FILE *out = sink ? open_memstream(&encoded, &encoded_length) : stdout;
    if (!out) {
        if (json)
            la_vstring_destroy(json, true);
        goto done;
    }
    fprintf(out,
            "{\"schema_version\":1,\"event_id\":\"sbd-%016" PRIx64 "\",\"kind\":\"acars\","
            "\"source\":\"iridium_sbd\",\"direction\":\"%s\",\"capture_epoch\":",
            id, uplink ? "uplink" : "downlink");
    if (epoch)
        fprintf(out, "%" PRIu32, *epoch);
    else
        fputs("null", out);
    /* Receive time: the first block's, from the PPS clock; without one, unanchored as before. */
    const struct acars_origin *timed = blocks[0].has_origin && blocks[0].origin.time_quality ? &blocks[0].origin : NULL;
    if (timed) {
        char utc[40];
        pps_format_utc(timed->rx_time_ns, utc, sizeof utc);
        fprintf(out, ",\"rx_time_utc\":\"%s\",\"report_time_utc\":null,\"time_quality\":\"%s\"", utc,
                pps_quality_name((enum pps_quality)timed->time_quality));
    } else {
        fputs(",\"rx_time_utc\":null,\"report_time_utc\":null,\"time_quality\":\"unanchored\"", out);
    }
    fprintf(out, ",\"integrity\":\"%s\",\"aircraft_registration\":",
            kind == ACARS_EVENT_INCOMPLETE ? "incomplete" : "validated");
    write_acars_string(out, header->reg, strlen(header->reg));
    fputs(",\"label\":", out);
    write_acars_string(out, header->label, strlen(header->label));
    fputs(",\"content\":{\"mode\":", out);
    write_acars_string(out, &header->mode, 1);
    fputs(",\"block_id\":", out);
    write_acars_string(out, &header->block_id, 1);
    fputs(",\"ack\":", out);
    write_acars_string(out, &header->ack, 1);
    fputs(",\"text\":", out);
    write_acars_string(out, text, text_length);
    if (chained && header->sublabel[0]) {
        fputs(",\"sublabel\":", out);
        write_acars_string(out, header->sublabel, strlen(header->sublabel));
    }
    fputc('}', out);
    if (chained)
        write_assembly(out, kind, blocks, text_lengths, count, leading_gap, reason, refused ? statuses : NULL);
    if (blocks[0].has_origin) {
        const struct acars_origin *first = &blocks[0].origin;
        fprintf(out, ",\"source_bursts\":[%" PRIu32 ",%" PRIu32 "],\"sync_sample_index\":%" PRIu64, first->first_burst,
                blocks[count - 1].origin.last_burst, first->sync_index);
        if (first->lo_hz)
            fprintf(out, ",\"frequency_hz_estimate\":%.0f", first->lo_hz + first->carrier_offset_hz);
    }
    char summary[64] = "";
    if (json) {
        /* Status-file summary: the ARINC 622 message type, when libacars decoded one. */
        const char *type = strstr(json->str, "\"msg_type\":\"");
        if (type) {
            type += 12;
            size_t length = strcspn(type, "\"");
            snprintf(summary, sizeof summary, "%.*s", (int)(length < sizeof summary - 1 ? length : sizeof summary - 1),
                     type);
        }
        fprintf(out, ",\"application\":%s", json->str);
        if (state && state->feeder && blocks[0].has_origin) {
            const struct acars_origin *first = &blocks[0].origin;
            feeder_application(state->feeder, json->str, first->lo_hz + first->carrier_offset_hz, first->level_db);
        }
        la_vstring_destroy(json, true);
    } else if (kind == ACARS_EVENT_INCOMPLETE && state && state->feeder && blocks[0].has_origin) {
        /* The application feed carries incomplete chains too: the joined text, its reassembly "in
         * progress". The event above keeps "integrity":"incomplete" and has no application tree. */
        la_vstring *partial = tree_from_joined_text(parts[count - 1], joined, uplink, LA_REASM_IN_PROGRESS)
                                  ? la_proto_tree_format_json(NULL, parts[count - 1])
                                  : NULL;
        if (partial) {
            const struct acars_origin *first = &blocks[0].origin;
            feeder_application(state->feeder, partial->str, first->lo_hz + first->carrier_offset_hz, first->level_db);
            la_vstring_destroy(partial, true);
        }
    }
    fputs("}\n", out);
    if (!sink) {
        result = fflush(out) == EOF || ferror(out) ? ACARS_REJECTED : ACARS_EMITTED;
    } else {
        bool failed = ferror(out) != 0;
        if (fclose(out) == EOF || failed) {
            free(encoded);
            goto done;
        }
        sink->enqueue(sink->context, encoded, encoded_length);
        free(encoded);
        result = ACARS_EMITTED;
    }
    if (result == ACARS_EMITTED && state && state->status) {
        struct status_event event = {
            .uplink = uplink, .incomplete = kind == ACARS_EVENT_INCOMPLETE, .block = header->block_id};
        if (timed) {
            event.wall_time = (double)timed->rx_time_ns / 1e9;
        } else {
            struct timeval now;
            gettimeofday(&now, NULL);
            event.wall_time = (double)now.tv_sec + (double)now.tv_usec / 1e6;
        }
        const char *reg = header->reg;
        while (*reg == '.')
            ++reg;
        snprintf(event.tail, sizeof event.tail, "%s", reg);
        snprintf(event.label, sizeof event.label, "%s", header->label);
        snprintf(event.flight, sizeof event.flight, "%s", header->flight_id);
        size_t n = 0;
        for (const char *c = text; *c && n + 1 < sizeof event.text; ++c)
            event.text[n++] = (*c < 0x20 || *c == 0x7f) ? '.' : *c;
        event.text[n] = '\0';
        snprintf(event.summary, sizeof event.summary, "%s", summary);
        status_event(state->status, &event);
    }

done:
    for (unsigned i = 0; i < ACARS_CHAIN_BLOCKS; ++i)
        la_proto_tree_destroy(parts[i]);
    la_proto_tree_destroy(root);
    free(joined);
    if (state) {
        if (result == ACARS_EMITTED) {
            ++state->events;
            if (kind == ACARS_EVENT_COMPLETE && count > 1)
                ++state->acars_chains_complete;
            else if (kind == ACARS_EVENT_INCOMPLETE)
                ++state->acars_chains_incomplete;
        } else {
            ++state->rejected;
        }
    }
    return result;
}

/*
 * Whether block ID ID may follow LAST in one message, as libacars sequences them (acars.c, reassembly.c):
 * air-to-ground (digit) IDs step and wrap 9->0; ground-to-air IDs step through A-Z, and wrap to A only
 * after W; lower-case IDs step through a-z and do not wrap.
 */
static bool follows_block(char last, char id)
{
    if (last >= '0' && last <= '9')
        return id == (last == '9' ? '0' : last + 1);
    if ((last >= 'A' && last < 'Z') || (last >= 'a' && last < 'z'))
        return id == last + 1 || (last == 'W' && id == 'A');
    return false;
}

/* Air-to-ground text starts with the message number: three characters, then the block's sequence
 * letter, 'A' for the first block of a message. */
static bool has_message_number(const uint8_t *wire, size_t length)
{
    char id = (char)(wire[BLOCK_ID_BYTE] & 0x7f);
    return id >= '0' && id <= '9' && acars_terminator(length) >= TEXT_BYTE + 4 && (wire[STX_BYTE] & 0x7f) == ACARS_STX;
}

/* Any sequence letter but 'A' on the first air-to-ground block we hold means earlier blocks were missed. */
static bool later_air_to_ground_block(const uint8_t *wire, size_t length)
{
    return has_message_number(wire, length) && (wire[TEXT_BYTE + 3] & 0x7f) != 'A';
}

/* Blocks chain only within one key: address and label, and for air-to-ground blocks the message number
 * (as libacars keys its reassembly), so that blocks of two messages are never joined. */
static void acars_key(const uint8_t *wire, size_t length, uint8_t key[ACARS_KEY_BYTES])
{
    for (unsigned i = 0; i < 7; ++i)
        key[i] = wire[ACARS_ADDRESS_BYTE + i] & 0x7f;
    key[7] = wire[LABEL_BYTE] & 0x7f;
    key[8] = wire[LABEL_BYTE + 1] & 0x7f;
    bool numbered = has_message_number(wire, length);
    for (unsigned i = 0; i < 3; ++i)
        key[9 + i] = numbered ? wire[TEXT_BYTE + i] & 0x7f : 0;
}

static bool same_block_content(const struct acars_block *a, const uint8_t *wire, size_t length)
{
    /* The ack character may change on retransmission; compare block ID through terminator. */
    return a->length == length &&
           memcmp(a->wire + BLOCK_ID_BYTE, wire + BLOCK_ID_BYTE, acars_terminator(length) - BLOCK_ID_BYTE + 1) == 0;
}

static void release_chain(struct acars_assembler *assembler, struct acars_chain *chain)
{
    if (chain->state == CHAIN_OPEN)
        --assembler->open;
    chain->state = CHAIN_FREE;
    chain->count = 0;
}

static void flush_chain(struct sbd_reassembly *state, struct acars_chain *chain, const char *reason)
{
    struct acars_assembler *assembler = state->acars_chains;
    if (chain->state == CHAIN_OPEN)
        emit_acars_event(state, assembler->sink, chain->has_epoch ? &chain->epoch : NULL, chain->blocks, chain->count,
                         chain->uplink, ACARS_EVENT_INCOMPLETE, chain->leading_gap, reason);
    release_chain(assembler, chain);
}

static void expire_acars_chains(struct sbd_reassembly *state, const uint32_t *epoch, const struct acars_origin *origin)
{
    struct acars_assembler *assembler = state->acars_chains;
    if (!assembler)
        return;
    for (unsigned i = 0; i < ACARS_CHAIN_SLOTS; ++i) {
        struct acars_chain *chain = &assembler->chains[i];
        if (chain->state == CHAIN_FREE)
            continue;
        if (epoch && chain->has_epoch && chain->epoch != *epoch)
            flush_chain(state, chain, "epoch_change");
        else if (origin && chain->has_ticks && origin->sync_index > chain->last_ticks &&
                 origin->sync_index - chain->last_ticks > ACARS_CHAIN_TIMEOUT_TICKS)
            flush_chain(state, chain, "timeout");
    }
}

static void append_block(struct acars_chain *chain, const uint8_t *wire, size_t length,
                         const struct acars_origin *origin)
{
    struct acars_block *block = &chain->blocks[chain->count];
    memcpy(chain->storage[chain->count], wire, length);
    *block = (struct acars_block){.wire = chain->storage[chain->count],
                                  .length = length,
                                  .origin = origin ? *origin : (struct acars_origin){0},
                                  .has_origin = origin != NULL};
    ++chain->count;
    if (origin) {
        chain->last_ticks = origin->sync_index;
        chain->has_ticks = true;
    }
}

static struct acars_chain *open_chain(struct sbd_reassembly *state, const uint8_t key[ACARS_KEY_BYTES], bool uplink,
                                      const uint32_t *epoch, bool leading_gap)
{
    struct acars_assembler *assembler = state->acars_chains;
    struct acars_chain *slot = NULL;
    for (unsigned i = 0; i < ACARS_CHAIN_SLOTS && !slot; ++i)
        if (assembler->chains[i].state == CHAIN_FREE)
            slot = &assembler->chains[i];
    for (unsigned i = 0; i < ACARS_CHAIN_SLOTS && !slot; ++i)
        if (assembler->chains[i].state == CHAIN_CLOSED)
            slot = &assembler->chains[i];
    if (!slot) {
        slot = &assembler->chains[0];
        for (unsigned i = 1; i < ACARS_CHAIN_SLOTS; ++i)
            if (assembler->chains[i].opened < slot->opened)
                slot = &assembler->chains[i];
        ++state->acars_chain_evictions;
        flush_chain(state, slot, "capacity");
    }
    release_chain(assembler, slot);
    slot->state = CHAIN_OPEN;
    slot->uplink = uplink;
    slot->leading_gap = leading_gap;
    slot->has_epoch = epoch != NULL;
    slot->epoch = epoch ? *epoch : 0;
    slot->has_ticks = false;
    slot->opened = ++assembler->serial;
    memcpy(slot->key, key, ACARS_KEY_BYTES);
    ++assembler->open;
    return slot;
}

static struct acars_chain *find_chain(struct acars_assembler *assembler, const uint8_t key[ACARS_KEY_BYTES],
                                      bool uplink)
{
    if (!assembler)
        return NULL;
    for (unsigned i = 0; i < ACARS_CHAIN_SLOTS; ++i) {
        struct acars_chain *chain = &assembler->chains[i];
        /* A chain in use always holds a block: open_chain is followed by append_block. */
        if (chain->state != CHAIN_FREE && chain->count && chain->uplink == uplink &&
            memcmp(chain->key, key, ACARS_KEY_BYTES) == 0)
            return chain;
    }
    return NULL;
}

/*
 * Validate one ACARS block and publish it, alone or through the block
 * assembler. STATE is NULL for profiles without assembly (single ETX only).
 */
/* Toolkit-format feed: one message per validated block as received, fields from the wire with
 * parity stripped. */
static void feed_block(struct feeder *feeder, const uint8_t *wire, size_t length, const struct acars_origin *origin)
{
    struct feed_block block = {.uplink = origin->uplink};
    size_t terminator = acars_terminator(length);
    block.block_end = (wire[terminator] & 0x7f) != ACARS_ETB;
    block.mode = (char)(wire[MODE_BYTE] & 0x7f);
    size_t t = 0;
    for (size_t i = MODE_BYTE + 1; i < MODE_BYTE + 8; ++i) {
        char c = (char)(wire[i] & 0x7f);
        if (c != '.' || t)
            block.tail[t++] = c;
    }
    char ack = (char)(wire[MODE_BYTE + 8] & 0x7f);
    block.ack = ack == 0x15 ? '!' : ack;
    block.label[0] = (char)(wire[LABEL_BYTE] & 0x7f);
    block.label[1] = (char)(wire[LABEL_BYTE + 1] & 0x7f);
    block.block_id = (char)(wire[BLOCK_ID_BYTE] & 0x7f);
    char text[MAX_INPUT_BYTES];
    size_t n = 0;
    if (terminator > STX_BYTE && (wire[STX_BYTE] & 0x7f) == ACARS_STX)
        for (size_t i = TEXT_BYTE; i < terminator; ++i)
            text[n++] = (char)(wire[i] & 0x7f);
    size_t skip = 0;
    if (origin->uplink && n >= 10) {
        /* Air-to-ground: message number (3 characters + a sequence character), then the flight. */
        memcpy(block.message_number, text, 3);
        memcpy(block.flight, text + 4, 6);
        skip = 10;
    }
    block.text = text + skip;
    block.text_length = n - skip;
    block.freq_hz = (origin->lo_hz ? origin->lo_hz : 0) + origin->carrier_offset_hz;
    block.level_db = origin->level_db;
    if (origin->has_header)
        for (size_t i = 0; i < sizeof origin->header; ++i)
            snprintf(block.header_hex + 2 * i, 3, "%02x", origin->header[i]);
    feeder_block(feeder, &block);
}

static enum acars_result process_acars_block(struct sbd_reassembly *state, const uint8_t *wire, size_t length,
                                             const uint32_t *epoch, const struct acars_origin *origin,
                                             const struct acars_sink *sink)
{
    bool uplink = origin ? origin->uplink : state && state->offline_uplink;
    if (!validate_acars_block(wire, length, state != NULL)) {
        if (state)
            ++state->rejected;
        return ACARS_REJECTED;
    }
    if (state && state->feeder && origin)
        feed_block(state->feeder, wire, length, origin);
    bool more = (wire[acars_terminator(length)] & 0x7f) == ACARS_ETB;
    struct acars_block single = {.wire = wire,
                                 .length = length,
                                 .origin = origin ? *origin : (struct acars_origin){0},
                                 .has_origin = origin != NULL};
    if (!state)
        return emit_acars_event(NULL, sink, epoch, &single, 1, uplink, ACARS_EVENT_SINGLE, false, NULL);

    expire_acars_chains(state, epoch, origin);
    uint8_t key[ACARS_KEY_BYTES];
    acars_key(wire, length, key);
    struct acars_chain *chain = find_chain(state->acars_chains, key, uplink);
    if (!chain && !more)
        return emit_acars_event(state, sink, epoch, &single, 1, uplink, ACARS_EVENT_SINGLE, false, NULL);
    if (length > ACARS_BLOCK_BYTES) {
        fputs("decode-sbd: ACARS block exceeds the assembly limit\n", stderr);
        ++state->rejected;
        return ACARS_REJECTED;
    }
    if (!state->acars_chains) {
        state->acars_chains = calloc(1, sizeof *state->acars_chains);
        if (!state->acars_chains) {
            ++state->rejected;
            return ACARS_REJECTED;
        }
    }
    struct acars_assembler *assembler = state->acars_chains;
    assembler->sink = sink;

    char block_id = (char)(wire[BLOCK_ID_BYTE] & 0x7f);
    bool leading_gap = false;
    if (chain) {
        for (unsigned i = 0; i < chain->count; ++i) {
            if (same_block_content(&chain->blocks[i], wire, length)) {
                ++state->acars_block_duplicates;
                if (origin && chain->state == CHAIN_OPEN) {
                    chain->last_ticks = origin->sync_index;
                    chain->has_ticks = true;
                }
                return ACARS_PENDING;
            }
        }
        const struct acars_block *last = &chain->blocks[chain->count - 1];
        char last_id = (char)(last->wire[BLOCK_ID_BYTE] & 0x7f);
        if (chain->state == CHAIN_CLOSED) {
            /* The previous message ended with ETX; this one starts cleanly. */
            release_chain(assembler, chain);
            chain = NULL;
        } else if (follows_block(last_id, block_id) && chain->count < ACARS_CHAIN_BLOCKS) {
            append_block(chain, wire, length, origin);
            if (more)
                return ACARS_PENDING;
            enum acars_result result = emit_acars_event(state, sink, epoch, chain->blocks, chain->count, uplink,
                                                        ACARS_EVENT_COMPLETE, chain->leading_gap, NULL);
            /* Keep the final block briefly so that a retransmitted final is not published twice. */
            chain->blocks[0] = chain->blocks[chain->count - 1];
            memcpy(chain->storage[0], chain->storage[chain->count - 1], chain->blocks[0].length);
            chain->blocks[0].wire = chain->storage[0];
            chain->count = 1;
            chain->state = CHAIN_CLOSED;
            --assembler->open;
            return result;
        } else {
            const char *reason = block_id == last_id                ? "conflicting_block"
                                 : follows_block(last_id, block_id) ? "block_limit"
                                                                    : "gap";
            flush_chain(state, chain, reason);
            chain = NULL;
            leading_gap = true;
        }
    }
    if (!more)
        return emit_acars_event(state, sink, epoch, &single, 1, uplink, ACARS_EVENT_SINGLE, leading_gap, NULL);
    chain = open_chain(state, key, uplink, epoch, leading_gap || later_air_to_ground_block(wire, length));
    append_block(chain, wire, length, origin);
    return ACARS_PENDING;
}

void flush_acars_chains(struct sbd_reassembly *state, const char *reason)
{
    struct acars_assembler *assembler = state->acars_chains;
    if (!assembler)
        return;
    /* Oldest first, so that output order follows the first block received. */
    for (;;) {
        struct acars_chain *oldest = NULL;
        for (unsigned i = 0; i < ACARS_CHAIN_SLOTS; ++i) {
            struct acars_chain *chain = &assembler->chains[i];
            if (chain->state == CHAIN_OPEN && (!oldest || chain->opened < oldest->opened))
                oldest = chain;
        }
        if (!oldest)
            break;
        flush_chain(state, oldest, reason);
    }
    for (unsigned i = 0; i < ACARS_CHAIN_SLOTS; ++i)
        release_chain(assembler, &assembler->chains[i]);
}

static void strip_downlink_metadata(const uint8_t **payload, size_t *length)
{
    const uint8_t suffix[] = {1, 1, 0, 0, 0};
    const uint8_t *p = *payload;
    if (*length >= 8 && p[0] == 1 && p[1] == 3 && memcmp(p + 3, suffix, sizeof suffix) == 0) {
        *payload += 8;
        *length -= 8;
    }
}

static bool parse_hex_block(const char *hex, uint8_t *wire, size_t *length)
{
    size_t digits = strlen(hex);
    *length = digits / 2;
    if ((digits & 1) || *length > MAX_INPUT_BYTES || *length < STX_BYTE + 4) {
        fputs("decode-sbd: invalid payload length\n", stderr);
        return false;
    }
    for (size_t i = 0; i < *length; ++i) {
        int high = hex_digit(hex[2 * i]);
        int low = hex_digit(hex[2 * i + 1]);
        if (high < 0 || low < 0) {
            fputs("decode-sbd: expected payload hex\n", stderr);
            return false;
        }
        wire[i] = (uint8_t)((high << 4) | low);
    }
    return true;
}

int decode_sbd_acars(int count, char *const hex[])
{
    /* Payloads are taken in order, as one capture without timing. Every payload is processed. */
    static struct sbd_reassembly state;
    static uint8_t wire[MAX_INPUT_BYTES];
    int status = EXIT_SUCCESS;
    if (count > 0 && strcmp(hex[0], "--uplink") == 0) {
        /* Iridium uplink: aircraft-originated (air-to-ground) ACARS. */
        state.offline_uplink = true;
        ++hex;
        --count;
    }
    for (int i = 0; i < count; ++i) {
        size_t length;
        if (!parse_hex_block(hex[i], wire, &length)) {
            status = 2;
            continue;
        }
        const uint8_t *payload = wire;
        strip_downlink_metadata(&payload, &length);
        if (process_acars_block(&state, payload, length, NULL, NULL, NULL) == ACARS_REJECTED && !status)
            status = EXIT_FAILURE;
    }
    flush_acars_chains(&state, "end_of_input");
    release_sbd(&state);
    return status;
}

int decode_synthetic_ida_acars(const uint8_t *message, size_t length, const uint32_t *epoch)
{
    /* The synthetic test transfer uses this envelope and payload boundary. */
    static const uint8_t envelope[] = {0x76, 0x08, 0x20, 0, 0, 1, 0, 0x10, 0x28, 1};
    enum { SYNTHETIC_SBD_BYTES = 40 };
    if (length != sizeof envelope + SYNTHETIC_SBD_BYTES || memcmp(message, envelope, sizeof envelope) != 0) {
        fputs("synthetic-acars: unsupported IDA/SBD envelope\n", stderr);
        return EXIT_FAILURE;
    }
    return process_acars_block(NULL, message + sizeof envelope, length - sizeof envelope, epoch, NULL, NULL) ==
                   ACARS_EMITTED
               ? EXIT_SUCCESS
               : EXIT_FAILURE;
}

enum {
    SLOT_TICKS = 1125000,
    SLOT_TOLERANCE = 12500,
    CARRIER_TOLERANCE_HZ = 2000,
    DL_ENVELOPE_BYTES = 12,
    UL_MAX_MESSAGE_BYTES = 8 * IDA_PAYLOAD_BYTES,
    /* Uplink MO envelope: the ACARS block (SOH) starts at byte 31. */
    UL_ACARS_OFFSET = 31,
    /* IDA header bit 4 is the "segment" field. */
    SEGMENT_BIT = 0x8000,
    DL_SEGMENT_HEADER_BYTES = 5,
    /* Second segments observed 3-4 slots after the first; allow up to 16. */
    SEGMENT_GAP_SLOTS = 16,
    /* Pieces of one message are usually a slot apart, but live traffic also has 2, 4 and 5 slots
     * between them: the same limit as between segments. */
    FRAGMENT_GAP_SLOTS = 16,
};

/* Whole slots from EARLIER to LATER, within the slot tolerance; 0 if not a whole number of slots. */
static uint64_t slots_between(uint64_t earlier, uint64_t later)
{
    if (later <= earlier)
        return 0;
    uint64_t delta = later - earlier;
    uint64_t slots = (delta + SLOT_TICKS / 2) / SLOT_TICKS;
    uint64_t nearest = slots * SLOT_TICKS;
    uint64_t error = delta > nearest ? delta - nearest : nearest - delta;
    return error <= SLOT_TOLERANCE ? slots : 0;
}

static size_t downlink_message_length(const struct ida_fragment *fragment)
{
    const uint8_t *p = fragment->payload;
    if (fragment->sequence || fragment->length < DL_ENVELOPE_BYTES || p[0] != 0x76 || p[1] != 0x08 || p[2] != 0x26 ||
        (p[5] != 1 && p[5] != 2) || p[6] > 1 || p[9] != 0x10 || !p[10] || p[11] != 1)
        return 0;
    return DL_ENVELOPE_BYTES + (size_t)p[10];
}

/*
 * Head of a downlink second SBD segment: 76 09 10 <length> 02, then data.
 * Returns the segment's data length, or 0.
 */
static size_t downlink_second_segment_length(const struct ida_fragment *fragment)
{
    const uint8_t *p = fragment->payload;
    if (fragment->sequence || !(fragment->header & SEGMENT_BIT) || fragment->length < DL_SEGMENT_HEADER_BYTES ||
        p[0] != 0x76 || p[1] != 0x09 || p[2] != 0x10 || !p[3] || p[4] != 2)
        return 0;
    return p[3];
}

/* A first segment waiting for its second: same epoch and carrier, a whole number of slots later. */
static bool joinable_segment(const struct pending_sbd *entry, const struct ida_origin *origin)
{
    if (!entry->active || !entry->awaiting_segment || origin->uplink || entry->last.uplink ||
        origin->epoch != entry->last.epoch ||
        fabs(origin->carrier_offset_hz - entry->last.carrier_offset_hz) > CARRIER_TOLERANCE_HZ)
        return false;
    uint64_t slots = slots_between(entry->last.sync_index, origin->sync_index);
    return slots >= 1 && slots <= SEGMENT_GAP_SLOTS;
}

static bool uplink_message_start(const struct ida_fragment *fragment)
{
    const uint8_t *p = fragment->payload;
    return fragment->sequence == 0 && fragment->length >= 6 && p[0] == 0x06 && p[1] == 0 &&
           (p[2] == 0x10 || p[2] == 0x20) && p[5] == 0x10;
}

enum uplink_envelope { UPLINK_NOT_ACARS, UPLINK_ENVELOPE_NEAR_MISS, UPLINK_ACARS };

/* Any label and length. The envelope bytes checked are those observed on uplink ACARS
 * (byte 2, bytes 5-10, the db 01 0c marker at 16-18). Byte 19 equals the ACARS block length
 * but is left unchecked, and bytes 5-10 are provisional: a message whose ACARS block at
 * byte 31 is valid but whose envelope differs is counted as a near miss and not decoded. */
static enum uplink_envelope uplink_mo_envelope(const struct pending_sbd *message)
{
    const uint8_t *p = message->data;
    const uint8_t header_fields[] = {0x10, 0x02, 0x35, 0x00, 0x20, 0x05};
    const uint8_t acars_marker[] = {0xdb, 0x01, 0x0c};
    if (message->uplink_header_variant || message->length < UL_ACARS_OFFSET + STX_BYTE + 4 ||
        p[UL_ACARS_OFFSET] != SBD_PREFIX)
        return UPLINK_NOT_ACARS;
    if (p[2] == 0x20 && memcmp(p + 5, header_fields, sizeof header_fields) == 0 &&
        memcmp(p + 16, acars_marker, sizeof acars_marker) == 0)
        return UPLINK_ACARS;
    return check_acars_block(p + UL_ACARS_OFFSET, message->length - UL_ACARS_OFFSET, true) ? UPLINK_NOT_ACARS
                                                                                           : UPLINK_ENVELOPE_NEAR_MISS;
}

static void complete_sbd(struct sbd_reassembly *state, const struct pending_sbd *message, uint32_t lo_hz,
                         const struct acars_sink *sink, bool sbd_only)
{
    bool uplink = message->first.uplink;
    const uint8_t *payload = message->data + (uplink ? 0 : DL_ENVELOPE_BYTES);
    size_t length = message->length - (uplink ? 0 : DL_ENVELOPE_BYTES);
    if (uplink)
        ++state->uplink_completed;
    else
        ++state->completed;
    if (state->acars_chains && state->acars_chains->open) {
        struct acars_origin now = {.sync_index = message->last.sync_index};
        expire_acars_chains(state, &message->first.epoch, &now);
    }
    if (sbd_only) {
        printf("{\"kind\":\"%s\",\"direction\":\"%s\",\"capture_epoch\":%" PRIu32 ",\"source_bursts\":[%" PRIu32
               ",%" PRIu32 "],\"payload_hex\":\"",
               uplink ? "ida_message" : "sbd_message", uplink ? "uplink" : "downlink", message->first.epoch,
               message->first.burst_id, message->last.burst_id);
        for (size_t i = 0; i < length; ++i)
            printf("%02x", (unsigned)payload[i]);
        fputs("\"}\n", stdout);
        return;
    }

    if (uplink) {
        enum uplink_envelope envelope = uplink_mo_envelope(message);
        if (envelope == UPLINK_ENVELOPE_NEAR_MISS)
            ++state->uplink_envelope_near_misses;
        if (envelope != UPLINK_ACARS)
            return;
        payload += UL_ACARS_OFFSET;
        length -= UL_ACARS_OFFSET;
    }

    /* The labeled optional downlink metadata header is eight bytes, followed by SOH. */
    const uint8_t *before = payload;
    if (!uplink)
        strip_downlink_metadata(&payload, &length);
    if (length < STX_BYTE + 4 || payload[0] != SBD_PREFIX || (payload[1] & 0x7f) != '2')
        return;
    struct acars_origin source = {
        .has_header = payload != before,
        /* Relative level: the sync-word energy (12 symbols of products of int16 samples) in dB. */
        .level_db = message->first.sync_energy > 0 ? 10 * log10(message->first.sync_energy / 12.0) - 90.3 : 0,
        .sync_index = message->first.sync_index,
        .first_burst = message->first.burst_id,
        .last_burst = message->last.burst_id,
        .lo_hz = lo_hz,
        .carrier_offset_hz = message->first.carrier_offset_hz,
        .uplink = message->first.uplink,
        .time_quality = message->first.time_quality,
        .rx_time_ns = message->first.rx_time_ns,
    };
    if (source.has_header)
        memcpy(source.header, before, sizeof source.header);
    process_acars_block(state, payload, length, &message->first.epoch, &source, sink);
}

void clear_sbd_pending(struct sbd_reassembly *state)
{
    /* Transport state only: ACARS chains survive a gap and are checked by block ID. */
    for (size_t i = 0; i < sizeof state->pending / sizeof state->pending[0]; ++i)
        if (state->pending[i].active && state->pending[i].awaiting_segment)
            ++state->segments_expired;
    memset(state->pending, 0, sizeof state->pending);
}

void release_sbd(struct sbd_reassembly *state)
{
    clear_sbd_pending(state);
    free(state->acars_chains);
    state->acars_chains = NULL;
}

static bool same_transport(const struct pending_sbd *entry, const struct ida_origin *origin)
{
    return origin->epoch == entry->last.epoch && origin->uplink == entry->last.uplink &&
           fabs(origin->carrier_offset_hz - entry->last.carrier_offset_hz) <= CARRIER_TOLERANCE_HZ;
}

/* Slots since the entry's last fragment if ORIGIN can be its next one (1 to FRAGMENT_GAP_SLOTS), else 0. */
static uint64_t matching_slots(const struct pending_sbd *entry, const struct ida_origin *origin)
{
    if (!entry->active || !same_transport(entry, origin))
        return 0;
    uint64_t slots = slots_between(entry->last.sync_index, origin->sync_index);
    return slots <= FRAGMENT_GAP_SLOTS ? slots : 0;
}

/* Whether FRAGMENT can be ENTRY's next one by length: a downlink message must end exactly with its
 * last fragment (the envelope gives its length), an uplink one before its size limit. */
static bool fragment_fits(const struct pending_sbd *entry, const struct ida_fragment *fragment, bool uplink)
{
    size_t length = entry->length + fragment->length;
    if (uplink)
        return length <= UL_MAX_MESSAGE_BYTES &&
               !(fragment->continuation && (fragment->length != IDA_PAYLOAD_BYTES || length == UL_MAX_MESSAGE_BYTES));
    return length <= entry->expected_length && (length == entry->expected_length) != fragment->continuation;
}

static bool duplicate_uplink(const struct sbd_reassembly *state, const struct ida_fragment *fragment,
                             const struct ida_origin *origin, bool header_variant)
{
    /* Overlapping bursts can carry the same fragment in the same slot. */
    for (size_t i = 0; i < sizeof state->pending / sizeof state->pending[0]; ++i) {
        const struct pending_sbd *entry = &state->pending[i];
        uint64_t earlier = entry->last.sync_index;
        uint64_t delta = earlier > origin->sync_index ? earlier - origin->sync_index : origin->sync_index - earlier;
        if (entry->uplink_header_variant == header_variant && entry->last_length == fragment->length &&
            delta <= SLOT_TOLERANCE && same_transport(entry, origin) &&
            entry->next_sequence == ((fragment->sequence + 1) & 7u) &&
            memcmp(entry->data + entry->length - entry->last_length, fragment->payload, fragment->length) == 0)
            return true;
    }
    return false;
}

void consume_ida_fragment(struct sbd_reassembly *state, const struct ida_fragment *fragment,
                          const struct ida_origin *origin, uint32_t lo_hz, const struct acars_sink *sink, bool sbd_only)
{
    /* Bit 4 (segment) is set on whole uplink chains and on downlink second-segment fragments. */
    uint32_t allowed_header = UINT32_C(0x371f0) | SEGMENT_BIT;
    if ((fragment->header >> 17) != 1 || (fragment->header & ~allowed_header) || !fragment->length ||
        fragment->length > IDA_PAYLOAD_BYTES)
        return;
    bool header_variant = (fragment->header & SEGMENT_BIT) != 0;
    if (origin->uplink && duplicate_uplink(state, fragment, origin, header_variant))
        return;
    size_t expected = origin->uplink || header_variant ? 0 : downlink_message_length(fragment);
    size_t second_segment = origin->uplink ? 0 : downlink_second_segment_length(fragment);
    bool starts_message = expected || (origin->uplink && uplink_message_start(fragment));
    struct pending_sbd *free_slot = NULL;
    struct pending_sbd *match = NULL;
    struct pending_sbd *tied = NULL;  /* another candidate as close as MATCH */
    struct pending_sbd *stale = NULL; /* the message waiting longest, if over a slot */
    struct pending_sbd *first_segment = NULL;
    uint64_t match_slots = 0;
    unsigned candidates = 0;
    for (size_t i = 0; i < sizeof state->pending / sizeof state->pending[0]; ++i) {
        struct pending_sbd *entry = &state->pending[i];
        uint64_t earlier = entry->last.sync_index;
        uint64_t lifetime =
            (entry->awaiting_segment ? SEGMENT_GAP_SLOTS : FRAGMENT_GAP_SLOTS) * (uint64_t)SLOT_TICKS + SLOT_TOLERANCE;
        if (entry->active && (entry->last.epoch != origin->epoch ||
                              (origin->sync_index >= earlier && origin->sync_index - earlier > lifetime))) {
            entry->active = false;
            ++state->expired;
            if (entry->awaiting_segment)
                ++state->segments_expired;
        }
        if (!entry->active && !free_slot)
            free_slot = entry;
        /* Past one slot a message can only take a fragment after a gap: it makes room first. */
        if (entry->active && !entry->awaiting_segment && entry->last.epoch == origin->epoch &&
            origin->sync_index > earlier + SLOT_TICKS + SLOT_TOLERANCE && (!stale || earlier < stale->last.sync_index))
            stale = entry;
        if (entry->active && entry->awaiting_segment) {
            if (second_segment && joinable_segment(entry, origin)) {
                first_segment = entry;
                ++candidates;
            }
            continue;
        }
        uint64_t slots = entry->uplink_header_variant == header_variant && entry->next_sequence == fragment->sequence &&
                                 fragment_fits(entry, fragment, origin->uplink)
                             ? matching_slots(entry, origin)
                             : 0;
        /* The closest message this fragment fits takes it; equally close ones are ambiguous. */
        if (slots && (!match || slots < match_slots)) {
            match = entry;
            match_slots = slots;
            tied = NULL;
        } else if (slots && slots == match_slots) {
            tied = entry;
        }
    }
    if (tied) {
        tied->active = false;
        match->active = false;
        ++state->transport_rejected;
        return;
    }
    if (match && (starts_message || second_segment)) {
        /* A message start in the very next slot of one waiting for this sequence number is
         * ambiguous; further away, the start opens its own message and the other waits on. */
        if (match_slots == 1) {
            match->active = false;
            ++state->transport_rejected;
            return;
        }
        match = NULL;
        match_slots = 0;
    }

    size_t skip = 0;
    if (second_segment) {
        if (candidates != 1) {
            /* No first segment held for this carrier and timing, or more than one. */
            if (candidates)
                ++state->transport_rejected;
            else
                ++state->segment_orphans;
            return;
        }
        match = first_segment;
        if (match->length + second_segment > sizeof match->data) {
            match->active = false;
            ++state->transport_rejected;
            return;
        }
        match->awaiting_segment = false;
        match->uplink_header_variant = true;
        match->expected_length = match->length + second_segment;
        skip = DL_SEGMENT_HEADER_BYTES;
        ++state->segments_joined;
    } else if (starts_message) {
        if (!free_slot && stale) {
            stale->active = false;
            ++state->expired;
            free_slot = stale;
        }
        if (!free_slot) {
            ++state->overflow;
            return;
        }
        match = free_slot;
        *match = (struct pending_sbd){.first = *origin,
                                      .expected_length = expected,
                                      .segments = origin->uplink ? 1 : fragment->payload[5],
                                      .uplink_header_variant = header_variant,
                                      .active = true};
    }
    if (!match)
        return;
    size_t data = fragment->length - skip;
    size_t limit = origin->uplink ? UL_MAX_MESSAGE_BYTES : match->expected_length;
    if (data > limit - match->length) {
        match->active = false;
        ++state->transport_rejected;
        return;
    }
    memcpy(match->data + match->length, fragment->payload + skip, data);
    if (match_slots > 1)
        ++state->fragments_after_gap;
    match->length += data;
    match->last_length = data;
    match->last = *origin;
    match->next_sequence = (fragment->sequence + 1) & 7u;
    bool complete = origin->uplink ? !fragment->continuation : match->length == match->expected_length;
    bool invalid_extent =
        origin->uplink ? fragment->continuation && (fragment->length != IDA_PAYLOAD_BYTES || match->length == limit)
                       : complete == fragment->continuation;
    if (invalid_extent) {
        match->active = false;
        ++state->transport_rejected;
    } else if (complete && !origin->uplink && match->segments == 2 && !match->uplink_header_variant) {
        /* First of two segments: hold it for the second instead of publishing 135 bytes. */
        match->awaiting_segment = true;
    } else if (complete) {
        match->active = false;
        complete_sbd(state, match, lo_hz, sink, sbd_only);
    }
}
