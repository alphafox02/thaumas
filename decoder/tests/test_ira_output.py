# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""replay --ira-output: ring-alert headers from bursts in the band that gave no IDA frame, read at their
downlink hints; aircraft output unchanged; paging never read."""

import json
import random
import sys
import tempfile
import unittest
from pathlib import Path

from test_offline_decode import ROOT, counters, run_decoder

sys.path.insert(0, str(ROOT / "tools"))
from synth_ring import Ring, acars_block  # noqa: E402

LO_HZ = 1_621_249_998
OFFSET_STEP_HZ = 12_500_000.0 / 2**32
UW = "001100000011000011110011"
# A synthetic ring alert: sat 42, beam 21, a footprint at xyz (-1158, 637, -888) in 4 km units, rai 48,
# unk 2, sb 18.
SAT, BEAM, XYZ = 42, 21, (-1158, 637, -888)


def fields(sat=SAT, beam=BEAM, xyz=XYZ, rai=48, unk=2, sb=18):
    """The header's 63 data bits in reading order."""
    data = format(sat, "07b") + format(beam, "06b") + "".join(format(v & 0xFFF, "012b") for v in xyz)
    return data + format(rai, "07b") + format(unk, "02b") + format(sb, "05b")


def encode(data):
    """The 96 interleaved header bits for 63 data bits: BCH(31,21) with generator 0x4b7 in reading
    order, an even-parity bit, codeword c on header symbols 47-c, 44-c, ..."""
    symbols = [None] * 48
    for c in range(3):
        word = int(data[21 * c : 21 * (c + 1)], 2) << 10
        remainder = word
        for bit in range(30, 9, -1):
            if remainder >> bit & 1:
                remainder ^= 0x4B7 << (bit - 10)
        word |= remainder
        bits = format(word, "031b")
        bits += str(bits.count("1") % 2)
        for k in range(16):
            symbols[47 - c - 3 * k] = bits[2 * k : 2 * k + 2]
    return "".join(symbols)


HEADER = encode(fields())
FLAGS = (
    "replay",
    "--abi",
    "4",
    "--capture-window",
    "--lo-hz",
    str(LO_HZ),
    "--ida-search",
    "bounded",
    "--fallback-samples-per-second",
    "0",
    "--search-ladder",
    "2",
    "--hint-track-wide",
    "--acars",
)


def offset_field_for(rf_hz):
    return round((LO_HZ - rf_hz) / OFFSET_STEP_HZ)


def frame(header=HEADER, symbols=432 + 12, seed=1):
    """UW, header, then random symbols standing in for the paging section (SYMBOLS in all, at least 60)."""
    rng = random.Random(seed)
    bits = UW + header
    return bits + "".join(rng.choice("01") for _ in range(2 * symbols - len(bits)))


