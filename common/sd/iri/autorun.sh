#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Thaumas node startup, from SD:/iri (read-only).  Log: /tmp/iri_boot.log
# Settings in SD:/iri/iri.conf.  An optional decoder SD:/iri/decoder is started last.
IRI=/media/iri/iri
echo "iri autorun start"; cat /proc/uptime
LO=1621250000; FS=12500000; GAIN=60; TRIM=on; NET_DHCP=1; NTP=pool.ntp.org; DECODER_AUTOSTART=1
# shellcheck source=iri.conf
[ -f $IRI/iri.conf ] && . $IRI/iri.conf
cp $IRI/iri_ring /tmp/iri_ring && chmod +x /tmp/iri_ring
# stable SSH identity: the root file system is in RAM, so a host key made at boot is lost at
# the next one.  Keep the first one on the card (per board; never shipped in a release).
K=$IRI/dropbear_ed25519_host_key; H=/etc/dropbear/dropbear_ed25519_host_key
if [ -f $K ]; then
  if ! cmp -s $K $H; then
    cp $K $H && chmod 600 $H
    for p in $(pidof dropbear); do                  # restart only the listener (parent = init)
      [ "$(cut -d' ' -f4 "/proc/$p/stat")" = 1 ] && kill "$p"
    done
    /usr/sbin/dropbear -R
  fi
elif [ -f $H ] || dropbearkey -t ed25519 -f $H > /dev/null 2>&1; then
  mount -o remount,rw /media/iri && cp $H $K && sync; mount -o remount,ro /media/iri
fi
# stable Ethernet address: the board has no MAC address of its own, so Linux picks a random one
# at every boot and DHCP would hand out a new IP address each time.  Keep the first one on the card.
# The base firmware starts its own DHCP client on eth0 (with the random address) before this script.
# Stop it, which releases its lease, so that only one client runs, with the kept address, and so that
# NET_DHCP=0 really means no DHCP.
if [ -f /var/run/udhcpc.eth0.pid ]; then
  kill "$(cat /var/run/udhcpc.eth0.pid)" 2>/dev/null; sleep 1; ip -4 addr flush dev eth0 2>/dev/null
fi
M=$IRI/eth_mac
if [ -f $M ] && mac=$(head -1 $M) && echo "$mac" | grep -qE '^[0-9a-f][02468ace](:[0-9a-f]{2}){5}$'; then
  [ "$(cat /sys/class/net/eth0/address)" = "$mac" ] ||
    { ip link set eth0 down; ip link set eth0 address "$mac"; ip link set eth0 up; }
elif [ -e /sys/class/net/eth0 ]; then
  mount -o remount,rw /media/iri && cat /sys/class/net/eth0/address > $M && sync; mount -o remount,ro /media/iri
fi
echo "eth0 mac: $(cat /sys/class/net/eth0/address 2>/dev/null)"
# login banner: say what this is
V=$(head -1 $IRI/VERSION 2>/dev/null)
printf '\nThaumas %s\nWeb page: http://192.168.2.1/cgi-bin/iri.cgi over USB, or this board'"'"'s Ethernet address.\n\n' \
  "${V:-(unknown version)}" >> /etc/motd
# root password: the root file system is in RAM, so "iri_cfg.sh passwd" keeps the hash on the card
SHADOW=${IRI_SHADOW:-/etc/shadow}; P=$IRI/root.shadow
if [ -f $P ] && l=$(head -1 $P) && echo "$l" | grep -qE '^root:[$][0-9a-z]+[$][./0-9A-Za-z$]+:'; then
  awk -v l="$l" -F: '$1 == "root" { print l; next } { print }' "$SHADOW" > /tmp/.iri_shadow && cat /tmp/.iri_shadow > "$SHADOW"
  rm -f /tmp/.iri_shadow; echo "root password restored from the card"
