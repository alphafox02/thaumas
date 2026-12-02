# Licensing

Copyright (C) 2026 CEMAXECUTER LLC and the Thaumas contributors.

The source code in this repository (decoder, board tools, scripts, status page, build tools) is
licensed under the **GNU General Public License v3.0 or later** ([COPYING](COPYING)). The FPGA bitstream
is not open source: it is published as a binary under [BITSTREAM-LICENSE.md](BITSTREAM-LICENSE.md), and
the FPGA source is not published.

## Why the FPGA source isn't published

The FPGA design shares code with other private work of mine that isn't ready to be published. I
intend to release the FPGA source once it is separated from that work, but I don't have a date. Until
then the bitstream is free to use and to redistribute under [BITSTREAM-LICENSE.md](BITSTREAM-LICENSE.md).

Everything that runs on the board's ARM processor is open source under the GPL: the decoder, the
board tools, the scripts and the status page. The interface between the FPGA and the software is
documented in [docs/FPGA_INTERFACE.md](docs/FPGA_INTERFACE.md), so the software can be studied,
changed and tested without the FPGA source.

## What a Thaumas SD card contains, and under which terms

| Part | Where it comes from | Licence | In this repository's releases? |
|---|---|---|---|
| Linux kernel `uImage`, U-Boot, FSBL and the base firmware's reference FPGA design in `BOOT.bin`, `devicetree.dtb`, root file system `uramdisk.image.gz` | The board vendor's firmware (for the PlutoSky: ADI plutosdr-fw v0.38 plus OpenSourceSDRLab's patch) | GPL-2.0 (Linux, U-Boot), GPL-2.0-or-later (Buildroot and most packages; each package's licence is listed in the source archive), Xilinx terms (FSBL); the reference FPGA design is ADI HDL under the ADI BSD option plus Xilinx IP | Yes, rebuilt from the pinned public sources with [tools/build-base-firmware.sh](tools/build-base-firmware.sh). The complete corresponding source (every repository at its commit, the board patch, and the source of every root-file-system package) is published as a separate archive with each release. |
| FPGA bitstream `iri.bit.bin` | Thaumas | [BITSTREAM-LICENSE.md](BITSTREAM-LICENSE.md) | Yes, binary only |
| ... inside the bitstream: ADI HDL cores (AD9361 interface, DMA, pack/unpack, common) | Analog Devices HDL, commit `1978df2985ce` | Dual GPL-2.0 / ADI BSD; used under the ADI BSD option ([LICENSES/ADI-BSD.txt](LICENSES/ADI-BSD.txt)), which allows a binary bitstream that attaches to an ADI device | Yes, in the bitstream |
| ... inside the bitstream: Xilinx IP (Zynq processing system and others) | AMD/Xilinx, Vivado 2022.2 | Xilinx IP licence; bitstreams may be distributed for use on AMD/Xilinx devices | Yes, in the bitstream |
| Decoder `iri/decoder` | Thaumas | GPL-3.0-or-later | Yes, source and binary |
| ... inside the decoder: libacars 2.2.3 | Tomasz Lemiech | MIT, with asn1c under BSD-2-Clause ([LICENSES/](LICENSES)) | Yes, statically linked |
| ... inside the decoder and the board tools: the C library (glibc, static) | GNU | LGPL-2.1 ([LICENSES/LGPL-2.1.txt](LICENSES/LGPL-2.1.txt)); the tools' source is here, so anyone can relink them | Yes, statically linked |
| Board tools `iri_ring`, `iri_sntp`, scripts, status page, `S97iri` | Thaumas | GPL-3.0-or-later | Yes, source and binary |
| Boot hook: `uramdisk_iri.image.gz` | The base root file system, unchanged, plus one appended archive holding `S97iri` ([tools/mk-uramdisk-iri.py](tools/mk-uramdisk-iri.py)) | Base part: as above; `S97iri`: GPL-3.0-or-later | Yes |

## How the parts relate

- The vendor firmware, the bitstream and the Thaumas programs are separate works stored side by
  side on one card (aggregation). None of the Thaumas programs is linked with the kernel or U-Boot.
- The decoder talks to the FPGA only through a documented memory ring and register map, and contains
  none of the FPGA source. The GPL covers the software in this repository; the bitstream is a separate
  program, distributed under its own terms.
- The decoder was written as a clean-room implementation from specifications and black-box test
  data. It contains no code from other Iridium decoders.
