# OpenSourceSDRLab PlutoSky R2

Zynq XC7Z020-2 (CLG484), AD9361 transceiver, 1 GB DDR3, Gigabit Ethernet through the FPGA, a 10 MHz
reference input, two USB-C ports, microSD and a boot switch.
Vendor documentation: [PlutoSky-R2](https://github.com/OpenSourceSDRLab/PlutoSky-R2).

Follow [docs/GETTING_STARTED.md](../../docs/GETTING_STARTED.md); this page fills in the board-specific
steps.

## Ports

| Port | Use with Thaumas |
|---|---|
| **RX1** (SMA) | Antenna. TX1, TX2 and RX2 are not used. |
| **USB2.0** (USB-C) | Power, plus the USB network adapter (board `192.168.2.1`) used for setup |
| **DEBUG** (USB-C) | Serial console (115200 baud) if you need it |
| **ETH** | Gigabit Ethernet to your network (DHCP, on by default) |
| **10M_IN** | Optional 10 MHz reference (see below) |
| **TF** (microSD) | The Thaumas card, FAT32 (the files take about 25 MB) |

## Boot from SD

The board ships set to boot from its on-board flash. Set the **BOOT** switch to SD (both switches
up) with the board powered off, insert the Thaumas card and power it on. Setting switch 2 down again
boots the factory firmware; nothing Thaumas does writes to the flash.

## Power

Power the board through its **USB2.0** port from a USB power supply or a computer. For the first setup,
connect that port to your computer for the USB network; once the board is on Ethernet, only power is
needed.

## Antenna

An L-band antenna on RX1. The board has no antenna power, so an active antenna needs an external
bias-T between RX1 and the antenna. Header JP5 pin 1 is +5 V and pin 2 ground (how to find them: see
GPS below); put a fuse in the 5 V lead and see [ANTENNA_POWER.md](../../docs/ANTENNA_POWER.md).

## 10 MHz reference (optional)

The board's 40 MHz oscillator can be locked to a 10 MHz reference on **10M_IN** (an ADF4001 PLL).
The Thaumas bitstream keeps the PLL steering the oscillator only while it is locked: at power-up it
tries to lock, and without a reference it leaves the oscillator free-running. For a reference connected
later, press **ref-probe** on the status page (over USB, with the root password), run
`iri_cfg.sh ref-probe`, or restart. The status page shows `10 MHz reference: locked` or `not in use`.
The board doesn't keep retrying on its own: each attempt briefly steers the oscillator, which would
disturb reception every time there is no reference.

## GPS (optional)

A GPS module with a 1 PPS output (a u-blox NEO-6M/7M board, for example) connects to header JP5.
With the board's antenna ports to the left and looking down at it, pin 1 is at the right end of the
top row and pin 2 is below it; the numbers run to the left, odd on top, even below.

| GPS module | JP5 pin |
|---|---|
| PPS | 21 (3.3 V input) |
| TX | 3, through a divider: 1 kΩ in series, 1.2 kΩ from pin 3 to ground (pin 3 is a 1.8 V input) |
| RX | not connected |
| VCC | 1 (+5 V: use a module made for 3.3–5 V whose outputs are 3.3 V) |
| GND | 2, 22 or 24 |

![GPS module wiring to header JP5](gps_wiring.png)

The header has no 3.3 V pin, and pins 3 to 20 are 1.8 V lines: never connect a 3.3 V or 5 V signal to
them directly. Pin 21 is the only 3.3 V input. Leave pin 23 (CLK_SEL, the oscillator switch)
unconnected. Don't connect the module's own USB port while it is powered from the board.

PPS alone is enough for accurate receive times; TX adds the module's fix status, time and position.
Everything else about the GPS (status lines, clock steering, network time) works as on the
[PlutoSky 7020 R1](../plutosky-7020-r1/README.md#gps-optional).

## Heat

The board gets warm in continuous use. Keep it in its aluminium case or give it some airflow; the
status page shows the FPGA and radio chip temperatures.

## Technical details

- Linux is limited to 960 MB (`mem=960M` in `uEnv.txt`). The 64 MiB above it is kept from Linux, and
  the FPGA's 32 MiB burst ring sits at its start (`0x3C000000`).
- The board has no battery clock; it sets it by NTP, which is on by default (see the getting-started
  guide).
- The vendor firmware gives every board the same USB serial number. With several boards on one
  computer, use Ethernet.
- Never load a PlutoSky 7020 R1 release on this board, or the reverse: the two FPGAs come in
  different packages and the pins don't match.
- The base firmware is the vendor's PlutoSDR firmware port with two corrections to its device tree,
  so that Ethernet works after every boot: [patches/](patches/).
- Base firmware source and pins: [SOURCES.md](SOURCES.md). Settings the tools use:
  [board.conf](board.conf). The U-Boot lines Thaumas adds: [uEnv-iri.txt](uEnv-iri.txt).
