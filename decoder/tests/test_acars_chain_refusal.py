# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
"""Chains our assembler validates but libacars' reassembly refuses: the application tree must survive.

libacars (acars.c, reassembly.c) sequences air-to-ground blocks on the 4th message-number character
and needs the first one to be 'A'; ground-to-air blocks on block ID - 'A', wrapping only after 'W'.
Our assembler chains on block IDs with the same ground-to-air rule (W->A, no Z->A or z->a) and 9->0
for air-to-ground, and flags a chain whose first air-to-ground block is not sequence letter 'A'.
Where the two still disagree (air-to-ground: a leading gap, or a letter that does not step) the event
keeps the joined text, the application tree is decoded from it, and the assembly lists libacars'
per-block status. Wire bytes only: published ADS-C texts (fixtures/adsc), synthetic blocks.
Ground-to-air block-ID rules are covered in test_acars_assembly.py.

decode-sbd --uplink marks blocks as Iridium uplink (air-to-ground ACARS, digit block IDs).
"""

import json
import re
import unittest

from test_acars_assembly import synthetic_block
from test_offline_decode import FIXTURES, libacars_acars, run_decoder

ADSC = json.loads((FIXTURES / "adsc" / "adsc_published_examples.json").read_bytes())["cases"][2]  # VT-ANB B6
WARNING = re.compile(r"decode-sbd: libacars reassembly disagrees with the block chain; application decoded from "
                     r"the joined text: time=\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z event=(sbd-[0-9a-f]{16}) "
                     r"direction=(\w+) reg=(\S+) label=(\S+) blocks=(\S+) leading_gap=([01]) libacars=\"([^\"]*)\"")