fi
# network time (optional): DHCP on the GbE port, then SNTP once and every NTP_EVERY seconds.
# The board has no RTC: without this the clock starts at 1970 and a feeder must not send.
if [ "$NET_DHCP" = 1 ]; then
  udhcpc -i eth0 -b -t 5 -T 2 -p /var/run/iri_udhcpc.pid > /tmp/iri_dhcp.log 2>&1   # stays running: renews the lease
  sleep 2; echo "dhcp: $(ip -4 addr show eth0 | grep -o "inet [0-9./]*" | grep -v "inet 169[.]254[.]" || echo "no lease yet (retrying in background)")"
fi
if [ -n "$NTP" ] && [ -f $IRI/iri_sntp ]; then
  cp $IRI/iri_sntp /tmp/iri_sntp && chmod +x /tmp/iri_sntp
  cp $IRI/iri_cfg.sh /tmp/iri_cfg.sh && chmod +x /tmp/iri_cfg.sh && /tmp/iri_cfg.sh ntp-loop
fi
echo "ssh host key: $(dropbearkey -y -f $H | grep -i fingerprint)"
# FCLK2 must be 125 MHz (U-Boot sets it); never re-lock the SLCR
if [ "$(devmem 0xF8000190 32)" != "0x00100800" ]; then
  devmem 0xF8000008 32 0xDF0D; devmem 0xF8000190 32 0x00100800
fi
echo "fclk2 $(devmem 0xF8000190 32)  core id $(devmem 0x43C10000 32) abi $(devmem 0x43C10004 32)"
# wait for the AD9361 and ADC drivers
D=
for _ in $(seq 1 60); do
  P=$(grep -l ad9361-phy /sys/bus/iio/devices/iio:device*/name 2>/dev/null | head -1)
  if [ -n "$P" ] && grep -q cf-ad9361-lpc /sys/bus/iio/devices/iio:device*/name 2>/dev/null; then D=$(dirname "$P"); break; fi
  sleep 1
done
[ -n "$D" ] || { echo "AD9361 not found, giving up"; exit 1; }
echo $LO > "$D/out_altvoltage0_RX_LO_frequency"
echo $FS > "$D/in_voltage_sampling_frequency"
echo $((FS * 24 / 25)) > "$D/in_voltage_rf_bandwidth"
echo manual > "$D/in_voltage0_gain_control_mode"
echo $GAIN > "$D/in_voltage0_hardwaregain"
echo "rf: lo $(cat "$D/out_altvoltage0_RX_LO_frequency") fs $(cat "$D/in_voltage_sampling_frequency") gain $(cat "$D/in_voltage0_hardwaregain")"
# the AD9361 re-tunes and recalibrates after these writes; let it settle before the
# capture starts (otherwise the first seconds are noisy)
sleep 3
# trim: set before auto, which restarts capture.  Bitstreams without it just log an error here.
[ -n "$TRIM" ] && /tmp/iri_ring trim $TRIM
/tmp/iri_ring auto
sleep 1; /tmp/iri_ring info
# GPS PPS, if one is connected: steer the system clock to it once network time has named the second
/tmp/iri_ring ppsclock > /tmp/iri_ppsclock.log 2>&1 < /dev/null &
# settings tool + web page (busybox httpd from the stock firmware serves /www; costs nothing unless opened)
cp $IRI/iri_cfg.sh /tmp/iri_cfg.sh 2>/dev/null && chmod +x /tmp/iri_cfg.sh
if [ -f $IRI/iri.cgi ]; then mkdir -p /www/cgi-bin && cp $IRI/iri.cgi /www/cgi-bin/iri.cgi && chmod +x /www/cgi-bin/iri.cgi; fi
# decoder (ARM side): supervised; starts at boot unless DECODER_AUTOSTART=0.  The FPGA and radio
# above always run; the page and `iri_cfg.sh start-decoder|stop-decoder` control the decoder.
if [ -f $IRI/decoder ] && [ "${DECODER_AUTOSTART:-1}" != 0 ]; then
  /tmp/iri_cfg.sh start-decoder
fi
echo "iri autorun done"; cat /proc/uptime
