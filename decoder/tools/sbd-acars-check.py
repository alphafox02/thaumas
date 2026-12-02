#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""SBD-to-ACARS self-test.

For every ring, run the decoder twice on identical input: once for the SBD
messages its transport layer completes, once for its ACARS events. Each
ACARS-shaped downlink SBD payload is decoded here independently (odd parity
from mode through ETX/ETB, CRC-16/KERMIT BCS) and matched to the decoder's
ACARS output by content: registration, label and block ID, counting multiplicity.
A block may be matched by a single event or by a merged / incomplete chain
event that lists it in "assembly.blocks". Timestamps are never used.

Every valid ACARS-shaped SBD message must come out as ACARS; any miss is an
ACARS-layer bug. The exit status is 1 if a valid message was missed or an
ACARS event has no ACARS-shaped SBD parent.
"""
import argparse
import json
import re
import shlex
import subprocess
import sys
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_GLOBS = ("fixtures/*.ring",)
HEADER_SUFFIX = bytes((1, 1, 0, 0, 0))
SOH, STX, ETX, ETB, DEL = 0x01, 0x02, 0x03, 0x17, 0x7F
FIRST_SEGMENT_BYTES = 135


def kermit(data):
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x8408 if crc & 1 else 0)
    return crc


def acars_block(payload):
    """Return the ACARS block of an ACARS-shaped payload, or None."""
    if len(payload) >= 9 and payload[0] == 1 and payload[1] == 3 and payload[3:8] == HEADER_SUFFIX \
            and payload[8] == SOH:
        return payload[8:], payload[1:9].hex()
    if len(payload) >= 2 and payload[0] == SOH and (payload[1] & 0x7F) == ord("2"):
        return payload, None
    return None


def classify(block):
    """Decode one block alone. Returns (status, fields)."""
    if len(block) < 17 or block[-1] != DEL:
        return "truncated", None
    terminator = len(block) - 4
    end = block[terminator] & 0x7F
    if end not in (ETX, ETB):
        return "truncated", None
    protected = block[1:terminator + 1]
    if any(bin(byte).count("1") % 2 == 0 for byte in protected):
        return "bad_parity", None
    if kermit(protected) != block[terminator + 1] | block[terminator + 2] << 8:
        return "bad_bcs", None
    chars = bytes(byte & 0x7F for byte in protected)
    fields = {
        "reg": chars[1:8].decode("latin-1"),
        # libacars (and so the event) spells the acknowledgement label "_" DEL as "_d".
        "label": chars[9:11].decode("latin-1").replace("\x7f", "d"),
        "block_id": chars[11:12].decode("latin-1"),
        "more": end == ETB,
    }
    return "valid", fields


def run(command, flags, ring, output):
    result = subprocess.run([*command, "replay", "--abi", "4", *flags, output, str(ring)],
                            capture_output=True, timeout=600, check=False)
    rows = [json.loads(line) for line in result.stdout.splitlines()]
    return rows, result.returncode, result.stderr.decode(errors="replace")


def event_blocks(event):
    assembly = event.get("assembly")
    blocks = assembly["blocks"] if assembly else [event["content"]["block_id"]]
    reg = event["aircraft_registration"]
    return [(reg, event["label"], block_id) for block_id in blocks]


def check_ring(command, flags, ring):
    sbd_rows, _, sbd_log = run(command, flags, ring, "--sbd-messages")
    acars_rows, _, _ = run(command, flags, ring, "--acars")
    counts = Counter()
    for key in ("sbd_segments_joined", "sbd_segments_expired", "sbd_segment_orphans"):
        found = re.search(rf"\b{key}=(\d+)", sbd_log)
        counts[key] += int(found[1]) if found else 0
    shaped = Counter()  # (reg, label, block_id) -> valid ACARS-shaped SBD messages
    for row in sbd_rows:
        if row.get("kind") != "sbd_message" or row.get("direction") != "downlink":
            continue
        counts["sbd_messages"] += 1
        payload = bytes.fromhex(row["payload_hex"])
        if payload:
            counts["sbd_with_payload"] += 1
        found = acars_block(payload)
        if not found:
            continue
        counts["acars_shaped"] += 1
        status, fields = classify(found[0])
        counts[status] += 1
        if status == "truncated" and len(payload) == FIRST_SEGMENT_BYTES:
            # A first SBD segment of two (envelope byte 5 = 2), checked here on its own.
            counts["truncated_first_segment_135"] += 1
        if status == "valid":
            shaped[fields["reg"], fields["label"], fields["block_id"]] += 1
            counts["valid_more"] += fields["more"]

    produced = Counter()
    for event in acars_rows:
        if event.get("kind") != "acars" or event.get("direction") != "downlink":
            continue
        counts["acars_events"] += 1
        status = event.get("assembly", {}).get("status")
        if event.get("assembly"):
            counts[f"acars_events_{status}_chain"] += 1
        for key in event_blocks(event):
            produced[key] += 1

    missed = shaped - produced
    orphan = produced - shaped
    counts["valid_emitted"] = sum((shaped & produced).values())
    counts["valid_missed"] = sum(missed.values())
    counts["acars_blocks_without_sbd_parent"] = sum(orphan.values())
    detail = {"missed": [list(k) for k in missed.elements()], "without_parent": [list(k) for k in orphan.elements()]}
    return counts, detail


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("rings", nargs="*", type=Path)
    parser.add_argument("--decoder", default=str(ROOT / "thaumas-decoder"))
    parser.add_argument("--runner", default="", help="optional prefix, such as qemu-arm -cpu cortex-a9")
    parser.add_argument("--flags", default="--capture-window --ida-search wide-full",
                        help="replay flags shared by both runs")
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    rings = args.rings or sorted(p for g in DEFAULT_GLOBS for p in ROOT.glob(g))
    command = shlex.split(args.runner) + [args.decoder]
    flags = shlex.split(args.flags)

    total = Counter()
    per_ring = {}
    with ThreadPoolExecutor(args.jobs) as pool:
        for ring, (counts, detail) in zip(rings, pool.map(lambda r: check_ring(command, flags, r), rings), strict=True):
            total.update(counts)
            if detail["missed"] or detail["without_parent"]:
                per_ring[str(ring.relative_to(ROOT) if ring.is_relative_to(ROOT) else ring)] = detail
    keys = ("sbd_messages", "sbd_with_payload", "acars_shaped", "valid", "valid_more", "bad_parity",
            "bad_bcs", "truncated", "truncated_first_segment_135", "sbd_segments_joined",
            "sbd_segments_expired", "sbd_segment_orphans", "acars_events", "acars_events_complete_chain",
            "acars_events_incomplete_chain", "valid_emitted", "valid_missed",
            "acars_blocks_without_sbd_parent")
    summary = {"method": "sbd-acars-check", "rings": len(rings), "flags": args.flags,
               "counts": {k: total[k] for k in keys}, "failures": per_ring}
    json.dump(summary, sys.stdout, indent=2)
    print()
    return 1 if total["valid_missed"] or total["acars_blocks_without_sbd_parent"] else 0


if __name__ == "__main__":
    sys.exit(main())
