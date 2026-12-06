# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""End-to-end tests on generated rings (tools/synth_ring.py): IQ -> IDA -> SBD -> ACARS -> outputs.

Every ring here is synthetic (RRC-shaped DQPSK, test registrations .ZZTSTn); the ADS-C report text is
a published libacars example (fixtures/adsc/adsc_published_examples.json).
"""

import atexit
import datetime
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

from test_offline_decode import DECODER, FIXTURES, ROOT, counters, libacars_acars, run_decoder

sys.path.insert(0, str(ROOT / "tools"))
import synth_ring  # noqa: E402
from synth_ring import Ring, acars_block  # noqa: E402

SECOND = 12_500_000
SINGLE = acars_block(".ZZTST1", "Q1", "A", "SYNTHETIC SINGLE BLOCK 0123456789")


def fragment_count(payload, envelope=12):
    return -(-(envelope + len(payload)) // 20)
COMMON = ("replay", "--abi", "4", "--capture-window", "--lo-hz", "1621249998")
BOUNDED = (*COMMON, "--ida-search", "bounded", "--fallback-samples-per-second", "0")
WIDE = (*COMMON, "--ida-search", "wide-full", "--uplink")
ADSC = json.loads((FIXTURES / "adsc" / "adsc_published_examples.json").read_bytes())["cases"]
A6_PFE = next(case for case in ADSC if case["message_text"].startswith("/AUHASMO.ADS.A6-PFE"))


SPACINGS = ((2,), (5,), (16,), (1, 4), (17,))


def spaced_block(n):
    """A three-piece downlink message (12-byte envelope + 40-byte block) whose block ID is n."""
    return acars_block(".ZZTST8", "Q4", "ABCDE"[n], f"PIECES APART {n} PADDING")


def events_of(result):
    return [json.loads(line) for line in result.stdout.splitlines()]


class Rings:
    """Generated once per test run, in a temporary directory."""
    directory = None

    @classmethod
    def path(cls, name):
        if cls.directory is None:
            cls.directory = tempfile.mkdtemp(prefix="thaumas-synth-")
            atexit.register(shutil.rmtree, cls.directory, True)
            cls.build()
        return Path(cls.directory) / f"{name}.ring"

    @classmethod
    def build(cls):
        def save(name, ring):
            ring.write(Path(cls.directory) / f"{name}.ring")

        ring = Ring()
        ring.downlink_message(SINGLE, SECOND)
        save("single", ring)

        ring = Ring()
        ring.downlink_message(SINGLE, SECOND, hints=False)
        save("single_no_hints", ring)

        chain = Ring()
        for n, (block, text) in enumerate(zip("NOP", ("PART ONE " * 20, "PART TWO " * 20, "END"), strict=True)):
            chain.downlink_message(acars_block(".ZZTST4", "H1", block, text, final=block == "P"),
                                   SECOND + 2 * n * SECOND)
        save("chain", chain)

        ring = Ring()
        ring.downlink_message(acars_block(".ZZTST4", "H1", "N", "PART ONE " * 20, final=False), SECOND)
        ring.downlink_message(acars_block(".ZZTST4", "H1", "O", "PART TWO " * 20, final=False), 101 * SECOND)
        save("chain_timeout", ring)

        ring = Ring()
        ring.downlink_two_segments(acars_block(".ZZTST3", "H1", "K", "TWO SEGMENT TEST " * 12), SECOND)
        save("two_segment", ring)

        ring = Ring()
        payload = acars_block(".ZZTST3", "H1", "K", "TWO SEGMENT TEST " * 12)
        tail = payload[123:]
        ring.fragments(bytes((0x76, 0x09, 0x10, len(tail), 0x02)) + tail, SECOND, segment=True)
        save("orphan_segment", ring)

        ring = Ring()
        ring.downlink_message(acars_block(".ZZTST5", "_\x7f", "B", ""), SECOND)
        save("ack", ring)

        def adsc(text):
            return acars_block("A6-PFE", "B6", "2", text, ack="A", uplink=True)

        ring = Ring()
        ring.uplink_message(adsc(A6_PFE["message_text"]), SECOND)
        save("adsc_uplink", ring)

        broken = next(case for case in ADSC if case.get("negative"))["message_text"]
        ring = Ring()
        ring.uplink_message(adsc(broken), SECOND)
        save("adsc_bad_arinc622_crc", ring)

        block = bytearray(adsc(A6_PFE["message_text"]))
        block[-3] ^= 1
        ring = Ring()
        ring.uplink_message(bytes(block), SECOND)
        save("adsc_bad_bcs", ring)

        envelope = bytearray(synth_ring.uplink_envelope(len(block)))
        envelope[7] ^= 0xFF
        ring = Ring()
        ring.fragments(bytes(envelope) + adsc(A6_PFE["message_text"]), SECOND, uplink=True)
        save("adsc_envelope_near_miss", ring)

        # Hints before and after their bursts, out of ring order, and one fragment received twice.
        ring = Ring()
        block = acars_block(".ZZTST6", "Q2", "C", "EARLY")
        message = synth_ring.downlink_envelope(len(block)) + block
        first, second = message[:20], message[20:]
        start = SECOND + 100_000  # off the heartbeat grid: an early hint arrives within the hold time
        ring.burst(synth_ring.ida_frame(first, 0, True), start, hint_at="early", slot=9)
        bits = synth_ring.ida_frame(second, 1, False)
        ring.burst(bits, start + synth_ring.SLOT_TICKS, hint_at="late", slot=15)
        ring.burst(bits, start + synth_ring.SLOT_TICKS, hint_at="late", slot=4)
        save("early_late", ring)

        # Pieces of one message 1 to 16 slots apart, and 17 (too far).
        ring = Ring()
        for n, gaps in enumerate(SPACINGS):
            ring.downlink_message(spaced_block(n), SECOND + 2 * n * SECOND, gaps=gaps)
        save("spaced", ring)

        # Two messages on one carrier waiting for their second piece: the closer one takes it.
        ring = Ring()
        first = synth_ring.downlink_envelope(len(spaced_block(0))) + spaced_block(0)
        ring.burst(synth_ring.ida_frame(first[:20], 0, True), SECOND)
        ring.downlink_message(spaced_block(1), SECOND + 3 * synth_ring.SLOT_TICKS, gaps=(2,))
        save("closest_piece", ring)

        mixed = Ring()
        for n in range(3):
            mixed.downlink_message(acars_block(".ZZTST7", "Q3", "ABC"[n], f"MESSAGE {n} " * 6), SECOND + 3 * n * SECOND)
        mixed.uplink_message(adsc(A6_PFE["message_text"]), 12 * SECOND)
        save("mixed", mixed)


class SyntheticDecodeTests(unittest.TestCase):
    def test_every_search_decodes_a_single_block(self):
        for flags in ((*COMMON, "--ida-search", "full"), WIDE, BOUNDED, (*BOUNDED, "--search-ladder", "2"),
                      (*BOUNDED, "--search-ladder", "2", "--hint-track"),
                      (*BOUNDED, "--search-ladder", "2", "--hint-track-wide"), (*BOUNDED, "--decode-worker")):
            with self.subTest(flags=flags):
                result = run_decoder(*flags, "--acars", Rings.path("single"))
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                events = events_of(result)
                self.assertEqual(len(events), 1)
                event = events[0]
                self.assertEqual((event["direction"], event["integrity"], event["aircraft_registration"],
                                  event["label"]), ("downlink", "validated", ".ZZTST1", "Q1"))
                self.assertEqual(event["content"], {"mode": "2", "block_id": "A", "ack": "!",
                                                    "text": "SYNTHETIC SINGLE BLOCK 0123456789"})
                self.assertEqual(libacars_acars(event, "skipped")["msg_text"], event["content"]["text"])
                self.assertEqual(counters(result)["ida_crc_valid_fragments"], fragment_count(SINGLE))

    def test_fragments_and_sbd_messages(self):
        fragments = run_decoder(*BOUNDED, "--ida-fragments", Rings.path("single"))
        self.assertEqual(fragments.returncode, 0, fragments.stderr.decode())
        rows = events_of(fragments)
        count = fragment_count(SINGLE)
        self.assertEqual([(r["sequence"], r["continuation"], r["ida_crc_ok"], r["direction"]) for r in rows],
                         [(n, n < count - 1, True, "downlink") for n in range(count)])
        self.assertTrue(all(r["sync_bit_errors"] == 0 for r in rows))
        for a, b in zip(rows, rows[1:], strict=False):  # one 90 ms slot apart, within the slot tolerance
            self.assertAlmostEqual(b["sync_sample_index"] - a["sync_sample_index"], synth_ring.SLOT_TICKS, delta=12500)
        messages = run_decoder(*BOUNDED, "--sbd-messages", Rings.path("single"))
        self.assertEqual([m["payload_hex"] for m in events_of(messages)], [SINGLE.hex()])

    def test_multi_block_chain_from_iq(self):
        for flags in (WIDE, (*BOUNDED, "--search-ladder", "2")):
            with self.subTest(flags=flags):
                result = run_decoder(*flags, "--acars", Rings.path("chain"))
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                events = events_of(result)
                self.assertEqual(len(events), 1)
                self.assertEqual(events[0]["assembly"], {
                    "status": "complete", "blocks": ["N", "O", "P"], "block_text_lengths": [180, 180, 3],
                    "final_block_received": True, "leading_blocks_possibly_missing": False})
                self.assertEqual(events[0]["content"]["text"], "PART ONE " * 20 + "PART TWO " * 20 + "END")
                self.assertEqual(libacars_acars(events[0], "complete")["msg_text"], events[0]["content"]["text"])

    def test_chain_times_out(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("chain_timeout"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        events = events_of(result)
        self.assertEqual([(e["integrity"], e["assembly"]["blocks"], e["assembly"].get("reason")) for e in events],
                         [("incomplete", ["N"], "timeout"), ("incomplete", ["O"], "end_of_input")])

    def test_two_sbd_segments_join(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("two_segment"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(counters(result)["sbd_segments_joined"], 1)
        events = events_of(result)
        self.assertEqual([e["content"]["text"] for e in events], ["TWO SEGMENT TEST " * 12])

    def test_pieces_whole_slots_apart(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("spaced"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([e["content"]["block_id"] for e in events_of(result)], ["A", "B", "C", "D"])
        found = counters(result)
        self.assertEqual((found["sbd_fragments_after_gap"], found["sbd_expired"]), (4, 1))

    def test_closest_waiting_message_takes_the_piece(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("closest_piece"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([e["content"]["block_id"] for e in events_of(result)], ["B"])
        self.assertEqual((counters(result)["sbd_transport_rejected"], counters(result)["sbd_fragments_after_gap"]),
                         (0, 1))

    def test_second_segment_alone_is_an_orphan(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("orphan_segment"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual((counters(result)["sbd_segment_orphans"], counters(result)["acars_events"]), (1, 0))

    def test_acknowledgement_label(self):
        result = run_decoder(*BOUNDED, "--acars", Rings.path("ack"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        event = events_of(result)[0]
        self.assertEqual((event["label"], event["content"]["text"]), ("_d", ""))

    def test_adsc_report_in_uplink_frames(self):
        for flags in (WIDE, (*BOUNDED, "--search-ladder", "1")):
            with self.subTest(flags=flags):
                result = run_decoder(*flags, "--acars", Rings.path("adsc_uplink"))
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual(counters(result)["uplink_ida_messages"], 1)
                events = events_of(result)
                self.assertEqual(len(events), 1)
                event = events[0]
                self.assertEqual((event["direction"], event["integrity"], event["label"]),
                                 ("uplink", "validated", "B6"))
                acars = libacars_acars(event, "skipped")
                self.assertEqual((acars["flight"], acars["msg_num"], acars["msg_num_seq"]), ("TST001", "M01", "A"))
                self.assertEqual(acars["arinc622"], A6_PFE["expected_libacars"]["arinc622"])
        level0 = run_decoder(*BOUNDED, "--search-ladder", "0", "--acars", Rings.path("adsc_uplink"))
        self.assertEqual(events_of(level0), [])

    def test_adsc_failures(self):
        result = run_decoder(*WIDE, "--acars", Rings.path("adsc_bad_arinc622_crc"))
        acars = libacars_acars(events_of(result)[0], "skipped")
        self.assertIs(acars["crc_ok"], True)
        self.assertIs(acars["arinc622"]["crc_ok"], False)
        self.assertEqual(acars["arinc622"]["adsc"]["tags"], [])
        result = run_decoder(*WIDE, "--acars", Rings.path("adsc_bad_bcs"))
        self.assertEqual((events_of(result), counters(result)["acars_rejected"]), ([], 1))
        result = run_decoder(*WIDE, "--acars", Rings.path("adsc_envelope_near_miss"))
        self.assertEqual((events_of(result), counters(result)["uplink_envelope_near_misses"]), ([], 1))

    def test_bounded_search_hint_timing_and_duplicates(self):
        result = run_decoder(*BOUNDED, "--ida-fragments", Rings.path("early_late"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        rows = events_of(result)
        self.assertEqual([(r["sequence"], r["slot"]) for r in rows], [(0, 9), (1, 15)])
        metrics = counters(result)
        self.assertEqual((metrics["early_hints"], metrics["late_hints"], metrics["duplicate_ida"]), (1, 2, 1))
        sbd = run_decoder(*BOUNDED, "--sbd-messages", Rings.path("early_late"))
        self.assertEqual(len(events_of(sbd)), 1)

    def test_bounded_fallback_without_hints(self):
        plain = run_decoder(*BOUNDED, "--ida-fragments", Rings.path("single_no_hints"))
        self.assertEqual(events_of(plain), [])
        result = run_decoder(*COMMON, "--ida-search", "bounded", "--fallback-max-samples", "8192", "--ida-fragments",
                             Rings.path("single_no_hints"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        count = fragment_count(SINGLE)
        self.assertEqual(len(events_of(result)), count)
        metrics = counters(result)
        self.assertEqual((metrics["fallback_recoveries"], metrics["hint_attempts"]), (count, 0))

    def test_decode_worker_matches_the_single_thread(self):
        args = (*BOUNDED, "--search-ladder", "2", "--acars", Rings.path("mixed"))
        baseline = run_decoder(*args)
        worker = run_decoder(*args[:-2], "--decode-worker", *args[-2:])
        self.assertEqual(baseline.returncode, 0, baseline.stderr.decode())
        self.assertEqual(worker.returncode, 0, worker.stderr.decode())
        self.assertEqual(worker.stdout, baseline.stdout)
        self.assertEqual(len(events_of(worker)), 4)
        kept = {k: v for k, v in counters(baseline).items() if not k.endswith("_ns") and not k.startswith("ladder")}
        got = counters(worker)
        self.assertEqual({k: got[k] for k in kept}, kept)

    def test_worker_queue_sizing(self):
        """--worker-queue-ms converts at 30 MB/s of 160-byte records into 128-record blocks, in 64 bits."""
        for ms, blocks in ((5, 8), (100, 147), (250, 367), (1000, 1465)):
            result = run_decoder(*BOUNDED, "--acars", "--decode-worker", "--worker-queue-ms", str(ms),
                                 Rings.path("single"))
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertIn(f"capacity_blocks={blocks} ".encode(), result.stderr, ms)


class SyntheticLadderTests(unittest.TestCase):
    def test_level_zero_is_the_plain_bounded_search(self):
        for name in ("single", "mixed", "adsc_uplink"):
            plain = run_decoder(*BOUNDED, "--acars", Rings.path(name))
            level0 = run_decoder(*BOUNDED, "--search-ladder", "0", "--acars", Rings.path(name))
            self.assertEqual(level0.stdout, plain.stdout, name)

    def test_higher_levels_add_uplink(self):
        found = {}
        for level in ("0", "1", "2"):
            result = run_decoder(*BOUNDED, "--search-ladder", level, "--acars", Rings.path("mixed"))
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            found[level] = [(e["direction"], e["label"]) for e in events_of(result)]
            self.assertIn(b"ladder_found=", result.stderr)
        self.assertEqual(found["0"], [("downlink", "Q3")] * 3)
        self.assertEqual(found["1"], found["0"] + [("uplink", "B6")])
        self.assertEqual(found["2"], found["1"])

    def test_hint_track_modes(self):
        for flag, mode in (("--hint-track", b"hint_track=1"), ("--hint-track-wide", b"hint_track=2")):
            result = run_decoder(*BOUNDED, "--search-ladder", "2", flag, "--acars", Rings.path("mixed"))
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertIn(mode, result.stderr)
            self.assertEqual(len(events_of(result)), 4)

    def test_options(self):
        ring = Rings.path("single")
        for bad in (("--search-ladder", "1", "--uplink"), ("--search-ladder", "4"), ("--hint-track",),
                    ("--hint-track-wide",)):
            self.assertEqual(run_decoder(*BOUNDED, *bad, "--acars", ring).returncode, 2, bad)
        self.assertEqual(run_decoder(*COMMON, "--search-ladder", "1", "--acars", ring).returncode, 2)
        for bad in (("--search-ladder", "3"), ("--uplink", "--hint-track")):
            live = run_decoder("live", "--exclusive", "--seconds", "1", "--ida-search", "bounded", *bad)
            self.assertEqual(live.returncode, 2, bad)


class Listeners:
    def __init__(self):
        self.tcp = socket.socket()
        self.tcp.bind(("127.0.0.1", 0))
        self.tcp.listen(1)
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind(("127.0.0.1", 0))
        self.app = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.app.bind(("127.0.0.1", 0))
        self.lines, self.datagrams, self.app_datagrams = [], [], []
        self.thread = threading.Thread(target=self._accept, daemon=True)
        self.thread.start()

    def _accept(self):
        try:
            conn, _ = self.tcp.accept()
        except OSError:
            return
        data = b""
        with conn:
            while chunk := conn.recv(65536):
                data += chunk
        self.lines = data.decode().splitlines(keepends=True)

    def drain(self):
        for sock, out in ((self.udp, self.datagrams), (self.app, self.app_datagrams)):
            sock.settimeout(0.2)
            try:
                while True:
                    out.append(sock.recv(65536))
            except TimeoutError:
                pass
        self.thread.join(timeout=5)
        for sock in (self.tcp, self.udp, self.app):
            try:
                sock.close()
            except OSError:
                pass

    def args(self):
        return ["--feed", f"tcp:127.0.0.1:{self.tcp.getsockname()[1]}",
                "--feed", f"udp:127.0.0.1:{self.udp.getsockname()[1]}",
                "--feed-json", f"udp:127.0.0.1:{self.app.getsockname()[1]}", "--station", "TESTSTATION"]


def feed(ring, listeners, *extra):
    return run_decoder(*WIDE, *extra, *listeners.args(), "--acars", ring)


class SyntheticFeederTests(unittest.TestCase):
    def test_toolkit_and_application_json(self):
        listeners = Listeners()
        result = feed(Rings.path("chain"), listeners)
        listeners.drain()
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        # TCP: one object per line; UDP: one object per datagram, no newline. Same content.
        self.assertTrue(all(line.endswith("\n") for line in listeners.lines))
        self.assertTrue(all(not d.endswith(b"\n") for d in listeners.datagrams))
        tcp = [json.loads(line) for line in listeners.lines]
        udp = [json.loads(d) for d in listeners.datagrams]
        self.assertEqual(len(tcp), 3)
        self.assertEqual([t["acars"] | {"timestamp": 0} for t in tcp], [u["acars"] | {"timestamp": 0} for u in udp])
        first = tcp[0]
        self.assertEqual(list(first), ["app", "source", "acars", "freq", "level", "header"])
        self.assertEqual(first["app"]["name"], "iridium-toolkit")
        self.assertEqual(first["source"], {"transport": "iridium", "protocol": "acars", "station_id": "TESTSTATION"})
        acars = first["acars"]
        self.assertEqual(list(acars)[:5], ["timestamp", "errors", "link_direction", "block_end", "mode"])
        stamp = datetime.datetime.strptime(acars["timestamp"], "%Y-%m-%dT%H:%M:%SZ").replace(
            tzinfo=datetime.UTC)
        self.assertLess(abs((datetime.datetime.now(datetime.UTC) - stamp).total_seconds()), 60)
        self.assertEqual((acars["errors"], acars["link_direction"], acars["mode"], acars["tail"], acars["label"]),
                         (0, "downlink", "2", "ZZTST4", "H1"))
        self.assertEqual([t["acars"]["block_id"] for t in tcp], ["N", "O", "P"])
        self.assertEqual([t["acars"]["block_end"] for t in tcp], [False, False, True])
        self.assertNotIn("flight", acars)
        self.assertAlmostEqual(first["freq"], 1621249998 / 1e9 * 1e9, delta=2000)
        self.assertIs(type(first["freq"]), int)
        self.assertIsInstance(first["level"], float)
        # Application JSON: one merged event with the libacars tree under "iridium".
        app = [json.loads(d) for d in listeners.app_datagrams]
        self.assertEqual(len(app), 1)
        iridium = app[0]["iridium"]
        self.assertEqual(iridium["station"], "TESTSTATION")
        self.assertEqual(iridium["acars"]["msg_text"], "PART ONE " * 20 + "PART TWO " * 20 + "END")
        self.assertGreater(iridium["t"]["sec"], 1735689600)
        self.assertIs(type(iridium["freq"]), int)
        self.assertIn(b"feed_sent=3 ", result.stderr)

    def test_uplink_block_has_flight_and_message_number(self):
        listeners = Listeners()
        result = feed(Rings.path("adsc_uplink"), listeners)
        listeners.drain()
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        acars = json.loads(listeners.lines[0])["acars"]
        self.assertEqual((acars["link_direction"], acars["tail"], acars["label"], acars["ack"]),
                         ("uplink", "A6-PFE", "B6", "A"))
        self.assertEqual((acars["flight"], acars["message_number"]), ("TST001", "M01"))
        self.assertTrue(acars["text"].startswith("/AUHASMO.ADS.A6-PFE"))

    def test_ack_label_is_named_underscore_d(self):
        # The wire label is '_' + DEL; the toolkit feed names it "_d", as libacars does.
        listeners = Listeners()
        result = feed(Rings.path("ack"), listeners)
        listeners.drain()
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertNotIn("\\u007f", listeners.lines[0])
        self.assertEqual(json.loads(listeners.lines[0])["acars"]["label"], "_d")
        self.assertEqual(json.loads(listeners.datagrams[0])["acars"]["label"], "_d")
        self.assertEqual(json.loads(listeners.app_datagrams[0])["iridium"]["acars"]["label"], "_d")

    def test_status_files_carry_feed_counters(self):
        listeners = Listeners()
        with tempfile.TemporaryDirectory() as directory:
            result = feed(Rings.path("chain"), listeners, "--status-files", "--status-dir", directory)
            listeners.drain()
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            values = json.loads((Path(directory) / "iri_status.json").read_text())
            line = (Path(directory) / "iri_status.txt").read_text()
        summary = re.findall(rb"feed_endpoint=\d kind=(\S+) target=(\S+) feed_sent=(\d+) feed_send_errors=(\d+) "
                             rb"feed_reconnects=(\d+) feed_dropped=(\d+) feed_held_no_time=(\d+)", result.stderr)
        expected = [{"kind": k.decode(), "target": t.decode(), "connected": None if k != b"tcp" else False,
                     "sent": int(s), "dropped": int(d), "held_no_time": int(h), "reconnects": int(r), "errors": int(e)}
                    for k, t, s, e, r, d, h in summary]
        self.assertEqual(values["feeds"], expected)
        self.assertEqual([f["sent"] for f in values["feeds"]], [3, 3, 1])
        tcp, udp, app = expected
        self.assertTrue(line.endswith(f" | feed tcp:{tcp['target']} down sent 3 drop 0 held 0 rc 0"
                                      f" | feed udp:{udp['target']} sent 3 drop 0 held 0"
                                      f" | feed json-udp:{app['target']} sent 1 drop 0 held 0\n"), line)

    def test_only_wanted_kinds_are_queued(self):
        listener = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        listener.bind(("127.0.0.1", 0))
        result = run_decoder(*WIDE, "--feed", f"udp:127.0.0.1:{listener.getsockname()[1]}", "--acars",
                             Rings.path("chain"))
        listener.close()
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertIn(b"feed_queued=3 feed_queue_dropped=0", result.stderr)

    def test_options_are_validated(self):
        for bad in (["--feed", "tcp:127.0.0.1"], ["--feed-json", "tcp:127.0.0.1:1"], ["--feed", "x:1:2"]):
            self.assertEqual(run_decoder("replay", "--abi", "4", *bad, "--acars", Rings.path("single")).returncode,
                             2, bad)

    def test_sync_file_gate_holds_without_the_marker(self):
        listeners = Listeners()
        missing = os.path.join(tempfile.mkdtemp(), "iri_time_synced")
        result = feed(Rings.path("chain"), listeners, "--feed-sync-file", missing)
        listeners.tcp.close()
        listeners.drain()
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual((listeners.lines, listeners.datagrams, listeners.app_datagrams), ([], [], []))
        self.assertIn(b"no time marker at", result.stderr)
        self.assertIn(b"feed_held_no_time=3", result.stderr)
        with open(missing, "w") as marker:
            marker.write("1764436000 0.012 192.0.2.10:123 sntp\n")
        listeners = Listeners()
        result = feed(Rings.path("chain"), listeners, "--feed-sync-file", missing)
        listeners.drain()
        self.assertIn(b"time marker", result.stderr)
        self.assertEqual(len(listeners.lines), 3)


STATUS = re.compile(r"^\d+ \| i: \d+/s \| i_avg: [\d.]+/s \| q_max: \d+ \| i_ok: \d+% \| o: \d+/s \| ok: \d+% \| "
                    r"ok: \d+/s \| ok_avg: \d+% \| ok: \d+ \| ok_avg: [\d.]+/s \| d: \d+ \|\| ida: \d+/s \| "
                    r"acars: \d+/min \| backlog: [\d.]+% \| L-?\d \| cpu: \d+% \d+%$")
FRAME = re.compile(r"^IDA: \d\d:\d\d:\d\d\.\d{4} \d+ (DL|UL) -?\d+\.\d\|-?\d+\.\d\|-?\d+\.\d tag=[01]{3} cont=[01] "
                   r"seg=[01] ctr=\d len=\d+ \[[0-9a-f]{2}(\.[0-9a-f]{2})*\] CRC:OK$")


class SyntheticStatusFilesTests(unittest.TestCase):
    def test_files_after_a_replay(self):
        with tempfile.TemporaryDirectory() as directory:
            result = run_decoder(*BOUNDED, "--search-ladder", "2", "--status-files", "--status-dir", directory,
                                 "--acars", Rings.path("mixed"))
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            folder = Path(directory)
            self.assertRegex((folder / "iri_status.txt").read_text().rstrip("\n"), STATUS)
            values = json.loads((folder / "iri_status.json").read_text())
            self.assertEqual(values["level"], 2)
            frames = (folder / "iri_frames.txt").read_text().splitlines()
            downlink = fragment_count(acars_block(".ZZTST7", "Q3", "A", "MESSAGE 0 " * 6))
            self.assertEqual(len(frames), 3 * downlink + 7)
            for frame in frames:
                self.assertRegex(frame, FRAME)
            # Q8.8 log2 levels to dB: magnitude 2560 and noise 7680 give (2560 + 7680) / 256 * 3.0103.
            self.assertIn(" 120.4|90.3|30.1 ", frames[0])
            events = (folder / "iri_acars.txt").read_text().splitlines()
            self.assertEqual(len(events), 4)
            self.assertIn("ZZTST7", events[0])
            self.assertIn("A6-PFE", events[-1])
            self.assertFalse(list(folder.glob("*.tmp")))

    def test_off_by_default_and_no_effect_on_output(self):
        with tempfile.TemporaryDirectory() as directory:
            plain = run_decoder(*BOUNDED, "--acars", Rings.path("mixed"))
            with_files = run_decoder(*BOUNDED, "--status-files", "--status-dir", directory, "--acars",
                                     Rings.path("mixed"))
            self.assertEqual(plain.stdout, with_files.stdout)
            self.assertNotIn(b"status_files=", plain.stderr)


class SbdAcarsSelfTestTests(unittest.TestCase):
    def test_every_valid_acars_shaped_sbd_message_yields_acars(self):
        rings = [Rings.path(name) for name in ("single", "chain", "two_segment", "ack", "mixed")]
        result = subprocess.run(
            [sys.executable, "-B", str(ROOT / "tools" / "sbd-acars-check.py"), "--decoder", DECODER[-1],
             "--runner=" + os.environ.get("THAUMAS_TEST_RUNNER", ""), "--flags=--capture-window --ida-search wide-full",
             *map(str, rings)],
            capture_output=True, timeout=600,
        )
        self.assertEqual(result.returncode, 0, result.stdout.decode() + result.stderr.decode())
        counts = json.loads(result.stdout)["counts"]
        self.assertGreater(counts["valid"], 0)
        self.assertEqual(counts["valid_emitted"], counts["valid"])
        self.assertEqual(counts["valid_missed"], 0)
        self.assertEqual(counts["acars_blocks_without_sbd_parent"], 0)


if __name__ == "__main__":
    unittest.main()
