# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""PPS time (pps_clock.c) end to end on generated rings: PPS records plus ACARS bursts, replayed
with --pps-anchor standing in for the live board's sample index and synced clock."""

import calendar
import json
import re
import shutil
import sys
import tempfile
import time
import unittest
from pathlib import Path

from test_offline_decode import ROOT, counters, run_decoder

sys.path.insert(0, str(ROOT / "tools"))
from synth_ring import Ring, acars_block  # noqa: E402

SECOND = 12_500_000
RATE = 12_499_990.4  # ticks per second of a -0.77 ppm oscillator, as measured on a board
FIRST_EDGE = SECOND // 2
FIRST_COUNT = 1137
UTC0 = 1_796_328_543  # the UTC second of the first edge
WALL_AHEAD_NS = 40_000_000  # the anchor's wall clock is 40 ms ahead of GPS
BLOCK = acars_block(".ZZPPS1", "Q1", "A", "PPS TIMED BLOCK 0123456789")
COMMON = ("replay", "--abi", "4", "--capture-window", "--lo-hz", "1621249998")


def edge(k):
    return FIRST_EDGE + round(k * RATE)


def anchor(ahead_ns=WALL_AHEAD_NS):
    return f"{FIRST_EDGE}@{UTC0}.{ahead_ns:09d}"


def utc_ns(text):
    match = re.fullmatch(r"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d)\.(\d{9})Z", text)
    seconds = calendar.timegm(time.strptime(match[1], "%Y-%m-%dT%H:%M:%S"))
    return seconds * 1_000_000_000 + int(match[2])


def expected_ns(sync_index):
    """UTC of SYNC_INDEX by the newest edge at or before it (all rings here start with edges)."""
    k = max(k for k in range(200) if edge(k) <= sync_index)
    return (UTC0 + k) * 1_000_000_000 + (sync_index - edge(k)) / RATE * 1e9


def lines(result):
    return [json.loads(line) for line in result.stdout.splitlines()]


