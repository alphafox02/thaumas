# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
import hashlib
import json
import os
import shlex
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DECODER = shlex.split(os.environ.get("THAUMAS_TEST_RUNNER", "")) + [
    os.environ.get("THAUMAS_TEST_DECODER", str(ROOT / "thaumas-decoder"))
]
EPOCH_LOSS = ROOT / "fixtures" / "fpga_ring_epoch_loss.bin"
HINTS = ROOT / "fixtures" / "fpga_ring_hints.bin"
ACARS_MANIFEST = ROOT / "fixtures" / "synthetic_acars_downlink.expected.json"


def header(record_type, words, slot=0, flags=0):
    return struct.pack("<HBBHBB", 0x1D1D, record_type, 1, words, slot, flags)


def iq(index=1000, burst=42, sequence=0, flags=3, slot=0, samples=((1, -2),)):
    count = len(samples)
    payload = b"".join(struct.pack("<hh", i, q) for i, q in samples)
    if count % 2:
        payload += b"\xff" * 4
    return (
        header(2, 4 + (count + 1) // 2, slot, flags)
        + struct.pack("<QIHH", index, burst, sequence, count)
        + struct.pack("<iHH", -(2**31), 65535, 32768)
        + payload
    )


def pps(index, edge_count, epoch=0):
    return header(0x10, 4) + struct.pack("<QI4xI4x", index, edge_count, epoch)


def heartbeat(index, epoch, drops=0, health=0, busy=0):
    return header(0x11, 4) + struct.pack("<QIIII", index, epoch, drops, health, busy)


def hint(numerator, denominator):
    if denominator >= 65536:
        numerator >>= 8
        denominator >>= 8
    return header(0x12, 4) + bytes(16) + struct.pack("<HH4x", numerator, denominator)


def v4_hint(index=0, burst=42, slot=3, flags=0, burst_reserved=0, score_reserved=0):
    return header(0x12, 4, slot, flags) + struct.pack(
        "<QIIHHI", index, burst, burst_reserved, 128, 256, score_reserved
    )


class ReplayTests(unittest.TestCase):
    def replay(self, data=b"", *args, status=0):
        process = subprocess.run(
            [*DECODER, "replay", *(args or ("-",))],
            input=data,
            capture_output=True,
            timeout=5,
        )
        diagnostics = process.stderr.decode()
        self.assertEqual(process.returncode, status, diagnostics)
        return [json.loads(line) for line in process.stdout.splitlines()], diagnostics

    def test_hint_score_packing_boundary(self):
        below = hint(32768, 65535)
        at = hint(32768, 65536)
        unavailable = hint(17, 0)
        self.assertEqual(below[24:28], bytes.fromhex("00 80 ff ff"))
        self.assertEqual(at[24:28], bytes.fromhex("80 00 00 01"))
        records, _ = self.replay(below + at + unavailable)
        self.assertEqual([r["record_type"] for r in records], [0x12] * 3)
        self.assertEqual([r["score_numerator"] for r in records], [32768, 128, 17])
        self.assertEqual([r["score_denominator"] for r in records], [65535, 256, 0])
        self.assertEqual([r["score"] for r in records], [32768 / 65535, 0.5, None])

    def test_interleaved_slots_and_metadata(self):
        records, _ = self.replay(
            iq(flags=1, samples=((-32768, 32767),))
            + pps(123456789012345, 9)
            + iq(slot=63, burst=42, index=5)
            + hint(3, 4)
            + iq(index=1050, sequence=1, flags=0)
            + iq(index=0, sequence=2, flags=2, samples=())
        )
        self.assertEqual(records[0]["samples_iq"], [[-32768, 32767]])
        self.assertEqual(records[0]["frequency_offset"], -(2**31))
        self.assertEqual((records[0]["magnitude_raw"], records[0]["noise_raw"]), (65535, 32768))
        self.assertEqual((records[1]["adc_sample_index"], records[1]["edge_count"]), (123456789012345, 9))
        self.assertEqual(records[2]["slot"], 63)
        self.assertEqual(records[-1]["samples_iq"], [])

    def test_slot_limits(self):
        records, _ = self.replay(iq(slot=255))
        self.assertEqual([r["slot"] for r in records], [255])
        _, diagnostics = self.replay(iq(slot=64), "--slot-count", "64", "-", status=1)
        self.assertIn("IQ slot outside", diagnostics)
        records, _ = self.replay(iq(slot=1) + iq(slot=0), "--slot-count", "1", "-", status=1)
        self.assertEqual([r["slot"] for r in records], [0])
        self.replay(b"", "--slot-count", "257", "-", status=2)
        self.replay(b"", "--slot-count", "0", "-", status=2)

    def test_continuity_errors(self):
        for second, reason in (
            (iq(index=1050, burst=17, sequence=1, flags=2), "burst ID changed"),
            (iq(sequence=2, flags=2, samples=()), "unexpected chunk sequence"),
            (iq(index=1049, sequence=1, flags=2), "unexpected sample index"),
        ):
            with self.subTest(reason=reason):
                records, diagnostics = self.replay(iq(flags=1) + second, status=1)
                self.assertTrue(records[-1]["degraded"])
                self.assertIn(reason, diagnostics)
                self.assertIn("incomplete_bursts=1", diagnostics)

    def test_continuity_detail_limit_keeps_degradation_and_counts(self):
        data = iq(flags=1) + iq(sequence=2, flags=0) + iq(sequence=3, flags=0) * 64
        limited, default_log = self.replay(data, "-", status=1)
        verbose, verbose_log = self.replay(data, "--verbose-continuity", "--stage-timing", "-", status=1)
        self.assertEqual(limited, verbose)
        self.assertTrue(all(record["degraded"] for record in limited[1:]))
        self.assertEqual(default_log.count("IQ discontinuity"), 7)
        self.assertEqual(verbose_log.count("IQ discontinuity"), 65)
        for log in (default_log, verbose_log):
            self.assertIn("discontinuities=65", log)
            self.assertIn("incomplete_bursts=1", log)
        self.assertIn("continuity_details_logged=8 continuity_details_suppressed=58", default_log)
        self.assertIn("continuity_details_logged=66 continuity_details_suppressed=0", verbose_log)
        self.assertRegex(verbose_log, r"stage: .*record_calls=66 record_samples=1")

    def test_capture_epochs_reset_continuity(self):
        with tempfile.TemporaryDirectory() as directory:
            second = Path(directory) / "second.bin"
            second.write_bytes(heartbeat(1040, 1) + iq(index=1050, sequence=1, flags=2) + iq())
            records, diagnostics = self.replay(heartbeat(990, 0) + iq(flags=1), "-", second, status=1)
        records = [r for r in records if r["record_type"] == 2]
        self.assertEqual([r["capture_epoch"] for r in records], [0, 1, 1])
        self.assertTrue(records[1]["degraded"])
        self.assertIn("missing first chunk", diagnostics)

    def test_recovery_and_truncation(self):
        records, diagnostics = self.replay(b"bad" + iq() + pps(1000, 1)[:-1], status=1)
        self.assertEqual(len(records), 1)
        self.assertIn("truncated record", diagnostics)
        self.assertIn("malformed_regions=2", diagnostics)
        records, diagnostics = self.replay(bytes(65537) + iq(), status=1)
        self.assertEqual(records, [])
        self.assertIn("resynchronization limit", diagnostics)

    def test_epoch_loss_fixture(self):
        expected = json.loads(EPOCH_LOSS.with_suffix(".expected.json").read_bytes())
        runs = (self.replay(b"", EPOCH_LOSS, status=1),
                self.replay(EPOCH_LOSS.read_bytes(), status=1))
        for records, _diagnostics in runs:
            self.assertEqual(json.dumps(records, sort_keys=True), json.dumps(expected, sort_keys=True))
        diagnostics = runs[-1][1]  # the diagnostics checks below apply to the second (in-memory) replay
        self.assertIn("malformed_regions=0", diagnostics)
        self.assertIn("incomplete_bursts=1", diagnostics)
        self.assertIn("discontinuities=1", diagnostics)
        self.assertIn("heartbeat_records=2 epoch_changes=1 iq_loss_records=1", diagnostics)
        self.assertIn("capture epoch changed", diagnostics)
        self.assertIn("missing first chunk", diagnostics)

    def test_pps_can_start_and_change_epoch(self):
        old_epoch = 2**32 - 1
        records, diagnostics = self.replay(
            pps(900, 1, old_epoch)
            + iq(flags=1)
            + heartbeat(1025, old_epoch, drops=3, health=0x17, busy=5)
            + pps(1030, 2, old_epoch)
            + iq(index=1050, sequence=1, flags=0)
            + pps(1075, 3, 0)
            + iq(index=1100, sequence=2, flags=2),
            "-", status=1,
        )
        self.assertEqual([record["capture_epoch"] for record in records], [old_epoch] * 5 + [0, 0])
        self.assertEqual(records[2]["health_flags"], 0x17)
        self.assertNotIn("degraded", records[4])
        self.assertTrue(records[-1]["degraded"])
        self.assertIn("epoch_changes=1", diagnostics)

    def test_loss_stays_with_burst_despite_continuous_chunks(self):
        data = (
            iq(flags=1)
            + iq(index=1050, sequence=1, flags=4)
            + iq(index=1100, sequence=2, flags=2)
            + iq(burst=43)
        )
        records, diagnostics = self.replay(data, status=1)
        self.assertEqual([record["loss"] for record in records], [False, True, False, False])
        self.assertEqual([record.get("degraded", False) for record in records], [False, True, True, False])
        self.assertIn("discontinuities=0 incomplete_bursts=0", diagnostics)

    def test_control_record_validation(self):
        for data, reason in (
            (heartbeat(0, 0)[:-1], "truncated record"),
            (heartbeat(0, 0, health=0x08), "reserved heartbeat health bits"),
            (header(0x11, 4, slot=1) + bytes(24), "nonzero clock metadata slot or flags"),
            (header(0x10, 4) + struct.pack("<QQQ", 0, 2**32, 0), "nonzero PPS reserved fields"),
        ):
            with self.subTest(reason=reason):
                records, diagnostics = self.replay(data, status=1)
                self.assertEqual(records, [])
                self.assertIn(reason, diagnostics)

    def test_v4_hint_fixture(self):
        records, diagnostics = self.replay(b"", "--abi", "4", HINTS)
        self.assertEqual([r["record_type"] for r in records], [0x11, 2, 0x12, 2, 0x12])
        self.assertTrue(all(r["capture_epoch"] == 7 and r["record_version"] == 1 for r in records))
        health, first, early, final, late = records
        self.assertEqual((health["capture_index"], health["health_flags"]), (2000, 0x20))
        self.assertIs(health["hint_overflow"], True)
        self.assertEqual((first["sample_index"], final["sample_index"]), (1000, 1200))
        self.assertEqual((first["chunk_sequence"], final["chunk_sequence"]), (0, 1))
        self.assertEqual((first["first"], first["last"], final["first"], final["last"]), (True, False, False, True))
        self.assertEqual(first["samples_iq"], [[1, -2], [3, -4], [5, -6], [7, -8]])
        self.assertEqual(final["samples_iq"], [[9, -10], [11, -12], [13, -14], [15, -16]])
        for chunk in (first, final):
            self.assertIs(chunk["loss"], False)
            self.assertNotIn("degraded", chunk)
        self.assertIn("hint_records=2", diagnostics)
        self.assertEqual((early["direction"], early["frame_start_index"]), ("uplink", 1300))
        self.assertEqual((early["score_numerator"], early["score_denominator"], early["score"]), (128, 256, 0.5))
        self.assertEqual((late["direction"], late["frame_start_index"]), ("downlink", 1000))
        self.assertEqual((late["score_numerator"], late["score_denominator"], late["score"]), (0, 0, None))

        # Both offsets are checked against the complete IQ burst in the fixture.
        for record, expected_offset in ((early, 6), (late, 0)):
            self.assertEqual(record["length_words"], 4)
            for chunk in (first, final):
                self.assertEqual((record["slot"], record["burst_id"]), (3, 42))
                self.assertEqual((record["slot"], record["burst_id"]), (chunk["slot"], chunk["burst_id"]))
            ticks = record["frame_start_index"] - first["sample_index"]
            offset, remainder = divmod(ticks, 50)
            self.assertEqual(remainder, 0)
            self.assertGreaterEqual(offset, 0)
            self.assertLess(offset, len(first["samples_iq"]) + len(final["samples_iq"]))
            self.assertEqual(offset, expected_offset)

    def test_v4_hint_validation(self):
        for data, reason in (
            (header(0x12, 3) + bytes(16), "invalid record length"),
            (header(0x12, 5) + bytes(32), "invalid record length"),
            (v4_hint(flags=2), "nonzero reserved v4 hint fields"),
            (v4_hint(burst_reserved=1), "nonzero reserved v4 hint fields"),
            (v4_hint(score_reserved=1), "nonzero reserved v4 hint fields"),
        ):
            with self.subTest(reason=reason):
                records, diagnostics = self.replay(data + iq(), "--abi", "4", "-", status=1)
                self.assertEqual([r["record_type"] for r in records], [2])
                self.assertIn(reason, diagnostics)
        records, diagnostics = self.replay(v4_hint()[:-1], "--abi", "4", "-", status=1)
        self.assertEqual(records, [])
        self.assertIn("truncated record", diagnostics)
        records, diagnostics = self.replay(v4_hint(slot=3), "--abi", "4", "--slot-count", "3", "-", status=1)
        self.assertEqual(records, [])
        self.assertIn("hint slot outside the configured range", diagnostics)
        records, _ = self.replay(v4_hint(index=2**64 - 1, burst=2**32 - 1, slot=255), "--abi", "4", "-")
        self.assertEqual((records[0]["slot"], records[0]["frame_start_index"], records[0]["burst_id"]),
                         (255, 2**64 - 1, 2**32 - 1))

    def test_abi_option(self):
        self.replay(b"", "--abi", "4", "-")
        for abi in ("2", "3", "5"):
            _, diagnostics = self.replay(b"", "--abi", abi, "-", status=2)
            self.assertIn("--abi must be 4", diagnostics)

    def test_v4_synthetic_acars_rings(self):
        manifest = json.loads(ACARS_MANIFEST.read_bytes())
        for case in manifest["cases"]:
            with self.subTest(fixture=case["fixture"]):
                path = ACARS_MANIFEST.parent / case["fixture"]
                ring = path.read_bytes()
                self.assertEqual(hashlib.sha256(ring).hexdigest(), case["sha256"])
                records, diagnostics = self.replay(b"", "--abi", str(manifest["replay_profile"]), path)
                self.assertIn("iq_records=243", diagnostics)
                self.assertEqual([r["record_type"] for r in records], [0x11] + [2] * 243)
                bursts = {}
                byte_offset = 0
                for record in records:
                    self.assertEqual(record["capture_epoch"], manifest["capture_epoch"])
                    self.assertEqual(record["record_version"], manifest["ring_record_version"])
                    if record["record_type"] == 2:
                        self.assertIs(record["loss"], False)
                        self.assertNotIn("degraded", record)
                        key = (record["slot"], record["burst_id"])
                        bursts.setdefault(key, []).append(record)
                        samples = b"".join(struct.pack("<hh", *pair) for pair in record["samples_iq"])
                        payload = byte_offset + 32
                        self.assertEqual(samples, ring[payload:payload + len(samples)])
                    byte_offset += record["length_words"] * 8
                self.assertEqual(byte_offset, len(ring))
                self.assertEqual(list(bursts), [(b["slot"], b["burst_id"]) for b in case["bursts"]])
                ticks_per_sample = manifest["adc_rate_hz"] // manifest["iq_rate_hz"]
                for expected in case["bursts"]:
                    chunks = bursts[expected["slot"], expected["burst_id"]]
                    self.assertEqual(sum(len(c["samples_iq"]) for c in chunks), expected["iq_sample_count"])
                    index = expected["first_sample_index"]
                    for sequence, chunk in enumerate(chunks):
                        self.assertEqual((chunk["chunk_sequence"], chunk["sample_index"]), (sequence, index))
                        self.assertEqual((chunk["first"], chunk["last"]), (sequence == 0, sequence == len(chunks) - 1))
                        index += len(chunk["samples_iq"]) * ticks_per_sample


if __name__ == "__main__":
    unittest.main()
