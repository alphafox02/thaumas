# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
import json
import os
import re
import shlex
import struct
import subprocess
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "fixtures"
SYNTHETIC = FIXTURES / "synthetic_acars_downlink.expected.json"
DOWNLINK_SYNC = "001100000011000011110011"
DECODER = shlex.split(os.environ.get("THAUMAS_TEST_RUNNER", "")) + [
    os.environ.get("THAUMAS_TEST_DECODER", str(ROOT / "thaumas-decoder"))
]


def libacars_acars(event, reassembly):
    """The event's application ACARS node without libacars' "reassembly" field (added in libacars 2.2.2;
    the reference outputs predate it). When the field is present it must read REASSEMBLY."""
    acars = dict(event["application"]["acars"])
    status = acars.pop("reassembly", reassembly)
    if status != reassembly:
        raise AssertionError(f"libacars reassembly {status!r}, expected {reassembly!r}")
    return acars


def run_decoder(*arguments, data=b""):
    return subprocess.run(
        [*DECODER, *arguments], input=data, capture_output=True, timeout=120,
    )


def counters(result):
    return {key: int(value) for key, value in re.findall(r"\b(\w+)=(\d+)", result.stderr.decode())}


def bounded_fixture(path=FIXTURES / "synthetic_acars_downlink_good.ring"):
    data = path.read_bytes()
    bursts = {}
    offset = 0
    while offset < len(data):
        words = struct.unpack_from("<H", data, offset + 4)[0]
        record = data[offset:offset + words * 8]
        if record[2] == 2:
            burst = struct.unpack_from("<I", record, 16)[0]
            bursts.setdefault(burst, []).append(record)
        offset += words * 8
    return bursts


def search_heartbeat(index, epoch):
    return struct.pack("<HBBHBBQIIII", 0x1d1d, 0x11, 1, 4, 0, 0, index, epoch, 0, 0, 0)


def search_hint(index, burst, slot, uplink=False):
    return struct.pack("<HBBHBBQIIHHI", 0x1d1d, 0x12, 1, 4, slot, uplink, index, burst, 0, 1, 1, 0)


BOUNDED_ARGS = ("replay", "--abi", "4", "--capture-window", "--ida-search", "bounded", "--ida-fragments")


