#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""Synthetic ABI v4 ring files for tests: ACARS blocks -> SBD messages -> IDA frames -> DQPSK IQ.

Everything here is generated: RRC-shaped (roll-off 0.4) DQPSK at 25 ksymbols/s, 10 samples per
symbol (250 kS/s int16), carried in ABI v4 IQ records with optional frame-start hint records and
heartbeat records (record layouts per docs/FPGA_INTERFACE.md). Frame bits follow the decoder's IDA
layout: a 24-bit unique word, then five groups of two BCH(31,20) lanes holding a 20-bit header,
20 payload bytes and a CRC-16. No captured traffic is used; registrations are test values.

Library use (tests):
    ring = Ring()
    ring.downlink_message(acars_block(".ZZTST1", "Q0", "A", "TEXT"), start_tick=0)
    ring.write(path)

Command line: synth_ring.py OUT.ring REGISTRATION LABEL BLOCK_ID TEXT [--uplink] [--etb] [--no-hints]
"""
import argparse
import math
import random
import struct

ADC_TICKS_PER_SAMPLE = 50
SAMPLES_PER_SYMBOL = 10
SLOT_TICKS = 1_125_000  # 90 ms at 12.5 MHz
DOWNLINK_UW = "001100000011000011110011"
UPLINK_UW = "110011000011110011111100"
FRAME_BITS = 382
DATA_OFFSET, PAIR_BITS, LANE_BITS = 72, 62, 20
BCH_GENERATOR = 0xDD9
PARITY_POSITIONS = ((19, 14, 15, 10, 11, 6, 7, 2, 3, -2, -1), (16, 17, 12, 13, 8, 9, 4, 5, 0, 1, -4))
SEGMENT_BIT = 0x8000
SOH, STX, ETX, ETB, DEL = 0x01, 0x02, 0x03, 0x17, 0x7F


def odd_parity(byte):
    value = byte & 0x7F
    return value | (0x80 if bin(value).count("1") % 2 == 0 else 0)


def kermit(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x8408 if crc & 1 else 0)
    return crc


def acars_block(address, label, block_id, text, final=True, ack="!", mode="2", uplink=False, msn="M01A",
                flight="TST001"):
    """One ACARS block: SOH, mode..terminator with odd parity, BCS (little-endian), DEL. Air-to-ground
    (uplink) text starts with the message number (3 characters + sequence letter) and the flight."""
    if uplink:
        text = msn + flight + text
    body = mode + address.rjust(7, ".") + ack + label + block_id + "\x02" + text + ("\x03" if final else "\x17")
    protected = bytes(odd_parity(ord(c)) for c in body)
    crc = kermit(protected)
    return bytes((SOH,)) + protected + bytes((crc & 0xFF, crc >> 8, DEL))


def downlink_envelope(length, segments=1):
    """12-byte downlink SBD envelope announcing LENGTH bytes (first segment when SEGMENTS is 2)."""
    return bytes((0x76, 0x08, 0x26, 0, 0, segments, 0, 0, 0, 0x10, length, 1))


def uplink_envelope(acars_length):
    """31-byte uplink (mobile-originated) envelope with the fields the decoder checks; others zero."""
    envelope = bytearray(31)
    envelope[0:3] = (0x06, 0x00, 0x20)
    envelope[5:11] = (0x10, 0x02, 0x35, 0x00, 0x20, 0x05)
    envelope[16:19] = (0xDB, 0x01, 0x0C)
    envelope[19] = acars_length & 0xFF
    return bytes(envelope)


def ida_crc(data):
    crc = 0xFFFF
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ (0x1021 if crc & 0x8000 else 0)) & 0xFFFF
    return crc


def bch_parity(word):
    value = word << 11
    for bit in range(30, 10, -1):
        if value >> bit & 1:
            value ^= BCH_GENERATOR << (bit - 11)
    return value


def lane_positions(group, lane):
    base = DATA_OFFSET + group * PAIR_BITS + 2 * lane
    systematic = []
    for bit in range(LANE_BITS):
        if group & 1:
            pos = 56 - 4 * (bit // 2) + bit % 2
        else:
            pos = 59 if bit == 0 else 54 - 4 * ((bit - 1) // 2) + (bit - 1) % 2
        systematic.append(base + pos)
    return systematic, [base + p for p in PARITY_POSITIONS[group & 1]]


def ida_frame(payload, sequence, continuation, uplink=False, segment=False):
    """Frame bits (382 characters '0'/'1') of one IDA fragment carrying up to 20 payload bytes."""
    assert 0 < len(payload) <= 20 and 0 <= sequence < 8
    header = 1 << 17 | (continuation << 16) | (SEGMENT_BIT if segment else 0) | sequence << 12 | len(payload) << 4
    padded = payload + bytes(20 - len(payload))
    covered = bytes(((header >> 12) & 0xFF, (header >> 4) & 0xFF, (header << 4) & 0xFF, 0)) + padded
    systematic = [header >> (19 - i) & 1 for i in range(20)]
    systematic += [byte >> (7 - i) & 1 for byte in padded for i in range(8)]
    crc = ida_crc(covered)
    systematic += [crc >> (15 - i) & 1 for i in range(16)] + [0] * 4
    bits = [0] * FRAME_BITS
    used = set()
    for group in range(5):
        for lane in range(2):
            word_bits = systematic[(2 * group + lane) * LANE_BITS:(2 * group + lane + 1) * LANE_BITS]
            word = int("".join(map(str, word_bits)), 2)
            parity = bch_parity(word)
            positions, parity_positions = lane_positions(group, lane)
            for pos, bit in zip(positions, word_bits, strict=True):
                bits[pos] = bit
            for k, pos in enumerate(parity_positions):
                bits[pos] = parity >> (10 - k) & 1
            assert not used & set(positions + parity_positions)
            used |= set(positions + parity_positions)
    uw = UPLINK_UW if uplink else DOWNLINK_UW
    return uw + "".join(map(str, bits[len(uw):]))


def rrc_taps(beta=0.4, span=8):
    taps = []
    for n in range(-span * SAMPLES_PER_SYMBOL, span * SAMPLES_PER_SYMBOL + 1):
        t = n / SAMPLES_PER_SYMBOL
        if n == 0:
            h = 1 - beta + 4 * beta / math.pi
        elif abs(abs(t) - 1 / (4 * beta)) < 1e-9:
            h = beta / math.sqrt(2) * ((1 + 2 / math.pi) * math.sin(math.pi / (4 * beta)) +
                                       (1 - 2 / math.pi) * math.cos(math.pi / (4 * beta)))
        else:
            h = (math.sin(math.pi * t * (1 - beta)) + 4 * beta * t * math.cos(math.pi * t * (1 + beta))) / \
                (math.pi * t * (1 - (4 * beta * t) ** 2))
        taps.append(h)
    norm = math.sqrt(sum(h * h for h in taps))
    return [h / norm for h in taps]


TAPS = rrc_taps()
PREAMBLE_SYMBOLS, TAIL_SYMBOLS = 32, 16
DIBIT_STEP = {"00": 0, "01": -math.pi / 2, "10": math.pi / 2, "11": math.pi}


def burst_iq(bits, amplitude=3000.0, offset_hz=0.0, noise=0.0, rng=None):
    """Samples (list of (i, q) int16) of one burst and the sample index where its frame starts:
    a constant preamble, the frame as phase differences, and a short tail."""
    phases = [0.0] * PREAMBLE_SYMBOLS
    for k in range(0, len(bits), 2):
        phases.append(phases[-1] + DIBIT_STEP[bits[k:k + 2]])
    phases += [phases[-1]] * TAIL_SYMBOLS
    span = (len(TAPS) - 1) // 2
    count = len(phases) * SAMPLES_PER_SYMBOL + 2 * span
    re, im = [0.0] * count, [0.0] * count
    for j, phase in enumerate(phases):
        c, s = math.cos(phase), math.sin(phase)
        centre = span + j * SAMPLES_PER_SYMBOL
        for k, h in enumerate(TAPS):
            re[centre - span + k] += c * h
            im[centre - span + k] += s * h
    scale = amplitude / max(max(map(abs, re)), max(map(abs, im)))
    samples = []
    for n in range(count):
        a, b = re[n] * scale, im[n] * scale
        if offset_hz:
            w = 2 * math.pi * offset_hz * n / 250_000
            a, b = a * math.cos(w) - b * math.sin(w), a * math.sin(w) + b * math.cos(w)
        if noise:
            a += rng.gauss(0, noise)
            b += rng.gauss(0, noise)
        samples.append((max(-32768, min(32767, round(a))), max(-32768, min(32767, round(b)))))
    # Symbol j's centre is at span + 10 j; the frame's first symbol follows the last preamble one.
    return samples, span + PREAMBLE_SYMBOLS * SAMPLES_PER_SYMBOL


def iq_record(slot, flags, index, burst, sequence, samples, frequency_offset=0, magnitude=2560, noise=7680):
    words = 4 + (len(samples) + 1) // 2
    body = struct.pack("<HBBHBBQIHHiHH", 0x1D1D, 0x02, 1, words, slot, flags, index, burst, sequence,
                       len(samples), frequency_offset, magnitude, noise)
    body += b"".join(struct.pack("<hh", i, q) for i, q in samples)
    return body + bytes(8 * words - len(body))


def heartbeat_record(index, epoch):
    return struct.pack("<HBBHBBQIIII", 0x1D1D, 0x11, 1, 4, 0, 0, index, epoch, 0, 0, 0)


def pps_record(index, count, epoch):
    return struct.pack("<HBBHBBQIIII", 0x1D1D, 0x10, 1, 4, 0, 0, index, count, 0, epoch, 0)


def hint_record(index, burst, slot, uplink=False, score=(31, 32)):
    return struct.pack("<HBBHBBQIIHHI", 0x1D1D, 0x12, 1, 4, slot, int(uplink), index, burst, 0, *score, 0)


class Ring:
    """Records in ring order: bursts are laid out in capture time, heartbeats every 100 ms."""

    def __init__(self, epoch=7, seed=1):
        self.epoch = epoch
        self.items = []  # (tick, order, bytes)
        self.next_burst = 10
        self.next_slot = 0
        self.end_tick = 0
        self.rng = random.Random(seed)

    def burst(self, bits, start_tick, hints=True, uplink=False, slot=None, offset_hz=0.0, noise=30.0,
              amplitude=3000.0, hint_shift=0, offset_field=0, hint_at="start", burst_id=None):
        """One burst; returns (burst_id, slot, frame-start tick). HINT_AT places the hint record
        after the chunk holding the frame start ("start"), before the burst ("early") or after it ("late").
        OFFSET_HZ shifts the IQ itself; OFFSET_FIELD is the IQ records' frequency_offset word."""
        samples, frame_start = burst_iq(bits, amplitude, offset_hz, noise, self.rng)
        if burst_id is None:
            burst_id = self.next_burst
            self.next_burst += 10
        if slot is None:
            slot = self.next_slot
            self.next_slot = (self.next_slot + 1) % 16  # any slot numbers will do; 16 is arbitrary
        chunks = [samples[i:i + 32] for i in range(0, len(samples), 32)]
        for n, chunk in enumerate(chunks):
            flags = (1 if n == 0 else 0) | (2 if n == len(chunks) - 1 else 0)
            index = start_tick + 32 * n * ADC_TICKS_PER_SAMPLE
            self.items.append((index, len(self.items), iq_record(slot, flags, index, burst_id, n, chunk, offset_field)))
        frame_start_tick = start_tick + frame_start * ADC_TICKS_PER_SAMPLE
        if hints:
            hint_tick = frame_start_tick + hint_shift * ADC_TICKS_PER_SAMPLE
            at = {"start": start_tick + (frame_start // 32 + 1) * 32 * ADC_TICKS_PER_SAMPLE, "early": start_tick - 1,
                  "late": start_tick + len(samples) * ADC_TICKS_PER_SAMPLE}[hint_at]
            self.items.append((at, len(self.items), hint_record(hint_tick, burst_id, slot, uplink)))
        self.end_tick = max(self.end_tick, start_tick + len(samples) * ADC_TICKS_PER_SAMPLE)
        return burst_id, slot, frame_start_tick

    def fragments(self, message, start_tick, uplink=False, segment=False, gaps=(), **burst_options):
        """An SBD message as IDA fragments, one slot apart, or GAPS[n] slots between fragments n and
        n + 1 where given; returns the burst IDs."""
        parts = [message[i:i + 20] for i in range(0, len(message), 20)]
        ids = []
        tick = start_tick
        for n, part in enumerate(parts):
            if n:
                tick += (gaps[n - 1] if n - 1 < len(gaps) else 1) * SLOT_TICKS
            bits = ida_frame(part, n % 8, n < len(parts) - 1, uplink=uplink, segment=segment)
            ids.append(self.burst(bits, tick, uplink=uplink, **burst_options)[0])
        return ids

    def downlink_message(self, payload, start_tick, **burst_options):
        """A downlink (ground-to-air) SBD message: envelope + PAYLOAD (an ACARS block)."""
        return self.fragments(downlink_envelope(len(payload)) + payload, start_tick, **burst_options)

    def downlink_two_segments(self, payload, start_tick, gap_slots=3, first_bytes=123, **burst_options):
        """PAYLOAD split over two SBD segments: the first announces two segments, the second
        (segment bit set, header 76 09 10 LENGTH 02) follows GAP_SLOTS slots after the first ends."""
        first, rest = payload[:first_bytes], payload[first_bytes:]
        ids = self.fragments(downlink_envelope(len(first), segments=2) + first, start_tick, **burst_options)
        second_start = start_tick + (len(ids) - 1 + gap_slots) * SLOT_TICKS
        ids += self.fragments(bytes((0x76, 0x09, 0x10, len(rest), 0x02)) + rest, second_start, segment=True,
                              **burst_options)
        return ids

    def uplink_message(self, acars, start_tick, **burst_options):
        """An uplink (mobile-originated, air-to-ground) SBD message: 31-byte envelope + ACARS block."""
        return self.fragments(uplink_envelope(len(acars)) + acars, start_tick, uplink=True, **burst_options)

    def pps(self, index, count, epoch=None):
        """A PPS record: the edge at sample INDEX, edge count COUNT (in this ring's epoch by default)."""
        self.items.append((index, len(self.items), pps_record(index, count, self.epoch if epoch is None else epoch)))

    def data(self):
        items = list(self.items)
        tick = 0
        while tick <= self.end_tick + 12_500_000 // 10:
            items.append((tick, -1, heartbeat_record(tick, self.epoch)))
            tick += 12_500_000 // 10
        return b"".join(record for _, _, record in sorted(items))

    def write(self, path):
        with open(path, "wb") as out:
            out.write(self.data())


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("out")
    parser.add_argument("registration")
    parser.add_argument("label")
    parser.add_argument("block_id")
    parser.add_argument("text")
    parser.add_argument("--uplink", action="store_true", help="air-to-ground block in Iridium uplink frames")
    parser.add_argument("--etb", action="store_true", help="end the block with ETB (more blocks follow)")
    parser.add_argument("--no-hints", action="store_true")
    args = parser.parse_args()
    ring = Ring()
    block = acars_block(args.registration, args.label, args.block_id, args.text, final=not args.etb,
                        uplink=args.uplink)
    if args.uplink:
        ring.uplink_message(block, 0, hints=not args.no_hints)
    else:
        ring.downlink_message(block, 0, hints=not args.no_hints)
    ring.write(args.out)


if __name__ == "__main__":
    main()
