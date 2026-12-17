# Changelog

## v0.6.1 (2026-12-16)

- PlutoSky R2: the status page has a **ref-probe** button (over USB, with the root password) that tries
  again to lock to a 10 MHz reference connected after power-up, as `iri_cfg.sh ref-probe` does.
- The bitstreams, base firmware and decoder are the same as in v0.6.

## v0.6 (2026-12-16)

- New board: OpenSourceSDRLab PlutoSky R2 (XC7Z020-2 CLG484, AD9361), with its own release zip,
  bitstream and base firmware. The receiver is the same as on the PlutoSky 7020 R1; the R2's Ethernet
  runs through the FPGA. boards/plutosky-7020-r2 has the boot switch setting, power, and GPS wiring
  (PPS on JP5 pin 21; the header's other lines are 1.8 V).
- PlutoSky R2 base firmware: built from the vendor's published R2 patch plus two corrections to its
  device tree (boards/plutosky-7020-r2/patches): the Ethernet PHY's ID, and the PHY's transmit clock
  delay. Without them the R2 could stop sending on Ethernet after some boots while still receiving.
  `build-base-firmware.sh` applies a board's `patches/` after the vendor's patch, and the source
  archive includes them.
- PlutoSky R2: 10 MHz reference input. The bitstream keeps the board's PLL steering the 40 MHz
  oscillator only while it is locked to 10M_IN. Without a reference the oscillator runs free, instead
  of being pulled off frequency. `iri_cfg.sh ref-probe` tries again after a reference is connected,
  and the status page shows whether one is in use.
- Status page and `iri_cfg.sh health`: FPGA/CPU and radio chip temperatures, free memory and the
  decoder's memory.
- `iri_ring info` no longer names a PlutoSky 7020 R1 header pin when no GPS serial data arrives.
- PlutoSky 7020 R1: the bitstream, base firmware and decoder are the same as in v0.5.

## v0.5 (2026-12-08)

- Decoder: Iridium ring alerts as a local feed. With `FEED_IRA=udp:HOST:PORT` (settings page; off
  while empty) the decoder sends one JSON datagram per ring alert: the satellite, its spot beam, and a
  position (the satellite's own or its beam's centre on the ground), with the receive time, frequency
  and signal level. Ring alerts never go to airframes.io, acarshub or the other feeds, and the paging
  part of the frame is not decoded. docs/FEEDING.md describes the fields.
- A ring alert that needed error correction is sent only if the nearest other ring alert from the
  same satellite agrees with it.
- Error correction repairs up to two bits in each header codeword, the full strength of the code, so
  more weak ring alerts are decoded; the rule above guards them.
- Without GPS, `t` is the board's clock as of the ring alert's arrival, not the moment the decoder
  handled it. `time_quality` says how `t` was measured.
- The frequency of each ring alert is measured over the whole frame, and each alert carries its
  estimated uncertainty (`freq_sigma_hz`).
- The bitstream and base firmware are the same as in v0.4.

## v0.4 (2026-12-06)

- Decoder: the pieces of a message are usually one 90 ms slot apart but can be several slots apart,
  and those messages were dropped at reassembly. They are now joined, up to 16 slots apart.
- Decoder: the application JSON feed (`--feed-json`) also sends a multi-block message that never got
  its final block, as its joined text with `"more":true` and `"reassembly":"in progress"`. The
  other feeds already sent its blocks.
- Decoder: after a lost feed connection, the line logged when it is back names the loss and the
  first failed reconnect's reason.

## v0.3 (2026-12-05)

- Optional GPS serial input (new bitstream): with the module's TX on JP5 pin 9 the board reads its
  NMEA output. Clock steering pauses while the GPS reports no fix, the GPS sets the clock when there
  is no network time, and the status page shows the fix, satellites, GPS time and position.
- Clock steering measures the clock rate again when something steps the clock during or after the
  measurement, instead of locking to a wrong rate.
- The settings page no longer says a TCP feed waits for the first message.

## v0.2 (2026-12-04)

- Optional GPS PPS input: decoded frames and messages get receive times accurate to about a
  microsecond, and the board steers its system clock to GPS. The status page shows the pulses, the
  radio oscillator's error measured against GPS and the system clock's offset.
- TCP feeds such as airframes.io connect when the decoder starts and retry every 10 s while down,
  instead of waiting for the first message; each outage is logged once, with its reason.
- Guide for powering an active antenna (docs/ANTENNA_POWER.md); notes on moving a card to a new
  release (docs/UPDATING.md).

## v0.1 (2026-12-02)

First public release, for the OpenSourceSDRLab PlutoSky 7020 R1.

- FPGA capture of Iridium bursts across the band at 12.5 MS/s into a DDR ring.
- Decoder on the board's ARM: IDA frames, SBD, ACARS over Iridium with multi-block messages joined,
  and application decoding through libacars.
- Feeds to airframes.io (TCP), acarshub and others (UDP), and an application JSON feed.
- Status page; settings change over USB, or over Ethernet when `WEB_LAN_CHANGES` is on; SSH.
- DHCP and network time by default. The SSH host key and Ethernet address are made on first boot and
  kept on the SD card.
- Each release comes with the source of its base firmware and of the libraries linked into the
  Thaumas programs.
