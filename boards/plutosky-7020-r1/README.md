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
bias-T between RX1 and the antenna.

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
