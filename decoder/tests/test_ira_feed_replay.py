# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""replay --feed-ira: valid ring-alert headers as JSON datagrams to their own UDP endpoint, held when
corrected until another decode confirms them; never on the ACARS feeds; aircraft output unchanged.
Synthetic rings only: headers built by test_ira_output.encode."""

import json
import socket
import sys
import tempfile
import time
import unittest
from pathlib import Path

from test_ira_output import BEAM, FLAGS, SAT, XYZ, encode, fields, flip, frame, offset_field_for
from test_offline_decode import ROOT, counters, run_decoder

sys.path.insert(0, str(ROOT / "tools"))
from synth_ring import Ring, acars_block  # noqa: E402

SECOND = 12_500_000
UTC0 = 1_796_616_700
CARRIER = 1_626_271_000


def header(sat=SAT, beam=BEAM, xyz=XYZ):
    return encode(fields(sat, beam, xyz))


class Listener:
    """A UDP socket on 127.0.0.1 that collects datagrams."""

    def __init__(self):
        self.socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.socket.bind(("127.0.0.1", 0))
        self.socket.settimeout(0.3)
        self.target = f"udp:127.0.0.1:{self.socket.getsockname()[1]}"

    def take(self):
        datagrams = []
        while True:
            try:
                datagrams.append(self.socket.recv(65536))
            except TimeoutError:
                return datagrams

    def close(self):
        self.socket.close()


class IraFeedReplay(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name)
        self.listeners = []

    def tearDown(self):
        for listener in self.listeners:
            listener.close()
        self.directory.cleanup()

    def listener(self):
        listener = Listener()
        self.listeners.append(listener)
        return listener

    def ring(self, pps=True):
        """PPS edges every second from 0 to 12 s (unless PPS is false), ring alerts and one ACARS message:
        A clean (sat 42 beam 21) at 1 s; B the same, one bit corrected, at 3 s (A confirms it);
        C sat 21, one bit corrected, at 4 s, seen nowhere else; D sat 30 beam 5, corrected, at 6 s,
        confirmed by E, clean and 5 units away, at 8 s (sent after E, once no nearer decode can come)."""
        ring = Ring(epoch=6)
        for k in range(13 if pps else 0):
            ring.pps(k * SECOND, 500 + k)
        field = offset_field_for(CARRIER)
        a = header()
        self.a = ring.burst(frame(a), 1 * SECOND, offset_field=field)[2]
        self.b = ring.burst(frame(flip(a, [(1, 5)])), 3 * SECOND, offset_field=field)[2]
        ring.burst(frame(flip(header(21, 10, (-1150, 640, -890)), [(0, 4)])), 4 * SECOND, offset_field=field)
        self.d = ring.burst(frame(flip(header(30, 5, (900, -1300, 200)), [(2, 7)])), 6 * SECOND, offset_field=field)[2]
        self.e = ring.burst(frame(header(30, 5, (903, -1304, 200))), 8 * SECOND, offset_field=field)[2]
        ring.downlink_message(acars_block(".ZZTST1", "H1", "A", "IRA FEED PARITY"), 10 * SECOND)
        return ring

    def replay(self, ring, *extra, anchor=True):
        ring.write(self.path / "case.ring")
        anchored = ("--pps-anchor", f"0@{UTC0}") if anchor else ()
        result = run_decoder(*FLAGS, *anchored, *extra, self.path / "case.ring")
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        return result

    def test_expected_messages_and_hold_rule(self):
        listener = self.listener()
        result = self.replay(self.ring(), "--feed-ira", listener.target, "--station", "TEST1")
        datagrams = listener.take()
        self.assertTrue(all(d.endswith(b"}\n") and d.count(b"\n") == 1 for d in datagrams))  # compact, one line
        messages = [json.loads(d) for d in datagrams]
        found = [(m["iridium"]["ira"]["sat"], m["iridium"]["ira"]["corrected_bits"]) for m in messages]
        self.assertEqual(found, [(42, 0), (42, 1), (30, 0), (30, 1)])  # D late, after E; never C
        a, b, e, d = (m["iridium"] for m in messages)
        self.assertEqual(set(a), {"app", "station", "t", "freq", "sig_level", "ira"})
        self.assertEqual(a["app"], {"name": "thaumas-decoder", "ver": "0.1"})
        self.assertEqual(a["station"], "TEST1")
        self.assertAlmostEqual(a["ira"].pop("freq_sigma_hz"), 1.4, delta=0.1)  # the floor: a clean synthetic burst
        self.assertEqual(
            a["ira"],
            {
                "sat": 42,
                "beam": 21,
                "position_type": "footprint",
                "lat": -33.897,
                "lon": 151.185,
                "xyz_km": [-4632, 2548, -3552],
                "sb": 18,
                "corrected_bits": 0,
                "time_quality": "pps_locked",
            },
        )
        self.assertAlmostEqual(a["freq"], CARRIER, delta=150)
        self.assertIsInstance(a["freq"], int)
        self.assertIsInstance(a["sig_level"], float)
        # t: each burst's own PPS time (the anchor puts sample index 0 at UTC0), D's too though sent late.
        for message, tick in ((a, self.a), (b, self.b), (d, self.d), (e, self.e)):
            t = message["t"]["sec"] + message["t"]["usec"] / 1e6
            self.assertAlmostEqual(t, UTC0 + tick / SECOND, delta=1e-4)
        count = counters(result)
        self.assertEqual(
            (
                count["ira_feed_sent"],
                count["ira_feed_held"],
                count["ira_feed_confirmed"],
                count["ira_feed_unconfirmed_dropped"],
                count["ira_feed_thinned"],
                count["ira_feed_send_errors"],
                count["ira_feed_no_time"],
                count["ira_feed_decode_time"],
                count["ira_feed_contradicted"],
            ),
            (4, 3, 2, 1, 0, 0, 0, 0, 0),
        )
        self.assertEqual(count["ira_valid"], 5)

    def test_aircraft_output_unchanged(self):
        ring = self.ring()
        off = self.replay(ring)
        listener = self.listener()
        on = self.replay(ring, "--feed-ira", listener.target)
        self.assertEqual(on.stdout, off.stdout)
        self.assertEqual(len(off.stdout.splitlines()), 1)

        def plain(result):  # the same stderr lines plus the IRA summaries, timing aside
            return [line for line in result.stderr.decode().splitlines() if "cpu" not in line and "ira_" not in line]

        self.assertEqual(plain(on), plain(off))

    def test_never_on_the_acars_feeds(self):
        ira, application, toolkit = self.listener(), self.listener(), self.listener()
        self.replay(self.ring(), "--feed-ira", ira.target, "--feed-json", application.target, "--feed", toolkit.target)
        self.assertEqual(len(ira.take()), 4)
        for listener in (application, toolkit):
            datagrams = listener.take()
            self.assertEqual(len(datagrams), 1)  # the ACARS message only
            self.assertIn(b'"acars"', datagrams[0])
            self.assertNotIn(b'"ira"', datagrams[0])

    def test_unsynced_clock_sends_nothing(self):
        listener = self.listener()
        result = self.replay(
            self.ring(), "--feed-ira", listener.target, "--feed-sync-file", str(self.path / "no-marker")
        )
        self.assertEqual(listener.take(), [])
        count = counters(result)
        self.assertEqual((count["ira_feed_sent"], count["ira_feed_no_time"]), (0, 4))

    def test_decode_time_without_pps_or_sample_clock(self):
        listener = self.listener()
        before = time.time()
        result = self.replay(self.ring(), "--feed-ira", listener.target, anchor=False)
        after = time.time()
        messages = [json.loads(d)["iridium"] for d in listener.take()]
        self.assertEqual(len(messages), 4)
        for message in messages:  # the system clock when each was decoded
            t = message["t"]["sec"] + message["t"]["usec"] / 1e6
            self.assertTrue(before - 1 <= t <= after + 1)
            self.assertEqual(message["ira"]["time_quality"], "decode_time")
        self.assertEqual(counters(result)["ira_feed_decode_time"], 5)  # every valid decode, sent or not

    def test_system_clock_at_the_burst_without_pps(self):
        """No PPS records: the (sample index, system clock) pair (live: read from the device at decode;
        replay: --pps-anchor) less the samples since the burst. Each burst's own time, not the decode's,
        and the same as PPS gives when the clock agrees with it."""
        listener = self.listener()
        result = self.replay(self.ring(pps=False), "--feed-ira", listener.target)
        messages = [json.loads(d)["iridium"] for d in listener.take()]
        self.assertEqual([m["ira"]["corrected_bits"] for m in messages], [0, 1, 0, 1])
        for message, tick in zip(messages, (self.a, self.b, self.e, self.d), strict=True):
            t = message["t"]["sec"] + message["t"]["usec"] / 1e6
            self.assertAlmostEqual(t, UTC0 + tick / SECOND, delta=1e-5)  # within a sample (4 us)
            self.assertEqual(message["ira"]["time_quality"], "system_clock")
        self.assertEqual(counters(result)["ira_feed_decode_time"], 0)
        pps = self.listener()
        self.replay(self.ring(), "--feed-ira", pps.target)
        locked = [json.loads(d)["iridium"] for d in pps.take()]
        self.assertEqual([m["t"] for m in locked], [m["t"] for m in messages])

    def test_no_listener_changes_nothing(self):
        ring = self.ring()
        off = self.replay(ring)
        listener = self.listener()
        target = listener.target
        listener.close()  # nothing listens there now
        on = self.replay(ring, "--feed-ira", target)
        self.assertEqual(on.stdout, off.stdout)

    def test_interval_thins(self):
        ring = Ring(epoch=2)
        a = header()
        for k in range(6):  # one a second, clean
            ring.burst(frame(a, seed=k), (k + 1) * SECOND, offset_field=offset_field_for(CARRIER))
        listener = self.listener()
        result = self.replay(ring, "--feed-ira", listener.target, "--feed-ira-interval", "2.5", anchor=False)
        self.assertEqual(len(listener.take()), 2)  # at 1 s and 4 s
        count = counters(result)
        self.assertEqual((count["ira_feed_sent"], count["ira_feed_thinned"]), (2, 4))

    def test_status_counters(self):
        listener = self.listener()
        ring = self.ring()
        ring.write(self.path / "status.ring")
        result = run_decoder(
            *FLAGS,
            "--pps-anchor",
            f"0@{UTC0}",
            "--status-files",
            "--status-dir",
            str(self.path),
            "--feed-ira",
            listener.target,
            self.path / "status.ring",
        )
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        values = json.loads((self.path / "iri_status.json").read_text())
        self.assertEqual(
            values["ira"],
            {
                "valid": 5,
                "rejected": 0,
                "no_sync": 0,
                "unhinted": 0,
                "sent": 4,
                "held": 3,
                "confirmed": 2,
                "unconfirmed_dropped": 1,
                "thinned": 0,
                "send_errors": 0,
                "no_time": 0,
                "decode_time": 0,
                "contradicted": 0,
            },
        )
        self.assertIn(
            "| ira feed: sent 4 held 3 confirmed 2 unconfirmed_dropped 1 thinned 0 send_errors 0 no_time 0"
            " decode_time 0 contradicted 0",
            (self.path / "iri_status.txt").read_text(),
        )

    def test_with_the_diagnostics_file(self):
        listener = self.listener()
        out = self.path / "both.ira"
        self.replay(self.ring(), "--feed-ira", listener.target, "--ira-output", str(out))
        self.assertEqual(len(listener.take()), 4)
        lines = [json.loads(line) for line in out.read_text().splitlines()]
        self.assertEqual([c["sat"] for c in lines], [42, 42, 21, 30, 30])  # the file keeps every valid decode

    def test_frequency_over_the_whole_frame(self):
        """The carrier from the whole frame (fourth power, no symbol decisions after the header), not the
        UW alone: exact on clean bursts at any offset, and still within a hertz where noise moves the
        UW's own estimate by tens of hertz."""
        ring = Ring(epoch=2)
        cases = ((137.3, 30), (-411.8, 30), (52.0, 600), (-1890.0, 30), (2950.0, 30))
        a = header()
        for k, (offset, noise) in enumerate(cases):
            ring.burst(
                frame(a, seed=k),
                (k + 1) * SECOND,
                offset_field=offset_field_for(CARRIER),
                offset_hz=offset,
                noise=noise,
            )
        listener = self.listener()
        out = self.path / "freq.ira"
        self.replay(ring, "--feed-ira", listener.target, "--ira-output", str(out), anchor=False)
        lines = [json.loads(line) for line in out.read_text().splitlines()]
        messages = [json.loads(d)["iridium"] for d in listener.take()]
        self.assertEqual(len(lines), len(cases))
        self.assertEqual(len(messages), len(cases))
        for (offset, noise), line, message in zip(cases, lines, messages, strict=True):
            with self.subTest(offset=offset, noise=noise):
                self.assertAlmostEqual(line["carrier_hz"], CARRIER, delta=0.01)
                self.assertAlmostEqual(line["frame_residual_hz"], offset, delta=0.1 if noise < 100 else 1.0)
                self.assertEqual(line["frame_symbols"], 444)
                self.assertGreaterEqual(line["frame_sigma_hz"], 1.4)
                self.assertEqual(message["freq"], round(CARRIER + line["frame_residual_hz"]))
                self.assertEqual(message["ira"]["freq_sigma_hz"], round(line["frame_sigma_hz"], 1))
        self.assertGreater(abs(lines[2]["residual_hz"] - 52.0), 20)  # the UW alone, at that noise

    def test_option_errors(self):
        base = ("replay", "--abi", "4", "--lo-hz", str(1_621_249_998), "--ida-search", "bounded", "--acars")
        for arguments, refusal in (
            (base + ("--feed-ira", "tcp:127.0.0.1:9"), b"--feed-ira needs udp:HOST:PORT"),
            (base + ("--feed-ira", "udp:127.0.0.1:9", "--feed-ira", "udp:127.0.0.1:10"), b"(one endpoint)"),
            (base + ("--feed-ira-interval", "5"), b"--feed-ira-interval requires --feed-ira"),
            (base + ("--feed-ira", "udp:127.0.0.1:9", "--feed-ira-interval", "-1"), b"0 to 86400"),
            (base + ("--feed-ira", "udp:127.0.0.1:9", "--feed-ira-interval", "x"), b"0 to 86400"),
            (
                ("replay", "--abi", "4", "--ida-search", "bounded", "--acars", "--feed-ira", "udp:127.0.0.1:9"),
                b"--lo-hz",
            ),
            (base + ("--feed-ira", "udp:127.0.0.1:9", "--ira-rotate-bytes", "10"), b"requires --ira-output"),
        ):
            with self.subTest(arguments=arguments):
                result = run_decoder(*arguments, "/dev/null")
                self.assertEqual(result.returncode, 2)
                self.assertIn(refusal, result.stderr)

    def test_live_options(self):
        handoff = b"--exclusive requires a confirmed single-consumer handoff"
        for flags, refusal in (
            (("--feed-ira", "udp:127.0.0.1:9"), b"--feed-ira require --lo-hz and --ida-search bounded"),
            (("--lo-hz", "1621249998", "--feed-ira-interval", "5"), b"--feed-ira-interval requires --feed-ira"),
            (("--lo-hz", "1621249998", "--feed-ira", "udp:x"), b"--feed-ira needs udp:HOST:PORT"),
            (
                ("--lo-hz", "1621249998", "--feed-ira", "udp:127.0.0.1:9", "--ira-band", "1626200000", "1626350000"),
                handoff,
            ),
        ):
            with self.subTest(flags=flags):
                result = run_decoder("live", "--seconds", "1", *flags)
                self.assertEqual(result.returncode, 2)
                self.assertIn(refusal, result.stderr)


if __name__ == "__main__":
    unittest.main()
