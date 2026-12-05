# OpenSourceSDRLab PlutoSky 7020 R1

Zynq XC7Z020-2 (CLG400), AD9361 transceiver, 1 GB DDR3, Gigabit Ethernet, two USB-C ports, microSD.
Vendor documentation: [PlutoSky-R1](https://github.com/OpenSourceSDRLab/PlutoSky-R1).

Follow [docs/GETTING_STARTED.md](../../docs/GETTING_STARTED.md); this page fills in the board-specific
steps.

## Ports

| Port | Use with Thaumas |
|---|---|
| **RX1** (SMA) | Antenna. TX1, TX2 and RX2 are not used. |
| **USB OTG** (USB-C) | Data: the USB network adapter (board `192.168.2.1`) used for setup |
| **DEBUG** (USB-C) | Board power, plus the serial console (115200 baud) if you need it |
| **ETH** | Gigabit Ethernet to your network (DHCP, on by default) |
| **microSD** | The Thaumas card, FAT32 (the files take about 25 MB) |

## Boot from SD

Nothing to do: the board has no external boot switch and ships set to boot from the SD card. The
setting is inside the case; leave it as it came.

## Power

Power the board through its **DEBUG** port from a USB power supply or a computer. For the first setup,
also connect the **USB OTG** port to your computer for the USB network; once the board is on Ethernet,
only power is needed.

## Antenna

An L-band antenna on RX1. The board has no antenna power, so an active antenna needs an external
bias-T between RX1 and the antenna. To power the bias-T from the board, use header JP5: hole 1 is
+5 V, hole 2 or 20 ground (how to find hole 1: see GPS below). Put a fuse in the 5 V lead; see
[ANTENNA_POWER.md](../../docs/ANTENNA_POWER.md) for this and the simpler option of a second USB supply.

## GPS (optional)

A GPS module with a 1 PPS output and a 3.3 V serial TX line (a u-blox NEO-6M/7M board, for example)
connects to header JP5. With the board's antenna ports to the left and looking down at it, hole 1
(square pad) is at the right end of the top row and hole 2 is below it; the numbers run to the left,
odd on top, even below.

| GPS module | JP5 hole |
|---|---|
| PPS | 7 (3.3 V input) |
| TX | 9 (3.3 V input; release v0.3 or later) |
| RX | not connected |
| VCC | 3 (+3.3 V; hole 1 is +5 V, hole 5 is +1.8 V) |
| GND | 2 or 20 |

![GPS module wiring to header JP5](gps_wiring.png)

Holes 4 to 18 are 1.8 V lines: keep 3.3 V signals off them. Don't connect the module's own USB port
while it is powered from the board. PPS alone is enough for accurate receive times; TX adds the
module's fix status, time and position. The serial line runs at 9600 baud, the default of these
modules.

With pulses arriving, the status page shows `pps: ok, <pulses>, clock <error> ppm`, the board
oscillator's error measured against GPS. With TX wired it also shows
`gps: 3D fix, <n> satellites, <date> <time> UTC` and the position, or `gps: no fix`, or
`gps: no serial data` if nothing arrives on hole 9.

Once the clock is set, the board steers its system clock to the pulses: network time (or, with TX
wired and no network time, the GPS) says which second it is, the pulse says exactly where that second
starts. The status page then shows `system clock vs GPS: <offset> us ..., steered by PPS`, normally
within a microsecond, and the hourly network-time sync leaves the clock alone. If the pulses stop, the
clock keeps running at its corrected rate and network time takes over again. With TX wired, steering
also pauses while the GPS reports no fix, since its pulses then come from its own oscillator. Without
a GPS nothing changes.

When network time set the clock, it keeps naming the second, and a GPS that disagrees by whole
seconds is only reported (`gps: its time differs ...`): a GPS can give UTC a few seconds off after a
cold start, until it has received the current leap-second count. With no network time, the GPS sets
the clock and feeds can send without a network time server.

## Firmware variants

Boards whose serial console reports `tuning failed` need the vendor's `-no-tuning` base firmware; please
open an issue, because the Thaumas release is built from the standard variant.

## Heat

The board gets warm in continuous use. Keep it in its aluminium case or give it some airflow.

## Technical details

- Linux is limited to 960 MB (`mem=960M` in `uEnv.txt`). The 64 MiB above it is kept from Linux, and
  the FPGA's 32 MiB burst ring sits at its start (`0x3C000000`).
- The board has no battery clock; it sets it by NTP, which is on by default (see the getting-started
  guide).
- The vendor firmware gives every board the same USB serial number. With several boards on one
  computer, use Ethernet.
- Base firmware source and pins: [SOURCES.md](SOURCES.md). Settings the tools use:
  [board.conf](board.conf). The U-Boot lines Thaumas adds: [uEnv-iri.txt](uEnv-iri.txt).