class OfflineDecodeTests(unittest.TestCase):


    def test_capture_window_still_reports_gaps_inside_the_window(self):
        def chunk(flags, sequence, index):
            return struct.pack("<HBBHBBQIHHQhh4x", 0x1d1d, 2, 1, 5, 0, flags,
                               index, 42, sequence, 1, 0, 1, -2)

        leading = chunk(6, 31, 1000)
        first = chunk(1, 0, 2000)
        gapped = chunk(2, 2, 2100)
        result = run_decoder("replay", "--abi", "4", "--capture-window", "--summary", "-",
                             data=bytes(8) + leading + first + gapped)
        self.assertEqual(result.returncode, 1)
        got = counters(result)
        for key in ("leading_chunks", "sequence_gaps", "index_gaps", "leading_loss_flags", "incomplete_bursts"):
            self.assertEqual(got[key], 1)
        self.assertEqual(got["iq_loss_records"], 0)  # the loss flag is on the leading chunk
        self.assertEqual(got["initial_resync_bytes"], 8)
        self.assertEqual(got["open_at_end"], 0)

    def test_synthetic_downlink_frame_bits_and_application_crc(self):
        manifest = json.loads(SYNTHETIC.read_bytes())
        for case in manifest["cases"]:
            with self.subTest(fixture=case["fixture"]):
                result = run_decoder("replay", "--abi", "4", "--frames", FIXTURES / case["fixture"])
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                got = {(frame["slot"], frame["burst_id"]): frame
                       for frame in map(json.loads, result.stdout.splitlines())}
                self.assertEqual(len(got), len(case["bursts"]))
                for expected in case["bursts"]:
                    frame = got[expected["slot"], expected["burst_id"]]
                    self.assertEqual(frame["frame_bits_msb_first"], expected["frame_bits_msb_first"])
                    self.assertEqual(frame["frame_direction"], expected["frame_direction"])
                    self.assertEqual(frame["first_iq_sample_index"], expected["first_sample_index"])
                    self.assertEqual(frame["kind"], "frame_candidate")
                    fragment = run_decoder("decode-ida", frame["frame_bits_msb_first"])
                    self.assertEqual(fragment.returncode, 0, fragment.stderr.decode())
                    self.assertEqual(json.loads(fragment.stdout), {
                        "kind": "ida_fragment", "sequence": expected["ida_fragment_index"],
                        "continuation": expected["ida_continuation"], "payload_hex": expected["ida_fragment_hex"],
                        "crc_ok": True,
                    })

                result = run_decoder("decode-sbd", case["sbd_payload_hex"])
                events = list(map(json.loads, result.stdout.splitlines()))
                self.assertEqual(len(events), case["expected_accepted_aircraft_events"])
                oracle = case["reference_acars"]
                if oracle["crc_ok"]:
                    self.assertEqual(result.returncode, 0, result.stderr.decode())
                    self.assertEqual(events[0]["integrity"], "validated")
                    self.assertEqual(events[0]["aircraft_registration"], oracle["reg"])
                    self.assertEqual(events[0]["label"], oracle["label"])
                    self.assertEqual(events[0]["content"], {
                        "mode": oracle["mode"], "block_id": oracle["blk_id"],
                        "ack": oracle["ack"], "text": oracle["msg_text"],
                    })
                else:
                    self.assertIs(oracle["err"], False)
                    self.assertEqual(result.returncode, 1)
                    self.assertIn(b"ACARS checksum mismatch", result.stderr)

                complete = run_decoder("replay", "--abi", "4", "--synthetic-acars", FIXTURES / case["fixture"])
                self.assertEqual(complete.returncode, result.returncode, complete.stderr.decode())
                self.assertEqual(counters(complete)["ida_crc_valid_fragments"], 3)
                for event in events:
                    event["capture_epoch"] = manifest["capture_epoch"]
                self.assertEqual(list(map(json.loads, complete.stdout.splitlines())), events)
                if not oracle["crc_ok"]:
                    self.assertIn(b"ACARS checksum mismatch", complete.stderr)

    def test_ida_crc_rejects_a_changed_systematic_bit(self):
        frame = json.loads(SYNTHETIC.read_bytes())["cases"][0]["bursts"][0]["frame_bits_msb_first"]
        changed = frame[:133] + ("1" if frame[133] == "0" else "0") + frame[134:]
        result = run_decoder("decode-ida", changed)
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stdout, b"")
        self.assertIn(b"IDA checksum mismatch", result.stderr)


    def test_bounded_rejects_cross_epoch_wrong_key_and_expired_hints(self):
        burst = bounded_fixture()[10]
        data = b"".join((
            search_heartbeat(0, 7), search_hint(500, 10, 0),
            search_heartbeat(0, 8), search_hint(500, 10, 1), search_hint(500, 10, 0, uplink=True),
            *burst, search_hint(501, 10, 0),
            search_heartbeat(750000, 8), search_hint(500, 10, 0),
        ))
        result = run_decoder(*BOUNDED_ARGS, "--fallback-samples-per-second", "0", "-", data=data)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout, b"")
        self.assertEqual(counters(result)["early_hints"], 0)
        self.assertEqual(counters(result)["late_hints"], 0)
        self.assertEqual(counters(result)["rejected_hints"], 2)

    def test_bounded_counts_budget_and_cap_per_capture_second(self):
        bursts = bounded_fixture()
        data = b"".join((search_heartbeat(0, 7), *bursts[10], *bursts[20], *bursts[30]))
        result = run_decoder(*BOUNDED_ARGS, "--fallback-samples-per-second", "1911",
                             "--fallback-max-samples", "1911", "-", data=data)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        metrics = counters(result)
        self.assertEqual((metrics["fallback_attempts"], metrics["fallback_budget_skips"]), (1, 2))
        self.assertEqual((metrics["fallback_samples"], metrics["fallback_capped"]), (1911, 1))
        next_second = run_decoder(*BOUNDED_ARGS, "--fallback-samples-per-second", "1911",
                                  "--fallback-max-samples", "1911", "-",
                                  data=data + search_heartbeat(12500000, 7))
        self.assertEqual(next_second.returncode, 0, next_second.stderr.decode())
        metrics = counters(next_second)
        self.assertEqual((metrics["fallback_attempts"], metrics["fallback_budget_skips"]), (2, 1))


    def test_live_requires_explicit_handoff(self):
        for flags, diagnostic in (
            ((), b"--exclusive requires a confirmed single-consumer handoff"),
            (("--ring-batch", "--ring-copy-64"), b"--exclusive requires a confirmed single-consumer handoff"),
            (("--exclusive", "--ring-copy-64"), b"--ring-copy-64 requires --ring-batch"),
        ):
            with self.subTest(flags=flags):
                result = run_decoder("live", "--seconds", "1", *flags)
                self.assertEqual(result.returncode, 2)
                self.assertIn(diagnostic, result.stderr)

    def test_live_defaults_to_bounded_search(self):
        """Options that need the bounded search pass without --ida-search; --ida-search full refuses them.
        Without --exclusive, live stops at the handoff check, after the search checks, before any device."""
        handoff = b"--exclusive requires a confirmed single-consumer handoff"
        for flags, refusal in (
            (("--search-ladder", "2"), b"--search-ladder requires --ida-search bounded"),
            (("--hint-track",), b"--hint-track[-wide] needs the search ladder"),
            (("--fallback-samples-per-second", "0"), b"fallback settings require --ida-search bounded"),
            (("--ring-batch", "--decode-worker", "--fallback-samples-per-second", "0"),
             b"fallback settings require --ida-search bounded"),
        ):
            with self.subTest(flags=flags):
                default = run_decoder("live", "--seconds", "1", *flags)
                self.assertEqual(default.returncode, 2)
                self.assertIn(handoff, default.stderr)
                explicit = run_decoder("live", "--seconds", "1", "--ida-search", "bounded", *flags)
                self.assertEqual((explicit.returncode, explicit.stderr), (default.returncode, default.stderr))
                full = run_decoder("live", "--seconds", "1", "--ida-search", "full", *flags)
                self.assertEqual(full.returncode, 2)
                self.assertIn(refusal, full.stderr)


class NoiseFreeAcquisitionTests(unittest.TestCase):
    def test_full_search_locks_on_noise_free_synthetic_bursts(self):
        """Near-silent lead-in windows correlate perfectly on noise-free IQ; they must not fill the list."""
        case = json.loads(SYNTHETIC.read_bytes())["cases"][0]
        result = run_decoder("replay", "--abi", "4", "--capture-window", "--ida-search", "full",
                             "--ida-fragments", FIXTURES / "synthetic_acars_downlink_good.ring")
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        fragments = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual([f["payload_hex"] for f in fragments],
                         [b["ida_fragment_hex"] for b in case["bursts"]])


class TakeoverStaleBufferTests(unittest.TestCase):
    """--takeover-sample-index applies the reader rule for a saved live-edge capture."""


    def test_takeover_index_requires_a_capture_window(self):
        result = run_decoder("replay", "--abi", "4", "--takeover-sample-index", "5", "--summary", "-")
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
