#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Thaumas node settings, shared by SSH and the web page (one code path).
#   iri_cfg.sh get                 print the settings
#   iri_cfg.sh set KEY=VALUE ...   validate, save to SD:/iri/iri.conf, apply live where possible
#   iri_cfg.sh start-decoder | stop-decoder | restart-decoder | status
#   iri_cfg.sh capture-on | capture-off      FPGA capture into the ring (the radio stays tuned)
#   iri_cfg.sh ntp-now             one SNTP sync now
#   iri_cfg.sh net                 network, time and feed status
#   iri_cfg.sh health              temperatures (FPGA/CPU die, radio chip) and memory
#   iri_cfg.sh ref-probe           PlutoSky R2: try to lock to the 10 MHz reference (10M_IN) again
#   iri_cfg.sh has-refclk          exit status 0 on a board with a 10 MHz reference input (PlutoSky R2)
#   iri_cfg.sh check-password      exit 0 if the password on stdin is root's (set-password: set it from
#                                  stdin and keep it on the card; default-password: exit 0 if still 'analog')
#   iri_cfg.sh passwd              change root's password and keep it on the card (save-password: keep
#                                  the current one); the root file system is in RAM, so passwd alone lasts
#                                  only until the next reboot
#   iri_cfg.sh web-changes-allowed exit 0 if the web page may change settings for the client in REMOTE_ADDR
#                                  (always over USB; over Ethernet only with WEB_LAN_CHANGES=1)
# The decoder runs under iri_supervise.sh (restart with back-off, logs rotated at 1 MiB in RAM,
# /tmp/iri_decoder.stop pauses it so the ring can be used by hand).  stop-decoder sends SIGTERM to the supervisor.
# Every value is checked against a strict pattern before it is used or stored; nothing from the
# input is ever evaluated.  Live effect: GAIN at once; TRIM restarts capture (soft reset);
# STATION/FEED* restart the decoder; NET_DHCP, NTP and WEB_LAN_CHANGES at once; NTP_EVERY from the
# next resync.  Changes are serialised (one at a time) and iri.conf is replaced as a whole.
SD=${IRI_SD:-/media/iri}; CONF=$SD/iri/iri.conf; R=${IRI_RING:-/tmp/iri_ring}
[ -n "$IRI_TEST" ] && mount() { :; }   # test mode: no SD remount
KEYS="GAIN TRIM STATION FEED1 FEED2 FEED3 FEED4 FEED_JSON FEED_IRA NTP NTP_EVERY NET_DHCP DECODER_AUTOSTART WEB_LAN_CHANGES"
SUP=/tmp/iri_supervisor.pid
SHADOW=${IRI_SHADOW:-/etc/shadow}

# shellcheck source=iri.conf
load() { GAIN=60; TRIM=on; STATION=; FEED1=; FEED2=; FEED3=; FEED4=; FEED_JSON=; FEED_IRA=; NTP=pool.ntp.org; NTP_EVERY=3600
         NET_DHCP=1; DECODER_AUTOSTART=1; WEB_LAN_CHANGES=0; DECODER_ARGS=; [ -f "$CONF" ] && . "$CONF"; }

port_ok() {   # the part after the last ':' must be a port, 1-65535 (no ':' means no port given)
  case $1 in *:*) p=${1##*:}; [ "$p" -ge 1 ] 2>/dev/null && [ "$p" -le 65535 ] ;; *) return 0 ;; esac
}

