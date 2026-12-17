# Getting started

This guide is the same for every supported board. Where a step depends on the board (boot setting,
which USB port), it points to your board's page in `boards/`.

You need: the board, an L-band antenna for 1616–1626.5 MHz (an Iridium patch or similar, with an LNA
if the cable is long), an external bias-T if the antenna is active (Pluto-class boards don't power the
antenna port; see [ANTENNA_POWER.md](ANTENNA_POWER.md)), a microSD card (any size: the files take
about 25 MB), USB cables as your board's page describes (PlutoSky 7020 R1: one for power, one for the
USB network during setup; PlutoSky R2: one, for both), and for normal use an Ethernet cable to your
router. A GPS module with a 1 PPS output is optional: see your board's page.

## 1. Prepare the SD card

1. Download the release zip for your board and unzip it. Each release has one zip per board:

   | Your board | How to tell | Download |
   |---|---|---|
   | OpenSourceSDRLab PlutoSky 7020 R1 | no boot switch outside, no 10M_IN port | `thaumas-plutosky-7020-r1-<version>.zip` |
   | OpenSourceSDRLab PlutoSky R2 | a two-position BOOT switch and a 10M_IN port | `thaumas-plutosky-7020-r2-<version>.zip` |

   Use only your board's zip. Each holds that board's own FPGA design and boot files; the boards use
   the same chip in different packages, so on the other board they would drive the wrong pins.
2. Format the card as **FAT32** (one partition). Windows formats cards over 32 GB as exFAT only; use a
   FAT32 formatting tool for those, or a smaller card.
3. Copy **everything inside the `sd/` folder** to the root of the card. The card should then show
   `BOOT.bin`, `uEnv.txt`, `iri.bit.bin`, `iri_enable`, an `iri/` folder and the other files at the top
   level, not inside a folder.
4. Optional, before you eject it: open `iri/iri.conf` in a text editor and fill in `STATION` and `FEED1`
   (see [FEEDING.md](FEEDING.md)). Values typed into the file are not checked, so keep to the formats
   shown in its comments: no spaces or quotes, `STATION` only letters, digits, `-` and `_` (up to 32).
   The web page checks every value, so it is the safer place to do this.

## 2. Set the board to boot from the SD card

These boards can boot from on-board flash or from the SD card. Some boot from the card as shipped,
others need a switch or jumper set: see **Boot from SD** on your board's page.

## 3. Connect

1. Connect the antenna to the receive port named on your board's page.
2. Power the board as its page describes, and connect a USB cable from the board's **data (OTG) port**
   (your board's page says which one) to your computer.
3. Wait about a minute. The board appears on your computer as a USB network adapter (and as a small USB
   drive). The board is `192.168.2.1`; your computer gets an address from it automatically. This works
   as it is on Linux and Windows. On macOS, open the board's USB drive, set `usb_ethernet_mode = ncm`
   in `config.txt`, save, and eject the drive; the board restarts in that mode.

## 4. Open the web page

Open **http://192.168.2.1/cgi-bin/iri.cgi** in a browser.

- **Status** shows what the decoder is doing, in one line. The main fields: `i` bursts received per
  second, `ida` IDA frames decoded per second, `acars` ACARS messages in the last minute, `backlog` how
  full the ring is (how far behind the decoder is), and `cpu` per core. **Control** shows whether the decoder is running. **Network**
  shows addresses, the Ethernet link, DHCP, time and feeds.
- Anyone who can reach the page can read it. **Every change needs the root password**, and changes
  are accepted over this USB connection only (see step 7 for why, and how to change that). The
  default password is `analog`; the page warns you until you change it.

Do the next two steps now, while you are on USB.

## 5. Change the password

In the **Password** section at the bottom: current password `analog`, then the new one twice (at least
6 characters, no `:`). It is kept on the SD card (`iri/root.shadow`), survives reboots, and is also the
SSH password.

## 6. Set your station and feed

To feed airframes.io or another aggregator, set `STATION` and `FEED1` in **Settings**, enter the root
password and press **Save and apply**: [FEEDING.md](FEEDING.md) has the values. This is also the time
to change anything else in **Settings**, such as `GAIN` or your own `NTP` server. To send Iridium ring
alerts to a program on your own computer, set `FEED_IRA` as well
([FEEDING.md](FEEDING.md#ring-alerts-local-only)); it is off while empty.

## 7. Connect to your network

1. Plug an Ethernet cable from the board to your router.
2. DHCP is on by default (`NET_DHCP` = `1`), so the board asks your router for an address by itself.
   The **Network** section shows the address it got on `eth0` (press refresh while it says "no
   address" or "self-assigned: no DHCP lease"). From now on you can open
   `http://<that address>/cgi-bin/iri.cgi` from any computer on your network, and the USB data
   cable is no longer needed.

Over Ethernet the page shows status only. It is plain HTTP, so a password typed into it would cross
your network unencrypted; the board therefore accepts changes only over USB. To change settings
later, either:

- connect the USB data cable again and use `http://192.168.2.1/cgi-bin/iri.cgi`, or
- use SSH, which is encrypted: `ssh root@<that address>`, then for example
  `/media/iri/iri/iri_cfg.sh set GAIN=55` (`iri_cfg.sh get` lists the settings).

If you trust your network and want to change settings from it, set `WEB_LAN_CHANGES` to `1` over USB.
The page then accepts changes from any address, with the password sent in the clear.

The board keeps the same Ethernet (MAC) address across reboots, so your router gives it the same IP
address each time. You can also give it a fixed lease in the router.

## 8. Check the clock

The board has no battery clock, so it sets its clock from the network: `NTP` is `pool.ntp.org` by
default. Once the board has an address, **Network** shows "time: synced". (Your own time server: set
`NTP` as in step 6.) Feeds send nothing until the clock is set, because every message must carry the
right time; messages decoded before that are not sent later.

## 9. Check that it works

Within a minute or two of good sky view, **Status** shows IDA frames and, from time to time, ACARS
messages under **Recent ACARS**. Iridium traffic comes and goes with the satellites; a few quiet
minutes are normal. If nothing ever appears, check the antenna and its power (bias-T) and see
[TROUBLESHOOTING.md](TROUBLESHOOTING.md).

## Without Thaumas

Delete `iri_enable` from the card to boot the board's base firmware with its normal FPGA design. Put
an empty file with that name back to return to Thaumas. (Linux still leaves the top 64 MiB of memory
unused in that mode; for the base firmware exactly as built, also copy `uEnv.txt.orig` over
`uEnv.txt`.)

On first boot the board makes its own SSH host key and Ethernet address and keeps them on the card
(`iri/dropbear_ed25519_host_key`, `iri/eth_mac`), so they stay the same across reboots. Releases never
contain them. If you copy a used card for another board, delete those two files and `iri/root.shadow`
from the copy first, or both boards share one identity.