def flip(header, flips):
    """Flip codeword bits (codeword, bit 0-31) in the interleaved header."""
    bits = list(header)
    for codeword, bit in flips:
        at = 2 * (47 - codeword - 3 * (bit // 2)) + bit % 2
        bits[at] = "1" if bits[at] == "0" else "0"
    return "".join(bits)


class IraOutputTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)

    def tearDown(self):
        self.directory.cleanup()

    def replay(self, ring, *extra, ira=True):
        ring.write(self.path / "case.ring")
        self.runs = getattr(self, "runs", 0) + 1
        out = self.path / f"case{self.runs}.ira"  # --ira-output never overwrites a file
        result = run_decoder(*FLAGS, *(("--ira-output", str(out)) if ira else ()), *extra, self.path / "case.ring")
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        lines = out.read_text().splitlines() if ira else []
        return result, [json.loads(line) for line in lines]

    def ring(self):
        """A ring alert, an unhinted one, one outside the band, a truncated one, and an ACARS message."""
        ring = Ring(epoch=6)
        self.ira_id, _, self.ira_uw = ring.burst(frame(), 1_000_000, offset_field=offset_field_for(1_626_279_000))
        ring.burst(frame(), 2_000_000, hints=False, offset_field=offset_field_for(1_626_265_000))
        ring.burst(frame(), 3_000_000, offset_field=offset_field_for(1_625_900_000))
        self.short_id, _, _ = ring.burst((UW + HEADER)[:60], 4_000_000, offset_field=offset_field_for(1_626_271_000))
        ring.downlink_message(acars_block(".ZZTST1", "H1", "A", "IRA PARITY CHECK"), 6_000_000)
        return ring

    def test_header_and_unchanged_aircraft_output(self):
        ring = self.ring()
        off, _ = self.replay(ring, ira=False)
        on, found = self.replay(ring)
        self.assertEqual(on.stdout, off.stdout)
        self.assertEqual(len(off.stdout.splitlines()), 1)  # the ACARS message
        self.assertEqual(
            [(c["kind"], c["burst_id"]) for c in found], [("ira", self.ira_id), ("ira_reject", self.short_id)]
        )
        ira, short = found
        expected = {
            "sat": SAT,
            "beam": BEAM,
            "xyz_4km": list(XYZ),
            "rai": 48,
            "unk": 2,
            "sb": 18,
            "position_type": "footprint",
            "corrected_bits": [0, 0, 0],
            "capture_epoch": 6,
            "sync_bit_errors": 0,
        }
        self.assertEqual({key: ira[key] for key in expected}, expected)
        self.assertAlmostEqual(ira["carrier_hz"], 1_626_279_000, delta=1)
        self.assertLessEqual(abs(ira["sync_sample_index"] - self.ira_uw), 50)  # within a sample
        self.assertEqual(ira["header_bits_msb_first"], UW + HEADER)  # UW and header only: no paging
        self.assertEqual(short["reason"], "truncated")
        self.assertNotIn("sat", short)
        count = counters(on)
        self.assertEqual(
            (count["ira_band_bursts"], count["ira_unhinted"], count["ira_valid"], count["ira_rejected"]), (3, 1, 1, 1)
        )

        def plain(result):  # stderr: the same lines plus the IRA summary, timing aside
            return [line for line in result.stderr.decode().splitlines() if "cpu" not in line and "ira_" not in line]

        self.assertEqual(plain(on), plain(off))

    def decode_header(self, header):
        ring = Ring(epoch=2)
        ring.burst(frame(header), 1_000_000, offset_field=offset_field_for(1_626_271_000))
        _, (found,) = self.replay(ring)
        return found

    def test_error_checks(self):
        one = self.decode_header(flip(HEADER, [(1, 5)]))
        self.assertEqual((one["kind"], one["corrected_bits"], one["beam"]), ("ira", [0, 1, 0], BEAM))
        parity_bit = self.decode_header(flip(HEADER, [(2, 31)]))
        self.assertEqual((parity_bit["kind"], parity_bit["corrected_bits"]), ("ira", [0, 0, 1]))
        spread = self.decode_header(flip(HEADER, [(0, 3), (2, 20)]))
        self.assertEqual((spread["kind"], spread["corrected_bits"], spread["sat"]), ("ira", [1, 0, 1], SAT))
        two = self.decode_header(flip(HEADER, [(0, 3), (0, 17)]))  # two in one codeword: the code's limit
        self.assertEqual((two["kind"], two["corrected_bits"], two["sat"]), ("ira", [2, 0, 0], SAT))
        six = self.decode_header(flip(HEADER, [(0, 3), (0, 17), (1, 2), (1, 30), (2, 6), (2, 11)]))
        self.assertEqual((six["kind"], six["corrected_bits"], six["beam"]), ("ira", [2, 2, 2], BEAM))
        three = self.decode_header(flip(HEADER, [(0, 3), (0, 9), (0, 17)]))
        self.assertEqual(three["kind"], "ira_reject")
        self.assertIn(three["reason"], ("bch", "parity"))

    def test_plausibility(self):
        # A valid codeword set whose rai is not 48 is rejected.
        found = self.decode_header(encode(fields(rai=47)))
        self.assertEqual((found["kind"], found["reason"]), ("ira_reject", "rai"))

    def test_never_overwrites_the_recording(self):
        ring = self.ring()
        ring.write(self.path / "capture.ring")
        before = (self.path / "capture.ring").read_bytes()
        other = self.path / "notes.txt"
        other.write_text("keep me")
        for target in (self.path / "capture.ring", other):
            with self.subTest(target=target.name):
                result = run_decoder(*FLAGS, "--ira-output", str(target), self.path / "capture.ring")
                self.assertEqual(result.returncode, 1)
                self.assertIn(b"never overwrites", result.stderr)
                self.assertEqual(result.stdout, b"")
        self.assertEqual((self.path / "capture.ring").read_bytes(), before)
        self.assertEqual(other.read_text(), "keep me")

    def test_rotation_keeps_two_files_of_whole_lines(self):
        ring = Ring(epoch=3)
        ids = [
            ring.burst(frame(), 1_000_000 * (k + 1), offset_field=offset_field_for(1_626_271_000))[0] for k in range(6)
        ]
        ring.write(self.path / "six.ring")
        out = self.path / "six.ira"
        result = run_decoder(*FLAGS, "--ira-output", str(out), "--ira-rotate-bytes", "1000", self.path / "six.ring")
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        older = Path(str(out) + ".1")
        newest = [json.loads(line) for line in out.read_text().splitlines()]
        previous = [json.loads(line) for line in older.read_text().splitlines()]
        self.assertEqual([c["burst_id"] for c in previous + newest], ids[-len(previous + newest) :])
        self.assertLess(len(previous + newest), 6)  # the oldest lines went with the earlier rotations
        self.assertTrue(all(c["kind"] == "ira" for c in previous + newest))
        count = counters(result)
        self.assertGreaterEqual(count["ira_rotations"], 2)
        self.assertEqual((count["ira_valid"], count["ira_write_errors"]), (6, 0))

    def test_status_counters_only_when_on(self):
        ring = self.ring()
        ring.write(self.path / "status.ring")
        for name, extra in (("off", ()), ("on", ("--ira-output", str(self.path / "status.ira")))):
            folder = self.path / name
            folder.mkdir()
            result = run_decoder(
                *FLAGS[:-1], "--status-files", "--status-dir", str(folder), *extra, "--acars", self.path / "status.ring"
            )
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            values = json.loads((folder / "iri_status.json").read_text())
            text = (folder / "iri_status.txt").read_text()
            if name == "off":
                self.assertNotIn("ira", values)
                self.assertNotIn("ira:", text)
            else:
                self.assertEqual(values["ira"], {"valid": 1, "rejected": 1, "no_sync": 0, "unhinted": 1})
                self.assertIn("| ira: valid 1 rejected 1 no_sync 0 unhinted 1", text)

    def test_live_options(self):
        handoff = b"--exclusive requires a confirmed single-consumer handoff"
        target = self.path / "live.ira"
        for flags, refusal in (
            (("--ira-output", str(target)), b"--ira-output and --feed-ira require --lo-hz and --ida-search bounded"),
            (
                ("--lo-hz", "1621249998", "--ida-search", "full", "--ira-output", str(target)),
                b"--ira-output and --feed-ira require --lo-hz and --ida-search bounded",
            ),
            (("--lo-hz", "1621249998", "--ira-band", "1626200000", "1626350000"), b"--ira-band requires --ira-output"),
            (("--lo-hz", "1621249998", "--ira-output", str(target), "--ira-band", "2", "1"), b"--ira-band needs"),
            (("--lo-hz", "1621249998", "--ira-output", str(target), "--ira-rotate-bytes", "0"), b"needs a positive"),
            (("--lo-hz", "1621249998", "--ira-output", str(target), "--ira-rotate-bytes", "65536"), handoff),
        ):
            with self.subTest(flags=flags):
                result = run_decoder("live", "--seconds", "1", *flags)
                self.assertEqual(result.returncode, 2)
                self.assertIn(refusal, result.stderr)
        self.assertFalse(target.exists())  # nothing is created before the live handoff

    def test_band_option(self):
        _, found = self.replay(self.ring(), "--ira-band", "1626270000", "1626275000")
        self.assertEqual([c["burst_id"] for c in found], [self.short_id])

    def test_inputs_share_one_file(self):
        self.ring().write(self.path / "a.ring")
        self.ring().write(self.path / "b.ring")
        out = self.path / "both.ira"
        result = run_decoder(*FLAGS, "--ira-output", str(out), self.path / "a.ring", self.path / "b.ring")
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(out.read_text().splitlines()), 4)

    def test_option_errors(self):
        for arguments in (
            ("replay", "--abi", "4", "--lo-hz", str(LO_HZ), "--ida-fragments", "--ira-output", "x"),
            ("replay", "--abi", "4", "--ida-search", "bounded", "--acars", "--ira-output", "x"),
            (
                "replay",
                "--abi",
                "4",
                "--lo-hz",
                "1",
                "--ida-search",
                "bounded",
                "--acars",
                "--ira-band",
                "2",
                "1",
                "--ira-output",
                "x",
            ),
            ("replay", "--abi", "4", "--lo-hz", "1", "--ida-search", "bounded", "--acars", "--ira-band", "1", "2"),
        ):
            with self.subTest(arguments=arguments):
                result = run_decoder(*arguments, "/dev/null")
                self.assertEqual(result.returncode, 2)
                self.assertIn(b"--ira-", result.stderr)


if __name__ == "__main__":
    unittest.main()
