# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""Multi-block ACARS (ETB / "more") assembly at the SBD-to-ACARS boundary, on synthetic blocks.

Blocks are built by tools/synth_ring.py (odd parity, CRC-16/KERMIT BCS) with test registrations, and fed
to `decode-sbd` as SBD payloads in transport order.
"""

import json
import sys
import unittest

from test_offline_decode import ROOT, libacars_acars, run_decoder

sys.path.insert(0, str(ROOT / "tools"))
from synth_ring import acars_block  # noqa: E402

H1_PARTS = {"N": "FIRST PART OF A LONGER MESSAGE " * 6, "O": "SECOND PART OF THE MESSAGE " * 6, "P": "END"}


def synthetic_block(address, label, block_id, text, final, ack="!"):
    """One ACARS block as the hex of an SBD payload."""
    return acars_block(address, label, block_id, text, final=final, ack=ack).hex()


def h1_blocks():
    return {b: synthetic_block(".ZZTST8", "H1", b, "- #M1" + text, final=b == "P") for b, text in H1_PARTS.items()}


def decode(*payloads):
    result = run_decoder("decode-sbd", *payloads)
    return result, [json.loads(line) for line in result.stdout.splitlines()]


class AcarsAssemblyTests(unittest.TestCase):
    blocks = h1_blocks()
    joined = "".join(H1_PARTS.values())

    def test_three_blocks_merge(self):
        result, events = decode(*(self.blocks[b] for b in "NOP"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        event = events[0]
        self.assertEqual(event["integrity"], "validated")
        self.assertEqual(event["content"]["text"], self.joined)
        self.assertEqual((event["content"]["block_id"], event["content"]["sublabel"]), ("P", "M1"))
        self.assertEqual(event["assembly"], {
            "status": "complete", "blocks": ["N", "O", "P"],
            "block_text_lengths": [len(H1_PARTS[b]) for b in "NOP"],
            "final_block_received": True, "leading_blocks_possibly_missing": False,
        })
        acars = libacars_acars(event, "complete")
        self.assertEqual((acars["msg_text"], acars["sublabel"], acars["reg"]), (self.joined, "M1", ".ZZTST8"))

    def test_single_final_block_is_unchanged(self):
        result, events = decode(self.blocks["P"])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        self.assertNotIn("assembly", events[0])
        self.assertEqual(events[0]["content"]["text"], "END")

    def test_missing_final_is_emitted_incomplete(self):
        result, events = decode(self.blocks["N"], self.blocks["O"])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        event = events[0]
        self.assertEqual(event["integrity"], "incomplete")
        self.assertNotIn("application", event)
        self.assertEqual((event["assembly"]["status"], event["assembly"]["blocks"]), ("incomplete", ["N", "O"]))
        self.assertIs(event["assembly"]["final_block_received"], False)
        self.assertEqual(event["assembly"]["reason"], "end_of_input")
        self.assertEqual(event["content"]["text"], H1_PARTS["N"] + H1_PARTS["O"])
        self.assertEqual((event["aircraft_registration"], event["label"]), (".ZZTST8", "H1"))

    def test_missing_middle_block_splits_the_chain(self):
        result, events = decode(self.blocks["N"], self.blocks["P"])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([e["integrity"] for e in events], ["incomplete", "validated"])
        self.assertEqual(events[0]["assembly"]["reason"], "gap")
        self.assertEqual(events[1]["assembly"]["blocks"], ["P"])
        self.assertIs(events[1]["assembly"]["leading_blocks_possibly_missing"], True)

    def test_bad_bcs_block_is_rejected_and_chain_flagged(self):
        bad = bytearray.fromhex(self.blocks["O"])
        bad[-3] ^= 1
        result, events = decode(self.blocks["N"], bad.hex(), self.blocks["P"])
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"ACARS checksum mismatch", result.stderr)
        self.assertEqual([e["assembly"]["blocks"] for e in events], [["N"], ["P"]])
        self.assertEqual(events[0]["integrity"], "incomplete")

    def test_bad_parity_block_is_rejected(self):
        bad = bytearray.fromhex(self.blocks["O"])
        bad[30] ^= 0x80
        result, events = decode(bad.hex())
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"parity failure", result.stderr)
        self.assertEqual(events, [])

    def test_duplicates_are_suppressed(self):
        result, events = decode(*(self.blocks[b] for b in "NOOPP"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        self.assertEqual(libacars_acars(events[0], "complete")["msg_text"], self.joined)

    def test_other_labels_and_interleaved_aircraft(self):
        a = [synthetic_block(".ZZTST1", "A9", bid, f"ATIS PART {bid}\r\n", final=bid == "P") for bid in "NOP"]
        b = [synthetic_block(".ZZTST2", "21", bid, f"LDA {bid}", final=bid == "G") for bid in "FG"]
        result, events = decode(a[0], b[0], a[1], b[1], a[2])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([e["aircraft_registration"] for e in events], [".ZZTST2", ".ZZTST1"])
        self.assertEqual(events[0]["content"]["text"], "LDA FLDA G")
        self.assertEqual(events[1]["content"]["text"], "ATIS PART N\r\nATIS PART O\r\nATIS PART P\r\n")
        self.assertTrue(all(e["integrity"] == "validated" for e in events))
        self.assertEqual(events[1]["application"]["acars"]["msg_text"], events[1]["content"]["text"])

    def test_conflicting_retransmission_breaks_the_chain(self):
        first = synthetic_block(".ZZTST3", "A9", "G", "ONE", final=False)
        other = synthetic_block(".ZZTST3", "A9", "G", "TWO", final=False)
        result, events = decode(first, other)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([e["assembly"].get("reason") for e in events], ["conflicting_block", "end_of_input"])
        self.assertEqual([e["content"]["text"] for e in events], ["ONE", "TWO"])

    def test_block_limit(self):
        ids = "ABCDEFGHIJKLMNOPQ"  # 17 consecutive ETB blocks; the assembler holds 16
        result, events = decode(*(synthetic_block(".ZZTST4", "H1", i, i * 3, final=False) for i in ids))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual([len(e["assembly"]["blocks"]) for e in events], [16, 1])
        self.assertEqual(events[0]["assembly"]["reason"], "block_limit")
        self.assertIs(events[1]["assembly"]["leading_blocks_possibly_missing"], True)


class GroundToAirBlockIdTests(unittest.TestCase):
    """Ground-to-air block IDs step through A-Z and wrap to A only after W, as libacars sequences them."""

    TEXT = "UPLINK CHAIN TEXT " * 9

    def chain(self, ids):
        size = -(-len(self.TEXT) // len(ids))
        parts = [self.TEXT[i * size:(i + 1) * size] for i in range(len(ids))]
        return [synthetic_block(".ZZTST9", "Q5", block, part, final=i == len(ids) - 1)
                for i, (block, part) in enumerate(zip(ids, parts, strict=True))]

    def test_chain_through_x_and_y(self):
        result, events = decode(*self.chain("WXY"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        self.assertEqual(libacars_acars(events[0], "complete")["msg_text"], self.TEXT)

    def test_chain_wraps_after_w(self):
        result, events = decode(*self.chain("VWA"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(len(events), 1)
        event = events[0]
        self.assertEqual((event["integrity"], event["assembly"]["blocks"]), ("validated", ["V", "W", "A"]))
        self.assertIs(event["assembly"]["leading_blocks_possibly_missing"], False)
        self.assertEqual(libacars_acars(event, "complete")["msg_text"], self.TEXT)

    def test_ids_do_not_wrap_after_z(self):
        for ids in ("YZA", "yza"):
            with self.subTest(ids=ids):
                result, events = decode(*self.chain(ids))
                self.assertEqual(result.returncode, 0, result.stderr.decode())
                self.assertEqual([e["integrity"] for e in events], ["incomplete", "validated"])
                self.assertEqual(events[0]["assembly"]["blocks"], list(ids[:2]))
                self.assertEqual(events[0]["assembly"]["reason"], "gap")
                self.assertEqual(events[1]["assembly"]["blocks"], [ids[2]])
                self.assertIs(events[1]["assembly"]["leading_blocks_possibly_missing"], True)


class SelfTestClassifierTests(unittest.TestCase):
    def test_independent_classifier(self):
        import importlib.util
        spec = importlib.util.spec_from_file_location("sbd_acars_check", ROOT / "tools" / "sbd-acars-check.py")
        check = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(check)
        for block_id, hex_block in h1_blocks().items():
            block = bytes.fromhex(hex_block)
            status, fields = check.classify(block)
            self.assertEqual(status, "valid")
            self.assertEqual((fields["reg"], fields["label"], fields["block_id"]), (".ZZTST8", "H1", block_id))
            self.assertIs(fields["more"], block_id != "P")
            broken = bytearray(block)
            broken[-3] ^= 1
            self.assertEqual(check.classify(bytes(broken))[0], "bad_bcs")
            broken = bytearray(block)
            broken[20] ^= 0x80
            self.assertEqual(check.classify(bytes(broken))[0], "bad_parity")
        self.assertEqual(check.classify(block[:-1])[0], "truncated")


if __name__ == "__main__":
    unittest.main()
