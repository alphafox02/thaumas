# Reading the Thaumas FPGA output (interface version 4)

The Thaumas FPGA core writes the Iridium bursts it captures into a ring buffer in DDR memory. This
document describes what a host program needs to read that ring: the registers it uses and the record
formats. It does not describe how the FPGA works inside; the FPGA design is not published.

The decoder in `decoder/` is a complete reader of this interface. `common/host/iri_ring.c` shows the
register setup and can dump the raw ring (`iri_ring dump`); stop the decoder first, because only one
reader may own `RING_RPTR`.

## Registers

The register page is at physical `0x43C10000` (4 KiB). Map it through `/dev/mem` and use aligned 32-bit
accesses.

| Offset | Name | Access | Meaning |
|---|---|---|---|
| 0x00 | ID | RO | `0x1D1D0001` |
| 0x04 | VERSION | RO | Interface version, `4` |
| 0x08 | CTRL | RW | Capture control; `iri_ring auto` sets it up. Normal operation reads `0x05`. |
| 0x0C | STATUS | RO | Health flags; any of bits 0–2 or 4 means data was lost or the ring may be invalid, bit 5 means frame-start hints may be missing (IQ is unaffected). Other bits are reserved. Cleared when capture restarts. |
| 0x10 | RING_BASE | RW | Ring physical address. Board profile: `0x3C000000`. |
| 0x14 | RING_MASK | RW | Ring size − 1. Board profile: `0x01FFFFFF` (32 MiB). |
| 0x18 | RING_WPTR | RO | Bytes written, free running, mod 2^32 |
| 0x1C | RING_RPTR | RW | Bytes consumed by the reader, free running. The reader writes it. |
| 0x20/0x24 | SAMPLE_IDX lo/hi | RO | Current sample index (the time base of all records) |
| 0x28/0x2C | PPS_IDX lo/hi | RO | Sample index of the last PPS edge |
| 0x30 | PPS_COUNT | RO | PPS edges since capture start |
| 0x34 | DROPS | RO | Records the core could not write because the ring was full (a lower bound) |
| 0x68 | BUSY | RO | Bursts the core could not capture because it was busy |
| 0x70 | EPOCH | RO | Capture epoch: +1 every time capture starts |
| 0x78 | TRIM | RW | Bit 0: trim on (`iri_ring trim on\|off`). A change applies when capture restarts. |

Other registers hold capture settings that the bitstream sets at power-up; a reader does not need them.

### GPS serial input

Bitstreams from release v0.3 on also receive a GPS module's serial output (NMEA, 8 data bits, no
parity, 1 stop bit) on header JP5 pin 9 of the PlutoSky R1, or JP5 pin 3 of the PlutoSky R2. In older
bitstreams `GPS_CFG` reads `0xDEADBEEF`; the interface version stays 4.