valid() {   # valid KEY VALUE -> 0 if acceptable (empty clears optional keys)
  v=$2
  case $v in *"
"*) return 1 ;; esac   # one line only: grep checks the patterns below line by line
  case $1 in
    GAIN)      echo "$v" | grep -qE '^([0-9]|[1-6][0-9]|7[0-3])$' ;;
    TRIM)      echo "$v" | grep -qE '^(on|off|)$' ;;
    STATION)   echo "$v" | grep -qE '^[A-Za-z0-9_-]{0,32}$' ;;
    FEED[1-4]) echo "$v" | grep -qE '^((tcp|udp):[A-Za-z0-9.-]{1,64}:[0-9]{1,5})?$' && port_ok "$v" ;;
    FEED_JSON|FEED_IRA) echo "$v" | grep -qE '^(udp:[A-Za-z0-9.-]{1,64}:[0-9]{1,5})?$' && port_ok "$v" ;;
    NTP)       echo "$v" | grep -qE '^([A-Za-z0-9.-]{1,64}(:[0-9]{1,5})?)?$' && port_ok "$v" ;;
    NTP_EVERY) echo "$v" | grep -qE '^[0-9]{2,6}$' && [ "$v" -ge 60 ] ;;   # public servers ask for no more
    NET_DHCP)  echo "$v" | grep -qE '^(1|0|)$' ;;
    DECODER_AUTOSTART|WEB_LAN_CHANGES) echo "$v" | grep -qE '^(1|0)$' ;;
    *) return 1 ;;
  esac
}

save_key() {   # save_key FILE KEY VALUE (validated already); keeps the comment column
  if grep -q "^$2=" "$1"; then
    sed -i "s|^$2=[^ #]*|$2=$3|" "$1"
  else
    echo "$2=$3" >> "$1"
  fi
}

LOCK=/tmp/iri_cfg.lock
lock() {   # one change at a time: SSH and the web page can run this script together
  for _ in $(seq 1 30); do
    if mkdir $LOCK 2>/dev/null; then echo $$ > $LOCK/pid; trap 'rm -rf $LOCK' EXIT; return 0; fi
    p=$(cat $LOCK/pid 2>/dev/null)
    if [ -n "$p" ] && [ ! -d "/proc/$p" ]; then rm -rf $LOCK; continue; fi   # left by a killed run
    sleep 1
  done
  echo "another settings change is still running: try again"; return 1
}

iio_dir() { dirname "$(grep -l ad9361-phy /sys/bus/iio/devices/iio:device*/name 2>/dev/null | head -1)"; }

decoder_args() {
  load; A="$DECODER_ARGS"
  [ -n "$STATION" ] && A="$A --station $STATION"
  for f in "$FEED1" "$FEED2" "$FEED3" "$FEED4"; do [ -n "$f" ] && A="$A --feed $f"; done
  [ -n "$FEED_JSON" ] && A="$A --feed-json $FEED_JSON"
  [ -n "$FEED_IRA" ] && A="$A --feed-ira $FEED_IRA"   # ring alerts, local only; not one of the 4 feeds
  echo "$A"
}

alive() { [ -f "$1" ] && kill -0 "$(cat "$1")" 2>/dev/null; }

start_decoder() {
  [ -f "$SD/iri/decoder" ] || { echo "no SD:/iri/decoder installed"; return 0; }
  alive $SUP && { echo "decoder already running"; return 0; }
  cp "$SD/iri/decoder" /tmp/iri_decoder && chmod +x /tmp/iri_decoder
  cp "$SD/iri/iri_supervise.sh" /tmp/iri_supervise.sh
  A=$(decoder_args)
  # $A is split into separate arguments on purpose.  STATION and FEED* were checked by valid();
  # DECODER_ARGS is whatever iri.conf holds, so file-name expansion stays off while it is split.
  set -f
  # shellcheck disable=SC2086
  nohup sh /tmp/iri_supervise.sh /tmp/iri_decoder $A < /dev/null > /dev/null 2>&1 &
  set +f
  echo $! > $SUP
  echo "decoder started (supervised)"
}

stop_decoder() {
  if alive $SUP; then
    kill -TERM "$(cat $SUP)"            # the supervisor stops the decoder cleanly, then exits
    for _ in $(seq 1 15); do alive $SUP || break; sleep 1; done
    if alive $SUP; then echo "decoder still stopping after 15 s (see /tmp/iri_decoder.log)"; return 1; fi
  fi
  rm -f $SUP
  echo "decoder stopped"
}

