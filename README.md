# Thaumas firmware

Thaumas turns a Pluto-class SDR (a Zynq 7020 or larger with an AD9361, AD9363 or AD9364) into a
stand-alone Iridium receiver for aircraft data. A custom FPGA design captures Iridium bursts across
the whole band at 12.5 MS/s, and the ARM processor next to it decodes them on the board:

- Iridium IDA frames and SBD messages, including two-segment SBD;
- ACARS over Iridium, with multi-block messages joined, and application decoding through
  [libacars](https://github.com/szpajder/libacars) (ADS-C, CPDLC, MIAM and the rest);
- feeds to aggregators such as airframes.io or acarshub, a status page (with the chip temperatures and
  memory) and status files;
- Iridium ring alerts (satellite, spot beam and position) as a local feed for your own map or
  analysis tools, off by default and never sent to the aggregators
  ([docs/FEEDING.md](docs/FEEDING.md#ring-alerts-local-only));
- optional GPS input: the PPS signal gives receive times accurate to about a microsecond and steers
  the system clock to GPS; the serial (NMEA) output sets the clock when there is no network time,
  and the status page shows the fix and position;
- on the PlutoSky R2, an optional 10 MHz reference input for the radio's clock.

It runs from the SD card, needs no PC once configured, and draws a few watts.

## Why this exists

Years ago, thebaldgeek and I talked about a goal: receive everything aircraft-related on Iridium (all of
the ACARS traffic and what rides on it) with nothing but an SDR, no powerful computer behind it. At the
time it stayed an idea: full-band Iridium decoding meant a fast PC working through a 10 MHz-wide
stream of samples.

Software has come a long way since then and needs less and less computer to keep up, but the goal
stayed the same: the SDR alone, with nothing behind it.

Thaumas is that idea made real. It does the heavy signal processing inside the SDR's own FPGA, so
the small ARM processor next to it only has to decode the bursts that matter. The result is a
stand-alone receiver that runs from an SD card.

## The name

In Greek mythology, Thaumas, whose name means *wonder*, is the father of Iris, the messenger of the
gods. Iridium the element takes its name from Iris, and the satellite network from the element. Thaumas is
where Iris's messages come from.

## Supported boards

| Board | Folder | Status |
|---|---|---|
| OpenSourceSDRLab PlutoSky 7020 R1 (XC7Z020-2 CLG400, AD9361) | [boards/plutosky-7020-r1](boards/plutosky-7020-r1) | Tested |
| OpenSourceSDRLab PlutoSky R2 (XC7Z020-2 CLG484, AD9361, 10 MHz reference input) | [boards/plutosky-7020-r2](boards/plutosky-7020-r2) | Tested |

Other Pluto-class boards can be added: see [docs/ADDING_A_BOARD.md](docs/ADDING_A_BOARD.md). Boards
with the smaller Zynq 7010, such as the original ADALM-Pluto, don't have room for the FPGA design.

## What is open and what is not

| Part | Form | Terms |
|---|---|---|
| Decoder, board tools (`iri_ring`, `iri_sntp`), boot and configuration scripts, status page, build tools | Source in this repository | GPL-3.0-or-later ([COPYING](COPYING)) |
| FPGA bitstream | Binary, in the releases | [BITSTREAM-LICENSE.md](BITSTREAM-LICENSE.md): may be redistributed unmodified and not sold on its own; the FPGA source is not published ([why](LICENSING.md#why-the-fpga-source-isnt-published)) |
| The board's base firmware (Linux, U-Boot, root file system) | Binary in the SD image; its full source in a separate archive next to each release | GPL and other open-source licences; rebuilt from the board vendor's published sources, plus any corrections in the board's folder ([tools/build-base-firmware.sh](tools/build-base-firmware.sh)) |

The decoder and the FPGA are separate programs. The decoder reads the FPGA's output from a memory
ring whose format is documented in [docs/FPGA_INTERFACE.md](docs/FPGA_INTERFACE.md), so it can be
studied, rebuilt and changed, or replaced by another reader, without the FPGA source.

## Quick start

1. Download the zip for your board (each release has one per board:
   [which one](docs/GETTING_STARTED.md#1-prepare-the-sd-card)), unzip it and copy everything in `sd/`
   to a FAT32 microSD card.
2. Set the board to boot from SD (your board's page), connect the antenna and the USB data port.
3. Over USB, open http://192.168.2.1/cgi-bin/iri.cgi. Change the password (default `analog`) and set
   your station and feed ([docs/FEEDING.md](docs/FEEDING.md)).
4. Plug in Ethernet. DHCP and network time are on by default: the page's **Network** section shows
   the address the board got and whether the clock is set. From your network the page shows status
   only, because it isn't encrypted; settings are changed over USB or SSH, unless you allow changes
   from your network ([getting started, step 7](docs/GETTING_STARTED.md#7-connect-to-your-network)).

Step by step: [docs/GETTING_STARTED.md](docs/GETTING_STARTED.md). Updating a part (for example a decoder
you built yourself) and what survives a reboot: [docs/UPDATING.md](docs/UPDATING.md). Problems:
[docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md).

## Before you deploy

- **Change the default password.** Pluto firmware ships with `root` / `analog`. Keep the board behind a
  router or firewall; do not expose its SSH or web page to the internet. The web page is plain HTTP,
  which is why it accepts changes only over USB unless you turn that on.
- **Know your local law.** Receiving Iridium and ACARS is legal in many places, but some countries
  restrict it, and some laws (in the US, for example) restrict sharing or using the contents of
  communications that were not meant for the public. You are responsible for how you use this.
- **Antenna power.** Pluto-class boards, the PlutoSky included, put no DC power on the antenna
  port. An active antenna (most Iridium patches have an LNA built in) needs an external bias-T
  between the board and the antenna: [docs/ANTENNA_POWER.md](docs/ANTENNA_POWER.md).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).
