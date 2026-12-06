# Changelog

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