status() {
  load
  p=$(pidof iri_decoder | cut -d' ' -f1)
  if [ -n "$p" ]; then
    up=$(awk -v s="$(cut -d' ' -f22 "/proc/$p/stat")" -v h="$(getconf CLK_TCK 2>/dev/null || echo 100)" -v u="$(cut -d' ' -f1 /proc/uptime)" 'BEGIN { printf "%d", u - s / h }')
    echo "decoder: running (pid $p, up ${up}s, $(md5sum /tmp/iri_decoder | cut -c1-8))"
  elif alive $SUP && [ -e /tmp/iri_decoder.stop ]; then echo "decoder: paused (stop file /tmp/iri_decoder.stop present)"
  elif alive $SUP; then echo "decoder: restarting (see /tmp/iri_decoder.log)"
  elif [ -f "$SD/iri/decoder" ]; then echo "decoder: stopped"
  else echo "decoder: not installed"; fi
  echo "autostart: $([ "$DECODER_AUTOSTART" = 1 ] && echo on || echo off)"
  c=$(devmem 0x43C10008 32 2>/dev/null); echo "capture: $([ "$c" = 0x00000005 ] && echo on || echo "off ($c)")"
}

ntp_target() {   # NTP=host[:port] -> IP[:port]; names via busybox nslookup (static iri_sntp has no NSS)
  h=${1%%:*}; p=; [ "$h" != "$1" ] && p=":${1#*:}"
  if echo "$h" | grep -qE '^[0-9]+(\.[0-9]+){3}$'; then echo "$h$p"; return; fi
  ip=$(nslookup "$h" 2>/dev/null | awk '/^Name:/ {n=1} n && /Address/ { for (i = 1; i <= NF; i++) if ($i ~ /^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$/) a = $i } END { print a }')
  [ -n "$ip" ] && echo "$ip$p"
}

hash_like() {   # hash_like PASSWORD-ON-STDIN HASH: print the crypt of stdin with HASH's method and salt
  t=$(echo "$1" | cut -d'$' -f2); salt=$(echo "$1" | cut -d'$' -f3)
  case $t in 1) m=md5 ;; 5) m=sha256 ;; 6) m=sha512 ;; *) return 1 ;; esac
  mkpasswd -m $m -S "$salt"
}
check_password() {   # password on stdin
  h=$(grep '^root:' "$SHADOW" | cut -d: -f2); [ -n "$h" ] || return 1
  [ "$(hash_like "$h")" = "$h" ]
}
set_password() {     # new password on stdin
  IFS= read -r pw
  [ ${#pw} -ge 6 ] || { echo "the password must have at least 6 characters"; return 1; }
  case $pw in *:*) echo "the password must not contain ':'"; return 1 ;; esac
  h=$(printf '%s\n' "$pw" | mkpasswd -m sha256) && [ -n "$h" ] || { echo "could not hash the password"; return 1; }
  t=$(mktemp) || { echo "cannot create a temporary file"; return 1; }
  if ! awk -v h="$h" -F: 'BEGIN { OFS = ":" } $1 == "root" { $2 = h } { print }' "$SHADOW" > "$t" ||
     ! grep -q "^root:$h:" "$t" || ! cat "$t" > "$SHADOW"; then
    rm -f "$t"; echo "could not update $SHADOW: password not changed"; return 1
  fi
  rm -f "$t"
  save_password
}
DHCP_PID=/var/run/iri_udhcpc.pid; NTP_PID=/tmp/iri_ntp_loop.pid
dhcp_on() {
  alive $DHCP_PID && { echo "DHCP already running on eth0"; return 0; }
  udhcpc -i eth0 -b -t 5 -T 2 -p $DHCP_PID > /tmp/iri_dhcp.log 2>&1
  sleep 3; echo "DHCP started on eth0: $(ip -4 addr show eth0 | grep -o 'inet [0-9./]*' | grep -v 'inet 169[.]254[.]' || echo 'no lease yet, retrying in the background')"
}
dhcp_off() {
  if alive $DHCP_PID; then kill -USR2 "$(cat $DHCP_PID)" 2>/dev/null; sleep 1; kill "$(cat $DHCP_PID)" 2>/dev/null; fi
  alive /var/run/udhcpc.eth0.pid && kill "$(cat /var/run/udhcpc.eth0.pid)" 2>/dev/null   # the base firmware's client
  rm -f $DHCP_PID; echo "DHCP stopped on eth0 (lease released)"
}
net_status() {
  for i in usb0 eth0; do
    [ -d /sys/class/net/$i ] || continue
    a=$(ip -4 addr show $i | grep -o 'inet [0-9./]*' | cut -d' ' -f2 | tr '\n' ' ')
    l=$(cat /sys/class/net/$i/carrier 2>/dev/null)
    case $a in 169.254.*) a="$a(self-assigned: no DHCP lease)" ;; esac
    echo "$i: ${a:-no address}  link $( [ "$l" = 1 ] && echo up || echo down)"
  done
  echo "DHCP on eth0: $(alive $DHCP_PID && echo running || echo off)"
  echo "gateway: $(ip route | awk '/^default/ { print $3 " (" $5 ")"; exit }')"
  echo "DNS: $(grep '^nameserver' /etc/resolv.conf 2>/dev/null | awk '{ print $2 }' | tr '\n' ' ')"
  if [ -f /tmp/iri_time_synced ]; then echo "time: synced ($(cut -d' ' -f3 /tmp/iri_time_synced))"; else echo "time: not synced (feeds send nothing until it is)"; fi
  [ -f /tmp/iri_status.json ] && grep -o '"feeds":\[.*\]' /tmp/iri_status.json | sed 's/"feeds"://; s/},{/}\n{/g; s/[][{}"]//g; s/,/  /g'
}

