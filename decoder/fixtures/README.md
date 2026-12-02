# Test fixtures

None of these files contains captured traffic. Each file's origin and licence:

| File | What it is | Origin and licence |
|---|---|---|
| `synthetic_acars_downlink_good.ring`, `synthetic_acars_downlink_bad_crc.ring` | Synthetic baseband IQ in ring-record format: three RRC-shaped downlink bursts (25 ksymbols/s, 250 kS/s int16) carrying one SBD message with one ACARS block, text `THAUMAS SYNTHETIC TEST`, test registration `.ZZTST1`, label `Q0`. The bad-CRC ring changes one ACARS checksum bit. | Made for this project. GPL-3.0-or-later. |
| `synthetic_acars_downlink.expected.json` | Per-burst frame bits, IDA fragments, SBD bytes and expected ACARS results for the two rings above. The bits and payloads were cross-checked with an independent decoder run on the exact samples (the reference identity is recorded in the file). | Made for this project. GPL-3.0-or-later. |
| `fpga_ring_epoch_loss.bin` (with `.expected.json`), `fpga_ring_hints.bin` | Small hand-built record streams for the ring parser: record layouts, epochs, loss flags, hints. | Made for this project. GPL-3.0-or-later. |
| `adsc/adsc_published_examples.json` | ADS-C downlink message texts published in the libacars project (`doc/PROG_GUIDE.md`, `examples/decode_acars_apps.c`, `examples/adsc_get_position.c`), with libacars' own decode of each; one case has a changed digit so that the ARINC 622 CRC fails. | The message texts and decodes come from libacars: MIT License, Copyright (c) 2018-2023 Tomasz Lemiech (full notice in `THIRD_PARTY_NOTICES.md`). The file's arrangement and the changed case: GPL-3.0-or-later. |
| `arinc622_adsc_published_example.json` | The ADS-C example from the libacars programming guide (`doc/PROG_GUIDE.md`), with its documented decode. | From libacars: MIT License, Copyright (c) 2018-2023 Tomasz Lemiech (full notice in `THIRD_PARTY_NOTICES.md`). |

Most end-to-end tests do not use stored rings: `tools/synth_ring.py` generates them at test time from
ACARS text, with test registrations (`.ZZTSTn`) and, for ADS-C, the published A6-PFE example above.
Generated rings are not stored here.
