/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC */
/* Cut an ABI 4 ring file down to the records of chosen bursts plus every heartbeat and PPS record.
 *
 *   ring-cut INPUT OUTPUT BURST_ID[,BURST_ID...]
 *
 * Replay the output with
 * `thaumas-decoder replay --abi 4 --capture-window`. Bytes that do not parse as a record
 * (a partial record at either end of a streamed chunk) are skipped one ring word at a time.
 * Build: cc -O2 -I. tools/ring-cut.c fpga_ring.c -o ring-cut
 */
#define _POSIX_C_SOURCE   200809L
#define _FILE_OFFSET_BITS 64

#include "fpga_ring.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int compare(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Parse "ID[,ID...]" into a sorted array; returns NULL (reported) on a bad ID or allocation failure. */
static uint32_t *parse_ids(char *list, size_t *count)
{
    size_t size = 64;
    uint32_t *ids = malloc(size * sizeof *ids);
    *count = 0;
    for (char *item = strtok(list, ","); ids && item; item = strtok(NULL, ",")) {
        char *end;
        errno = 0;
        unsigned long id = strtoul(item, &end, 10);
        if (end == item || *end || errno || id > UINT32_MAX) {
            fprintf(stderr, "ring-cut: bad burst ID %s\n", item);
            free(ids);
            return NULL;
        }
        if (*count == size) {
            uint32_t *grown = realloc(ids, 2 * size * sizeof *ids);
            if (!grown) {
                free(ids);
                return NULL;
            }
            ids = grown;
            size *= 2;
        }
        ids[(*count)++] = (uint32_t)id;
    }
    if (ids)
        qsort(ids, *count, sizeof *ids, compare);
    else
        fputs("ring-cut: out of memory\n", stderr);
    return ids;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fputs("Usage: ring-cut INPUT OUTPUT BURST_ID[,BURST_ID...]\n", stderr);
        return 2;
    }
    size_t wanted_count;
    uint32_t *wanted = parse_ids(argv[3], &wanted_count);
    if (!wanted)
        return 2;

    int status = 1;
    uint8_t *data = NULL;
    FILE *out = NULL;
    FILE *in = fopen(argv[1], "rb");
    if (!in) {
        perror("ring-cut: input");
        goto done;
    }
    off_t size = -1;
    if (fseeko(in, 0, SEEK_END) == 0)
        size = ftello(in);
    if (size < 0 || fseeko(in, 0, SEEK_SET) != 0) {
        perror("ring-cut: input size");
        goto done;
    }
    data = malloc(size ? (size_t)size : 1);
    if (!data || fread(data, 1, (size_t)size, in) != (size_t)size) {
        perror("ring-cut: read");
        goto done;
    }
    out = fopen(argv[2], "wb");
    if (!out) {
        perror("ring-cut: output");
        goto done;
    }

    uint64_t kept = 0, iq = 0, hints = 0, heartbeats = 0, pps = 0, skipped = 0;
    size_t offset = 0;
    while (offset + FPGA_RING_WORD_BYTES <= (size_t)size) {
        struct fpga_ring_record record;
        size_t consumed;
        enum fpga_ring_result result = fpga_ring_parse(data + offset, (size_t)size - offset, FPGA_RING_ABI_V4,
                                                       FPGA_RING_SLOT_COUNT, &record, &consumed);
        if (result == FPGA_RING_NEED_MORE)
            break;
        if (result != FPGA_RING_OK) {
            offset += FPGA_RING_WORD_BYTES;
            skipped += FPGA_RING_WORD_BYTES;
            continue;
        }
        bool keep = false;
        if (record.type == FPGA_RING_HEARTBEAT) {
            keep = true;
            ++heartbeats;
        } else if (record.type == FPGA_RING_PPS) {
            keep = true;
            ++pps;
        } else {
            uint32_t id = record.type == FPGA_RING_IQ ? record.data.iq.burst_id : record.data.hint.burst_id;
            if (bsearch(&id, wanted, wanted_count, sizeof *wanted, compare)) {
                keep = true;
                if (record.type == FPGA_RING_IQ)
                    ++iq;
                else
                    ++hints;
            }
        }
        if (keep) {
            if (fwrite(data + offset, 1, consumed, out) != consumed)
                break; /* reported by the ferror check below */
            kept += consumed;
        }
        offset += consumed;
    }
    bool write_failed = ferror(out) != 0;
    int closed = fclose(out);
    out = NULL;
    if (write_failed || closed) {
        perror("ring-cut: write");
        goto done;
    }
    fprintf(stderr,
            "ring-cut: bursts=%zu iq_records=%" PRIu64 " hint_records=%" PRIu64 " heartbeats=%" PRIu64 " pps=%" PRIu64
            " bytes=%" PRIu64 " skipped_bytes=%" PRIu64 " unparsed_tail=%zu\n",
            wanted_count, iq, hints, heartbeats, pps, kept, skipped, (size_t)size - offset);
    status = 0;
done:
    if (out)
        fclose(out);
    if (in)
        fclose(in);
    free(data);
    free(wanted);
    return status;
}