save_password() {   # keep root's password hash on the card; autorun.sh restores it at boot
  l=$(grep '^root:' "$SHADOW")
  echo "$l" | grep -qE '^root:[$][0-9a-z]+[$][./0-9A-Za-z$]+:' || { echo "no usable root password hash in $SHADOW"; return 1; }
  mount -o remount,rw "$SD" || { echo "cannot remount SD rw"; return 1; }
  if ! { echo "$l" > "$SD/iri/root.shadow.new" && mv "$SD/iri/root.shadow.new" "$SD/iri/root.shadow"; }; then
    rm -f "$SD/iri/root.shadow.new"; sync; mount -o remount,ro "$SD"
    echo "could not write the password to the card: it lasts only until the next reboot"; return 1
  fi
  sync; mount -o remount,ro "$SD"
  echo "root password saved on the card; it is restored at every boot"
}

# Temperatures and memory: a few sysfs and /proc reads, nothing kept or written.
health() {
  for d in /sys/bus/iio/devices/iio:device*; do
    case "$(cat "$d/name" 2>/dev/null)" in
      xadc) z=$(awk -v r="$(cat "$d/in_temp0_raw")" -v o="$(cat "$d/in_temp0_offset")" -v s="$(cat "$d/in_temp0_scale")" \
                'BEGIN { printf "%.1f", (r + o) * s / 1000 }' 2>/dev/null) ;;
      ad9361-phy) a=$(awk -v t="$(cat "$d/in_temp0_input")" 'BEGIN { printf "%.1f", t / 1000 }' 2>/dev/null) ;;
    esac
  done
  echo "temperature: FPGA/CPU ${z:-n/a} C, radio ${a:-n/a} C"
  m=$(awk '/^MemTotal:/ { t = $2 } /^MemAvailable:/ { v = $2 } END { printf "memory: %d MB available of %d MB", v / 1024, t / 1024 }' /proc/meminfo)
  p=$(pidof iri_decoder) && r=$(awk '/^VmRSS:/ { printf ", decoder %d MB", $2 / 1024 }' "/proc/${p%% *}/status" 2>/dev/null)
  echo "$m$r"
  refclk_status
}

