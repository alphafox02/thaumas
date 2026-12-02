# Changelog

## v0.1 (unreleased)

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
