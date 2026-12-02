/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
#ifndef DDR_COPY_H
#define DDR_COPY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The caller supplies a word-aligned, contiguous source inside the DDR mapping. */
static inline void ddr_copy_scalar(const volatile uint8_t *from, uint8_t *to, size_t length)
{
    while (length >= sizeof(uint32_t)) {
        uint32_t word = *(const volatile uint32_t *)from;
        memcpy(to, &word, sizeof word);
        from += sizeof word;
        to += sizeof word;
        length -= sizeof word;
    }
    while (length--)
        *to++ = *from++;
}

/* Unrolled variant, compared with the others by tools/pluto-ddr-copy.c; the decoder does not use it. */
static inline void ddr_copy_unrolled(const volatile uint8_t *from, uint8_t *to, size_t length)
{
    enum { STEP = 4 * sizeof(uint32_t) };
    while (length >= STEP) {
        const volatile uint32_t *source = (const volatile uint32_t *)from;
        uint32_t word0 = source[0];
        uint32_t word1 = source[1];
        uint32_t word2 = source[2];
        uint32_t word3 = source[3];
        memcpy(to, &word0, sizeof word0);
        memcpy(to + 4, &word1, sizeof word1);
        memcpy(to + 8, &word2, sizeof word2);
        memcpy(to + 12, &word3, sizeof word3);
        from += STEP;
        to += STEP;
        length -= STEP;
    }
    ddr_copy_scalar(from, to, length);
}

/* The experimental bulk path copies only the exact aligned source span. */
static inline void ddr_copy_aligned64(const volatile uint8_t *from, uint8_t *to, size_t length)
{
    if (!((uintptr_t)from & (sizeof(uint64_t) - 1))) {
        while (length >= sizeof(uint64_t)) {
            uint64_t word = *(const volatile uint64_t *)from;
            memcpy(to, &word, sizeof word);
            from += sizeof word;
            to += sizeof word;
            length -= sizeof word;
        }
    }
    ddr_copy_scalar(from, to, length);
}

#endif