# PlutoSky R2 only (its Ethernet is in the FPGA): the 40 MHz oscillator locks to 10M_IN.  The FPGA
# reports on PS GPIO (EMIO 17 = locked, 18 = charge pump on) and takes a probe request on EMIO 19.
REFG=$((960 + 17))
has_refclk() { [ -e /proc/device-tree/__symbols__/gmii_to_rgmii_0 ]; }   # PlutoSky R2: Ethernet through the FPGA
gpio_in() { [ -d "/sys/class/gpio/gpio$1" ] || echo "$1" > /sys/class/gpio/export 2>/dev/null; cat "/sys/class/gpio/gpio$1/value" 2>/dev/null; }
refclk_status() {
  has_refclk || return 0
  case "$(gpio_in $REFG)$(gpio_in $((REFG + 1)))" in
    11) echo "10 MHz reference: locked (the oscillator follows 10M_IN)" ;;
    01) echo "10 MHz reference: trying to lock" ;;
    *)  echo "10 MHz reference: not in use (oscillator free-running; after connecting one: ref-probe on the status page, or iri_cfg.sh ref-probe)" ;;
  esac
}
refclk_probe() {
  has_refclk || { echo "this board has no 10 MHz reference input"; return 1; }
  g=$((REFG + 2))
  [ -d "/sys/class/gpio/gpio$g" ] || echo "$g" > /sys/class/gpio/export
  echo out > "/sys/class/gpio/gpio$g/direction" && echo 0 > "/sys/class/gpio/gpio$g/value"
  echo 1 > "/sys/class/gpio/gpio$g/value"; echo 0 > "/sys/class/gpio/gpio$g/value"
  sleep 1; refclk_status
}