| Offset | Name | Access | Meaning |
|---|---|---|---|
| 0x84 | GPS_RX | RO | Reading takes one byte: bits 7:0 the byte, bit 8 set if there was one, bits 26:16 the bytes waiting before this read. Only one program may read it; on the board that is `iri_ring ppsclock`. |
| 0x88 | GPS_STAT | RO | Bit 0 line level, bit 1 line seen high, bit 2 line seen low, bits 15:8 framing errors, bits 23:16 bytes lost because nobody read them (both stop at 255) |
| 0x8C | GPS_CFG | RW | Bits 15:0 bit time in 100 MHz clocks (default 10417, 9600 baud). Writing bit 31 set empties the buffer and clears the counters. Bits 17:16 select the input; leave them 0 (the board's GPS pin above). |
| 0x90 | GPS_BYTES | RO | Bytes received |

The buffer holds 1024 bytes, about two seconds of a typical module's output, so read it at least once
a second. `iri_ring ppsclock` keeps the GPS state in `/tmp/iri_gps` and `iri_ring info` shows it.

### PlutoSky R2: 10 MHz reference

On the PlutoSky R2 the bitstream also manages the board's 10 MHz reference PLL (10M_IN). Its state is on
the processor's EMIO GPIO, not in the register page (Linux GPIO numbers on the base firmware):

| EMIO | Linux GPIO | Direction | Meaning |
|---|---|---|---|
| 17 | 977 | in | 1 = the 40 MHz oscillator is locked to 10M_IN |
| 18 | 978 | in | 1 = the PLL steers the oscillator (locked, or trying to lock); 0 = the oscillator runs free |
| 19 | 979 | out | a rising edge asks for a new attempt to lock (`iri_cfg.sh ref-probe`) |

At power-up the bitstream tries to lock once. Without a reference it stops steering, so the oscillator
runs at its own frequency instead of being pulled away from it. If the reference is lost while locked,
it stops steering the same way.

## Time base

All indices count samples at 12.5 MS/s ("ticks", 80 ns). Sample indices restart when the epoch changes.

## Ring records

The ring holds 64-bit little-endian words. Every record starts with this header word `w0`:

| Bits | Field |
|---|---|
| 15:0 | magic `0x1D1D` |
| 23:16 | type |
| 31:24 | record version, `1` |
| 47:32 | length in words, including `w0` |
| 55:48 | slot (types 0x02 and 0x12), otherwise 0 |
| 63:56 | flags |

Bursts that overlap in time are written in different slots, so their records interleave in the ring;
follow each burst by its slot and burst ID. A record is never split, but it can wrap around the ring end. Check `4 ≤ length ≤ 20` before reading.
Interface version 4 has only the record types below. Check that VERSION reads `4` before reading, and
treat any other type, or a header that fails these checks, as damage: resynchronise on the next valid
header rather than trusting its length.

### Type 0x02: burst samples

| Word | Content |
|---|---|
| w1 | Index of the first sample in this record. The RF time of that sample is `w1 − 173` ticks. |
| w2 | [31:0] burst ID, [47:32] record sequence within the burst (from 0), [63:48] number of samples (0–32) |
| w3 | [31:0] frequency offset, signed: `carrier_hz = lo_hz − value × 12.5e6 / 2^32`. [47:32] burst level over the noise floor, signed Q8.8 log2 (×3.0103 for dB). [63:48] noise floor, unsigned Q8.8 log2, a relative scale. |
| w4… | Two samples per word, the earlier one in the low 32 bits. Each sample: int16 I in the low half, int16 Q in the high half. 250 kS/s, so consecutive samples are 50 ticks apart. |

Flags: bit 0 first record of a burst; bit 1 last record (may hold 0 samples); bit 2 data was lost since
this slot's previous record; bit 3 the burst was ended early on purpose (see the rules).

Within a burst, `sequence` increases by 1 and `w1` by `50 × samples` from one record to the next. A
break means lost data.

### Type 0x10: PPS (4 words)

| Word | Content |
|---|---|
| w1 | Index of the first sample after the PPS rising edge |
| w2 | [31:0] PPS edge count |
| w3 | [31:0] epoch |

### Type 0x11: heartbeat (4 words)

Written when capture starts and then about every 134 ms.

| Word | Content |
|---|---|
| w1 | Sample index when written |
| w2 | [31:0] epoch, [63:32] DROPS |
| w3 | [31:0] STATUS flags, [63:32] BUSY |

A new epoch means indices restarted: start a new time mapping.

### Type 0x12: frame-start hint (4 words)

The core marks where an Iridium frame probably starts in a burst. A decoder can start there instead of
searching the whole burst. Hints are advice: verify each one, and search bursts that have none.

| Word | Content |
|---|---|
| w0 | flags bit 0: direction (0 downlink, 1 uplink) |
| w1 | Index of the frame-start sample (same time base as type 0x02). Offset in the burst: `(w1 − w1 of the burst's first record) / 50`. |
| w2 | [31:0] burst ID |
| w3 | [15:0] numerator, [31:16] denominator of a quality score; only `num / den` matters (0 to about 1.4) |

A burst's hints arrive near its last record, mixed with other records, sometimes before the record that
holds the hinted sample.

## Reader rules

1. Read WPTR, copy whole records, then write RPTR. Never move RPTR past a record you have not consumed.
   Only one reader may own RPTR at a time.
2. When you start, the stream may begin inside a record: scan for the magic with a plausible type and
   length, and ignore a slot until its next first record (flag bit 0).
3. Treat flag bit 2, a sequence gap or an index gap as loss for that burst.
4. Flag bit 3 ends a burst on purpose: count it as shortened, not lost, and ignore any later samples with
   that burst ID.
5. After the ring has been full, up to 8 KiB of records older than the moment it filled can appear first
   when space frees up. A reader that starts on a full ring should treat bursts that began before its
   start time (minus about 50 ms) as incomplete.
6. If STATUS bit 2 is set, the ring contents may be invalid: restart at a new epoch.
