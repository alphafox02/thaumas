# Updating a part, and what survives a reboot

## What is permanent

The board runs from RAM. At every boot U-Boot loads Linux and the root file system from the SD card
into memory, so **any change made on the running board outside the SD card is lost at the next
reboot.** Only the SD card is permanent:

| Place | Survives a reboot | What lives there |
|---|---|---|
| SD card, mounted read-only at `/media/iri` | Yes | bitstream, `uEnv.txt`, `iri/` (settings, decoder, tools, scripts; and, written by the board: SSH host key, Ethernet address `eth_mac`, password `root.shadow`) |
| `/` and `/tmp` on the board | No (RAM) | running copies, logs, status files |

At boot, `iri/autorun.sh` copies the programs from `SD:/iri/` to `/tmp` and starts them from there. So
to change anything for good, change it on the card.

## Moving to a new release

Copy everything in the new release's `sd/` folder over the card, including the bitstream
(`iri.bit.bin`), **except `iri/iri.conf`**: that file holds your settings, and the one in the release
is the blank template. The password (`iri/root.shadow`), SSH host key and Ethernet address
(`iri/eth_mac`) are not in releases, so they stay as they are. Then put the card back and power on. If
you did copy `iri.conf` over, enter the settings again on the web page.

## Replacing the decoder with one you built

Either take the card out and copy your binary to `iri/decoder` on a PC, or do it over SSH:

```
scp -O thaumas-decoder root@192.168.2.1:/tmp/decoder.new     # -O: the board has no SFTP server
ssh root@192.168.2.1
chmod +x /tmp/decoder.new && /tmp/decoder.new 2>&1 | head -1   # an ARM build prints its usage line
mount -o remount,rw /media/iri
cp /media/iri/iri/decoder /media/iri/iri/decoder.previous     # keep a way back
cp /tmp/decoder.new /media/iri/iri/decoder.new && sync        # copy first, then swap in one step
mv /media/iri/iri/decoder.new /media/iri/iri/decoder && sync
mount -o remount,ro /media/iri
/media/iri/iri/iri_cfg.sh restart-decoder
```

If the test line says `not found` or `Exec format error`, the binary is not a static ARM build: do not
install it.

To go back, copy `decoder.previous` over `decoder` the same way and restart again. The same pattern
works for `iri_ring`, `iri_sntp` and the scripts in `iri/` (restart the board for those).

## Changing settings

`/media/iri/iri/iri_cfg.sh set KEY=VALUE ...` checks the value, saves it to `iri/iri.conf` and applies
it where it can; the status page does the same from a browser over USB (or over Ethernet with
`WEB_LAN_CHANGES=1`).