class PpsTime(unittest.TestCase):
    directory = None

    @classmethod
    def setUpClass(cls):
        cls.directory = Path(tempfile.mkdtemp(prefix="thaumas-pps-"))

        def ring(name, edges, message_at, shifted=None):
            r = Ring()
            for k in edges:
                r.pps(edge(k) + (shifted or {}).get(k, 0), FIRST_COUNT + k)
            r.downlink_message(BLOCK, message_at)
            r.write(cls.directory / f"{name}.ring")

        ring("locked", range(12), 3 * SECOND + 123_457)
        ring("holdover", range(5), 9 * SECOND)
        ring("lost", range(5), 20 * SECOND)
        ring("rate_jump", range(12), 8 * SECOND, shifted={3: 1000})
        gap = Ring()  # 13 pulses missing after edge 4: the FPGA's count goes on from 4 at edge 18
        for n, k in enumerate([*range(5), *range(18, 25)]):
            gap.pps(edge(k), FIRST_COUNT + n)
        gap.downlink_message(BLOCK, 10 * SECOND)
        gap.downlink_message(acars_block(".ZZPPS2", "Q1", "B", "AFTER THE GAP"), 20 * SECOND)
        gap.write(cls.directory / "gap.ring")
        ring("one_edge", range(1), FIRST_EDGE + 100)
        empty = Ring()
        empty.downlink_message(BLOCK, 3 * SECOND + 123_457)
        empty.write(cls.directory / "no_pps.ring")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.directory, ignore_errors=True)

    def replay(self, name, *options):
        result = run_decoder(*COMMON, *options, str(self.directory / f"{name}.ring"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        return result

    def test_fragments_and_event_carry_pps_time(self):
        fragments = lines(self.replay("locked", "--ida-fragments", "--pps-anchor", anchor()))
        self.assertGreater(len(fragments), 1)
        for fragment in fragments:
            self.assertEqual(fragment["time_quality"], "pps_locked")
            self.assertAlmostEqual(utc_ns(fragment["rx_time_utc"]), expected_ns(fragment["sync_sample_index"]),
                                   delta=200)
        result = self.replay("locked", "--acars", "--pps-anchor", anchor())
        [event] = lines(result)
        self.assertEqual(event["time_quality"], "pps_locked")
        self.assertEqual(event["rx_time_utc"], fragments[0]["rx_time_utc"])
        self.assertIsNone(event["report_time_utc"])
        stats = counters(result)
        self.assertEqual((stats["pps_edges"], stats["pps_labelled"], stats["pps_rate_rejects"]), (12, 12, 0))
        offset = float(re.search(r"pps_clock_offset_ms=(-?[\d.]+)", result.stderr.decode())[1])
        self.assertAlmostEqual(offset, WALL_AHEAD_NS / 1e6, delta=0.001)
        ppm = float(re.search(r"pps_ppm=(-?[\d.]+)", result.stderr.decode())[1])
        self.assertAlmostEqual(ppm, (RATE / SECOND - 1) * 1e6, delta=0.01)

    def test_without_anchor_or_pps_nothing_changes(self):
        for name, options in (("locked", ()), ("no_pps", ("--pps-anchor", anchor()))):
            with self.subTest(name=name):
                fragments = lines(self.replay(name, "--ida-fragments", *options))
                self.assertTrue(fragments)
                self.assertFalse(any("rx_time_utc" in f or "time_quality" in f for f in fragments))
                result = self.replay(name, "--acars", *options)
                [event] = lines(result)
                self.assertIsNone(event["rx_time_utc"])
                self.assertEqual(event["time_quality"], "unanchored")
        stats = counters(self.replay("locked", "--acars"))
        self.assertEqual((stats["pps_edges"], stats["pps_unlabelled"], stats["pps_labelled"]), (12, 12, 0))
        self.assertNotIn("pps_edges", self.replay("no_pps", "--acars").stderr.decode())

    def test_holdover_then_unanchored(self):
        [event] = lines(self.replay("holdover", "--acars", "--pps-anchor", anchor()))
        self.assertEqual(event["time_quality"], "holdover")
        self.assertAlmostEqual(utc_ns(event["rx_time_utc"]), expected_ns(event["sync_sample_index"]), delta=1000)
        [event] = lines(self.replay("lost", "--acars", "--pps-anchor", anchor()))
        self.assertEqual(event["time_quality"], "unanchored")
        self.assertIsNone(event["rx_time_utc"])
        [event] = lines(self.replay("one_edge", "--acars", "--pps-anchor", anchor()))
        self.assertEqual(event["time_quality"], "unanchored")

    def test_bad_interval_restarts_the_clock(self):
        result = self.replay("rate_jump", "--acars", "--pps-anchor", anchor())
        stats = counters(result)
        self.assertEqual(stats["pps_rate_rejects"], 2)  # into and out of the shifted edge
        [event] = lines(result)
        self.assertEqual(event["time_quality"], "pps_locked")
        self.assertAlmostEqual(utc_ns(event["rx_time_utc"]), expected_ns(event["sync_sample_index"]), delta=200)

    def test_missed_pulses_are_a_gap(self):
        result = self.replay("gap", "--acars", "--pps-anchor", anchor())
        stats = counters(result)
        self.assertEqual((stats["pps_gaps"], stats["pps_missed_edges"], stats["pps_rate_rejects"]), (1, 13, 0))
        during, after = lines(result)
        self.assertEqual(during["time_quality"], "holdover")  # 5.5 s after the last edge before the gap
        self.assertEqual(after["time_quality"], "pps_locked")
        self.assertAlmostEqual(utc_ns(after["rx_time_utc"]), expected_ns(after["sync_sample_index"]), delta=200)

    def test_anchor_must_name_the_second(self):
        result = self.replay("locked", "--acars", "--pps-anchor", anchor(400_000_000))
        stats = counters(result)
        self.assertEqual((stats["pps_ambiguous"], stats["pps_labelled"]), (12, 0))
        [event] = lines(result)
        self.assertIsNone(event["rx_time_utc"])
        # 0.7 s ahead names the next second for every edge: consistent, so accepted (and one second late).
        [event] = lines(self.replay("locked", "--acars", "--pps-anchor", anchor(700_000_000)))
        self.assertAlmostEqual(utc_ns(event["rx_time_utc"]), expected_ns(event["sync_sample_index"]) + 1e9,
                               delta=200)

    def test_status_files_show_pps(self):
        with tempfile.TemporaryDirectory() as directory:
            self.replay("locked", "--acars", "--pps-anchor", anchor(), "--status-files", "--status-dir", directory)
            folder = Path(directory)
            line = (folder / "iri_status.txt").read_text()
            self.assertRegex(line, r"\| cpu: \d+% \d+% \| pps: locked -0\.771 ppm clock 40\.000 ms\n$")
            self.assertEqual(json.loads((folder / "iri_status.json").read_text())["pps"],
                             {"state": "locked", "ppm": -0.771, "clock_offset_ms": 40.0})
            # The status page lists fragments and events at their PPS time (UTC0 + 2 s here).
            self.assertTrue((folder / "iri_acars.txt").read_text().startswith("20:09:05 DL ZZPPS1"))
            self.assertTrue((folder / "iri_frames.txt").read_text().startswith("IDA: 20:09:05.5115 "))
            self.replay("no_pps", "--acars", "--status-files", "--status-dir", directory)
            self.assertNotIn("pps", (folder / "iri_status.txt").read_text())
            self.assertNotIn("pps", json.loads((folder / "iri_status.json").read_text()))

    def test_anchor_syntax(self):
        for bad in ("", "12", "12@", "@5", "x@5", "12@5.x", "-1@5", "12@-5"):
            with self.subTest(bad=bad):
                result = run_decoder(*COMMON, "--pps-anchor", bad, str(self.directory / "locked.ring"))
                self.assertEqual(result.returncode, 2)
                self.assertIn(b"--pps-anchor needs", result.stderr)


if __name__ == "__main__":
    unittest.main()
