# Troubleshooting

| What you see | Check |
|---|---|
| The board does not appear over USB | The cable is in the board's data port (USB OTG on the PlutoSky 7020 R1, USB2.0 on the R2), and the cable carries data. Wait a full minute after power-on. On macOS, set `usb_ethernet_mode = ncm` (see the getting-started guide, step 3). |
| The web page does not load | Use `http://` (not https) and the full path `/cgi-bin/iri.cgi`. |
| **Control** shows `decoder: stopped` or `restarting` | Enter the root password next to `start-decoder` and press it. The boot log is `/tmp/iri_boot.log` and the decoder log `/tmp/iri_decoder.log` (over SSH). A decoder that keeps restarting often means more than 4 feeds are set. |
| Bursts but no IDA frames | Antenna placement (clear view of the sky) and antenna power (bias-T). |
| Feeds' `held_no_time` keeps growing | The clock is not set. NTP is on by default (`pool.ntp.org`) but needs a DHCP lease with a working gateway and DNS: check **Network**. (A count from before the first sync is normal.) |
| A TCP feed shows `connected:false` | Normal until the first message is decoded: the feed connects then. If `sent` stays 0 for long, check the antenna and **Recent ACARS**. |
| "Changes are not accepted over Ethernet", or no password fields on the page | By design: the page is plain HTTP, so changes are made over USB (`http://192.168.2.1/cgi-bin/iri.cgi`) or SSH. See the getting-started guide, step 7, to allow them from your network. |
| "Wrong password" | The root password, as set in the web page or over SSH with `/media/iri/iri/iri_cfg.sh passwd`. (Plain `passwd` over SSH lasts only until the next reboot.) |
| Forgot the password | Take the SD card out, delete `iri/root.shadow` on it, and boot: the password is `analog` again (or, if one was ever saved in the board's flash with its original firmware, that one). |
| PlutoSky R2: `10 MHz reference: not in use` with a reference connected | The reference was connected after power-up: press **ref-probe** on the status page over USB, or run `/media/iri/iri/iri_cfg.sh ref-probe`, or restart. If it still does not lock, check the reference's frequency (10 MHz), level and cable. |
| Need the base firmware | Delete `iri_enable` on the card (see the end of the getting-started guide). |