case "$1" in
  get)
    load; for k in $KEYS DECODER_ARGS; do eval "echo $k=\${$k}"; done ;;
  set)
    shift; [ $# -gt 0 ] || { echo "usage: iri_cfg.sh set KEY=VALUE ..."; exit 2; }
    for kv in "$@"; do
      k=${kv%%=*}; v=${kv#*=}
      valid "$k" "$v" || { echo "rejected: $k (bad value)"; exit 1; }
    done
    lock || exit 1
    load; n=0   # the decoder takes at most 4 feeds in total
    for k in FEED1 FEED2 FEED3 FEED4 FEED_JSON; do
      v=$(eval echo "\$$k"); for kv in "$@"; do [ "${kv%%=*}" = $k ] && v=${kv#*=}; done
      [ -n "$v" ] && n=$((n + 1))
    done
    [ $n -le 4 ] || { echo "rejected: at most 4 feeds in total (FEED1-FEED4 and FEED_JSON together)"; exit 1; }
    mount -o remount,rw "$SD" || { echo "cannot remount SD rw"; exit 1; }
    new=$CONF.new   # build the whole new file, then replace iri.conf in one rename
    ok=; cp "$CONF" "$new" && ok=1
    for kv in "$@"; do [ -n "$ok" ] && { save_key "$new" "${kv%%=*}" "${kv#*=}" || ok=; }; done
    if [ -z "$ok" ] || ! mv "$new" "$CONF"; then
      rm -f "$new"; sync; mount -o remount,ro "$SD"; echo "could not write $CONF: nothing was changed"; exit 1
    fi
    sync; mount -o remount,ro "$SD"
    load; restart_dec=; restart_cap=
    for kv in "$@"; do
      case ${kv%%=*} in
        GAIN)   d=$(iio_dir); [ -n "$d" ] && echo "$GAIN" > "$d/in_voltage0_hardwaregain" && echo "gain now $(cat "$d/in_voltage0_hardwaregain")" ;;
        TRIM)   restart_cap=1 ;;
        STATION|FEED*) restart_dec=1 ;;
        DECODER_AUTOSTART) echo "autostart saved ($DECODER_AUTOSTART)" ;;
        WEB_LAN_CHANGES) echo "web page changes over Ethernet: $([ "$WEB_LAN_CHANGES" = 1 ] && echo allowed || echo "off (USB only)")" ;;
        NET_DHCP) if [ "$NET_DHCP" = 1 ]; then dhcp_on; else dhcp_off; fi ;;
        NTP)    if [ -n "$NTP" ]; then
                  alive $NTP_PID || $0 ntp-loop
                  ( $0 ntp-now > /tmp/iri_sntp.log 2>&1 & ); echo "NTP: syncing with $NTP now"
                else echo "NTP off (the running clock is kept)"; fi ;;
        *) echo "${kv%%=*}: saved, takes effect at next boot" ;;
      esac
    done
    if [ -n "$restart_cap" ]; then
      [ -n "$TRIM" ] && $R trim $TRIM; $R auto > /dev/null; echo "capture restarted: $($R info | grep '^trim')"
    fi
    [ -n "$restart_dec" ] && alive $SUP && { stop_decoder && start_decoder; }
    echo "saved" ;;
  passwd) lock || exit 1; passwd -a sha256 root && save_password ;;
  net) net_status ;;
  health) health ;;
  ref-probe) refclk_probe ;;
  has-refclk) has_refclk ;;
  check-password) check_password ;;
  set-password) lock || exit 1; set_password ;;
  default-password) echo analog | { h=$(grep '^root:' "$SHADOW" | cut -d: -f2); [ "$(hash_like "$h")" = "$h" ]; } ;;
  save-password) save_password ;;
  start-decoder) start_decoder ;;
  stop-decoder) stop_decoder ;;
  restart-decoder) stop_decoder && start_decoder ;;
  web-changes-allowed)   # REMOTE_ADDR is the web client: allowed over USB, over Ethernet only if enabled
    load; [ "$WEB_LAN_CHANGES" = 1 ] && exit 0
    a=${REMOTE_ADDR#::ffff:}
    echo "$a" | grep -qE '^[0-9]{1,3}([.][0-9]{1,3}){3}$' && ip route get "$a" 2>/dev/null | grep -q ' dev usb0 ' ;;
  status) status ;;
  capture-on) load; $R auto > /dev/null; echo "capture on" ;;
  capture-off) devmem 0x43C10008 32 0; echo "capture off (radio still tuned)" ;;
  ntp-now) load; [ -n "$NTP" ] || { echo "no NTP server set"; exit 1; }
           t=$(ntp_target "$NTP"); [ -n "$t" ] || { echo "cannot resolve $NTP"; exit 1; }
           /tmp/iri_sntp -r 3 -k /tmp/iri_pps_clock "$t" ;;
  ntp-loop) load; [ -n "$NTP" ] || exit 0       # in the background: retry every 10 s until the first good sync
           alive $NTP_PID && { echo "ntp: already running"; exit 0; }   # (the network may come up later), then every
           [ -x /tmp/iri_sntp ] || { cp "$SD/iri/iri_sntp" /tmp/iri_sntp && chmod +x /tmp/iri_sntp; }   # NTP_EVERY s;
           (                                         # settings are re-read each round, so changes apply
             until load; [ -n "$NTP" ] && t=$(ntp_target "$NTP") && [ -n "$t" ] && /tmp/iri_sntp -r 2 "$t" > /tmp/iri_sntp.log 2>&1; do sleep 10; done
             while load; sleep $NTP_EVERY; do [ -n "$NTP" ] || continue; t=$(ntp_target "$NTP"); [ -n "$t" ] && /tmp/iri_sntp -r 3 -k /tmp/iri_pps_clock "$t" > /tmp/iri_sntp.log 2>&1; done
           ) > /dev/null 2>&1 &
           echo $! > $NTP_PID
           echo "ntp: background sync to $NTP started" ;;
  *) sed -n '4,17p' "$0"; exit 2 ;;
esac