def split(text, count):
    size = -(-len(text) // count)
    return [text[i * size:(i + 1) * size] for i in range(count)]


def adsc_downlink(block_ids, sequence, skip=()):
    """The VT-ANB report as air-to-ground blocks: message number M01 + sequence letter, flight, text."""
    parts = split(ADSC["message_text"], len(block_ids))
    return [synthetic_block("VT-ANB", "B6", block, "M01" + letter + "AI0123" + part, final=i == len(block_ids) - 1)
            for i, (block, letter, part) in enumerate(zip(block_ids, sequence, parts, strict=True)) if i not in skip]


def decode(*payloads):
    result = run_decoder("decode-sbd", *payloads)
    return result, [json.loads(line) for line in result.stdout.splitlines()], WARNING.findall(result.stderr.decode())


class ChainRefusalTests(unittest.TestCase):
    def check_refused(self, result, events, warnings, blocks, statuses, leading_gap=False):
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        event = events[-1]
        self.assertEqual(event["integrity"], "validated")
        self.assertEqual(event["assembly"]["blocks"], list(blocks))
        self.assertEqual(event["assembly"]["libacars_reassembly"], statuses)
        self.assertIs(event["assembly"]["leading_blocks_possibly_missing"], leading_gap)
        self.assertIn("application", event)
        self.assertEqual(event["application"]["acars"]["msg_text"], event["content"]["text"])
        self.assertEqual(len(warnings), 1, result.stderr.decode())
        event_id, direction, reg, label, warned_blocks, gap, warned_statuses = warnings[0]
        self.assertEqual((event_id, direction, reg, label), (event["event_id"], event["direction"],
                                                             event["aircraft_registration"], event["label"]))
        self.assertEqual((warned_blocks, gap, warned_statuses),
                         (blocks, "1" if leading_gap else "0", ",".join(statuses)))
        return event

    def test_adsc_downlink_chain_reassembles_in_libacars(self):
        result, events, warnings = decode("--uplink", *adsc_downlink("123", "ABC"))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(warnings, [])
        self.assertEqual(len(events), 1)
        self.assertNotIn("libacars_reassembly", events[0]["assembly"])
        self.assertEqual(events[0]["direction"], "uplink")
        self.assertEqual(libacars_acars(events[0], "complete")["arinc622"], ADSC["expected_libacars"]["arinc622"])

    def test_downlink_block_id_wrap_9_to_0_follows_the_message_number(self):
        result, events, warnings = decode("--uplink", *adsc_downlink("890", "ABC"))
        self.assertEqual(warnings, [])
        self.assertEqual(events[0]["assembly"]["blocks"], ["8", "9", "0"])
        self.assertEqual(libacars_acars(events[0], "complete")["arinc622"], ADSC["expected_libacars"]["arinc622"])

    def test_adsc_tree_survives_message_number_that_does_not_step(self):
        result, events, warnings = decode("--uplink", *adsc_downlink("123", "ACD"))
        event = self.check_refused(result, events, warnings, "123",
                                   ["in progress", "out of sequence", "out of sequence"])
        self.assertEqual(len(events), 1)
        arinc622 = libacars_acars(event, "out of sequence")["arinc622"]
        self.assertEqual(arinc622, ADSC["expected_libacars"]["arinc622"])
        self.assertIs(arinc622["crc_ok"], True)

    def test_leading_gap_downlink_keeps_an_application_tree(self):
        # Block 2 lost: 1 is flushed incomplete, 3-4 complete with the leading-gap flag. libacars wants 'A' first.
        result, events, warnings = decode("--uplink", *adsc_downlink("1234", "ABCD", skip=(1,)))
        self.assertEqual([e["integrity"] for e in events], ["incomplete", "validated"])
        self.assertEqual(events[0]["assembly"]["reason"], "gap")
        event = self.check_refused(result, events, warnings, "34", ["out of sequence", "out of sequence"],
                                   leading_gap=True)
        self.assertEqual(libacars_acars(event, "out of sequence")["msg_num_seq"], "D")

    def test_downlink_chain_whose_first_block_never_arrived(self):
        # Nothing before block 2 was received; its sequence letter B shows that block 1 is missing.
        result, events, warnings = decode("--uplink", *adsc_downlink("1234", "ABCD", skip=(0,)))
        self.assertEqual(len(events), 1)
        self.check_refused(result, events, warnings, "234", ["out of sequence"] * 3, leading_gap=True)

    def test_incomplete_downlink_chain_flags_a_missing_first_block(self):
        blocks = adsc_downlink("1234", "ABCD")
        result, events, warnings = decode("--uplink", blocks[1], blocks[2])
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(warnings, [])
        self.assertEqual(events[0]["integrity"], "incomplete")
        self.assertEqual(events[0]["assembly"]["blocks"], ["2", "3"])
        self.assertIs(events[0]["assembly"]["leading_blocks_possibly_missing"], True)

    def test_downlink_chain_from_sequence_letter_a_is_not_flagged(self):
        blocks = adsc_downlink("1234", "ABCD")
        result, events, _ = decode("--uplink", blocks[0], blocks[1])
        self.assertEqual(events[0]["integrity"], "incomplete")
        self.assertIs(events[0]["assembly"]["leading_blocks_possibly_missing"], False)

    def test_interleaved_downlink_messages_are_not_joined(self):
        # Two messages from one aircraft and label, M01 and M02, with block IDs 1-4 interleaved. Consecutive
        # block IDs alone would join them; the message number keeps them apart, as in libacars.
        def block(block_id, number, letter, text, final):
            return synthetic_block("VT-ANB", "B6", block_id, number + letter + "AI0123" + text, final=final)

        result, events, warnings = decode("--uplink", block("1", "M01", "A", "FIRST ONE ", False),
                                          block("2", "M02", "A", "SECOND ONE ", False),
                                          block("3", "M01", "B", "FIRST TWO", True),
                                          block("4", "M02", "B", "SECOND TWO", True))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(warnings, [])
        texts = [e["content"]["text"] for e in events]
        self.assertEqual(len(events), 4, texts)
        for event, text in zip(events, texts, strict=True):
            self.assertFalse("FIRST" in text and "SECOND" in text, text)
            self.assertEqual(len(event["assembly"]["blocks"]), 1)
        self.assertEqual([e["integrity"] for e in events], ["incomplete", "validated", "incomplete", "validated"])
        self.assertEqual([e["assembly"].get("reason") for e in events], ["gap", None, "gap", None])

    def test_consecutive_downlink_messages_each_complete(self):
        def block(block_id, number, letter, text, final):
            return synthetic_block("VT-ANB", "B6", block_id, number + letter + "AI0123" + text, final=final)

        result, events, warnings = decode("--uplink", block("1", "M01", "A", "FIRST ONE ", False),
                                          block("2", "M01", "B", "FIRST TWO", True),
                                          block("3", "M02", "A", "SECOND ONE ", False),
                                          block("4", "M02", "B", "SECOND TWO", True))
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(warnings, [])
        self.assertEqual([(e["integrity"], e["assembly"]["blocks"]) for e in events],
                         [("validated", ["1", "2"]), ("validated", ["3", "4"])])
        self.assertEqual([libacars_acars(e, "complete")["msg_num"] for e in events], ["M01", "M02"])


if __name__ == "__main__":
    unittest.main()
