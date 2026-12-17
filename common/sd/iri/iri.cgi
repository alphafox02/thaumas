#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Thaumas node status and settings page (busybox httpd CGI, /www/cgi-bin/iri.cgi).
# Costs nothing unless opened: no auto-refresh unless ?auto=N (N >= 5 s).  Settings go through
# iri_cfg.sh, which validates every value; nothing from the request is evaluated here.
# Anyone who can reach the page may read it.  Every change needs root's password, and changes are
# accepted only over the USB network unless WEB_LAN_CHANGES=1: the page is plain HTTP, so over
# Ethernet the password would cross the local network unencrypted.
CFG=${IRI_CFG:-/tmp/iri_cfg.sh}; R=${IRI_RING:-/tmp/iri_ring}
esc() { sed -e 's/&/\&amp;/g' -e 's/</\&lt;/g' -e 's/>/\&gt;/g' -e 's/"/\&quot;/g'; }
dec() { httpd -d "$1" 2>/dev/null; }
set -f   # request values must never expand as file names
ALLOW=; $CFG web-changes-allowed && ALLOW=1
PWLOCK=/tmp/iri_cgi_pw.lock

echo "Content-Type: text/html; charset=utf-8"; echo
AUTO=$(echo "$QUERY_STRING" | sed -n 's/.*auto=\([0-9]*\).*/\1/p'); [ -n "$AUTO" ] && [ "$AUTO" -lt 5 ] && AUTO=5
echo "<!DOCTYPE html><html><head><meta charset=utf-8><title>Thaumas node</title>"
[ -n "$AUTO" ] && echo "<meta http-equiv=refresh content=\"$AUTO\">"
cat <<'EOF'
<style>body{font-family:sans-serif;margin:1em;max-width:70em}pre{background:#111;color:#ddd;padding:.6em;overflow-x:auto;font-size:12px}
table td{padding:2px 8px}input[type=text]{width:22em}h2{margin-top:1.2em}.ok{color:#080}.bad{color:#b00}</style></head><body>
<h1>Thaumas node</h1>
EOF

field() { for pair in $(echo "$BODY" | tr '&' ' '); do [ "$(dec "${pair%%=*}")" = "$1" ] && { dec "${pair#*=}"; return; }; done; }
check_pw() {   # one check at a time, with a pause after a wrong password: about one guess per 2 s in all
  for _ in $(seq 1 20); do
    if mkdir $PWLOCK 2>/dev/null; then
      echo $$ > $PWLOCK/pid
      field password | $CFG check-password; r=$?
      [ $r = 0 ] || sleep 2
      rm -rf $PWLOCK; return $r
    fi
    p=$(cat $PWLOCK/pid 2>/dev/null)
    if [ -n "$p" ] && [ ! -d "/proc/$p" ]; then rm -rf $PWLOCK; continue; fi   # left by a killed request
    sleep 1
  done
  return 1
}
if [ "$REQUEST_METHOD" = POST ] && [ -z "$ALLOW" ]; then
  echo "<h2 class=bad>Changes are not accepted over Ethernet: nothing was changed</h2>"
elif [ "$REQUEST_METHOD" = POST ] && [ -n "$CONTENT_LENGTH" ] && [ "$CONTENT_LENGTH" -lt 4096 ]; then
  BODY=$(head -c "$CONTENT_LENGTH")
  if ! check_pw; then
    echo "<h2 class=bad>Wrong password: nothing was changed</h2>"; BODY=
  fi
  ACT=$(field action | sed -n 's/^\([a-z-]*\)$/\1/p')
  case $ACT in start-decoder|stop-decoder|restart-decoder|capture-on|capture-off|ref-probe)
    echo "<h2>Action</h2><pre>"; $CFG "$ACT" 2>&1 | esc; echo "</pre>"; BODY= ;;
    set-password)
      echo "<h2>Password</h2><pre>"
      if [ "$(field new1)" != "$(field new2)" ]; then echo "the two new passwords differ: not changed"
      else field new1 | $CFG set-password 2>&1 | esc; fi
      echo "</pre>"; BODY= ;;
  esac
  set --
  for pair in $(echo "$BODY" | tr '&' ' '); do
    k=$(dec "${pair%%=*}"); v=$(dec "${pair#*=}")
    case $k in GAIN|TRIM|STATION|FEED1|FEED2|FEED3|FEED4|FEED_JSON|FEED_IRA|NTP|NTP_EVERY|NET_DHCP|DECODER_AUTOSTART|WEB_LAN_CHANGES)
      old=$($CFG get | sed -n "s/^$k=//p")
      [ "$v" != "$old" ] && set -- "$@" "$k=$v" ;;
    esac
  done
  if [ -n "$BODY" ]; then
    echo "<h2>Apply</h2><pre>"
    if [ $# -gt 0 ]; then $CFG set "$@" 2>&1 | esc; else echo "nothing changed"; fi
    echo "</pre>"
  fi
fi

USB_PAGE=http://192.168.2.1/cgi-bin/iri.cgi
if echo analog | $CFG default-password 2>/dev/null; then
  if [ -n "$ALLOW" ]; then echo "<p class=bad><b>The root password is still the default (analog). Change it below.</b></p>"
  else echo "<p class=bad><b>The root password is still the default (analog). Change it over USB ($USB_PAGE) or SSH.</b></p>"; fi
fi
if [ -z "$ALLOW" ]; then
  echo "<p>Over Ethernet this page shows status only. Settings and the password are changed over the USB connection"
  echo "($USB_PAGE), because the page is not encrypted. To allow changes from your network as well, set"
  echo "WEB_LAN_CHANGES to 1 there.</p>"
elif [ "$($CFG get | sed -n 's/^WEB_LAN_CHANGES=//p')" = 1 ]; then
  echo "<p>Changes over Ethernet are on (WEB_LAN_CHANGES=1): the password crosses your network unencrypted.</p>"
fi
PW='<input type=password name=password placeholder="root password" size=14>'
echo "<p><a href=\"iri.cgi\">refresh</a> · <a href=\"iri.cgi?auto=10\">auto-refresh 10 s</a> · <a href=\"iri.cgi\">stop</a></p>"

echo "<h2>Control</h2><pre>"; $CFG status 2>&1 | esc; echo "</pre>"
REF=; $CFG has-refclk && REF=ref-probe   # PlutoSky R2: retry locking to a 10 MHz reference connected after power-up
[ -n "$ALLOW" ] && for a in start-decoder stop-decoder restart-decoder capture-on capture-off $REF; do
  printf '<form method=post action=iri.cgi style="display:inline"><input type=hidden name=action value=%s>%s<input type=submit value="%s"></form> ' "$a" "$PW" "$a"
done
echo "<h2>Network</h2><pre>"; $CFG net 2>&1 | esc; echo "</pre>"
echo "<h2>Status</h2><pre>"
if [ -f /tmp/iri_status.txt ]; then esc < /tmp/iri_status.txt; else echo "(no decoder status yet)"; fi
echo "</pre><pre>"
$R info 2>&1 | esc
if [ -f /tmp/iri_time_synced ]; then
  echo "time: $(date -u '+%Y-%m-%d %H:%M:%S UTC'), synced ($(esc < /tmp/iri_time_synced))"
else
  echo "time: $(date -u '+%Y-%m-%d %H:%M:%S UTC'), NOT synced (feeds send nothing until it is)"
fi
echo "up $(cut -d' ' -f1 /proc/uptime) s, load $(cut -d' ' -f1-3 /proc/loadavg)"
$CFG health 2>&1 | esc
echo "</pre>"

echo "<h2>Recent ACARS</h2><pre>"
if [ -f /tmp/iri_acars.txt ]; then tail -n 20 /tmp/iri_acars.txt | esc; else echo "(none)"; fi
echo "</pre><h2>Recent IDA frames</h2><pre>"
if [ -f /tmp/iri_frames.txt ]; then tail -n 30 /tmp/iri_frames.txt | esc; else echo "(none)"; fi
echo "</pre>"

if [ -n "$ALLOW" ]; then echo "<h2>Settings</h2><form method=post action=iri.cgi><table>"; else echo "<h2>Settings</h2><table>"; fi
$CFG get | while IFS='=' read -r k v; do
  case $k in
    GAIN) h="RX gain, dB (0-73), applied at once" ;;
    TRIM) h="trim: on / off, shortens long bursts when the ring fills (restarts capture briefly)" ;;
    STATION) h="station ID for feeds" ;;
    FEED[1-4]) h="feed endpoint: tcp:feed.airframes.io:5590 or udp:HOST:5558 (acarshub). At most 4 feeds in total, FEED_JSON included. A TCP feed connects at start and retries every 10 s while down." ;;
    FEED_JSON) h="application JSON: udp:HOST:PORT" ;;
    FEED_IRA) h="ring alerts (satellite, beam, position) as JSON: udp:HOST:PORT, for your own map or analysis tools. Empty = off. Never sent to the ACARS feeds; not counted in the 4." ;;
    NTP) h="time server, name or IP[:port], e.g. pool.ntp.org (applied at once)" ;;
    NTP_EVERY) h="NTP resync period, s (60 or more)" ;;
    NET_DHCP) h="1 = get an address on the Ethernet port by DHCP (applied at once; see Network above). Turning it off from a page opened over Ethernet disconnects this page: use the USB address to turn it back on." ;;
    DECODER_AUTOSTART) h="1 = start the decoder at boot" ;;
    WEB_LAN_CHANGES) h="1 = also accept changes over Ethernet. The page is not encrypted, so the password then crosses your network in clear text: leave 0 unless you trust that network." ;;
    *) continue ;;
  esac
  if [ -n "$ALLOW" ]; then
    printf '<tr><td>%s</td><td><input type=text name="%s" value="%s"></td><td>%s</td></tr>\n' "$k" "$k" "$(echo "$v" | esc)" "$h"
  else
    printf '<tr><td>%s</td><td>%s</td><td>%s</td></tr>\n' "$k" "$(echo "$v" | esc)" "$h"
  fi
done
if [ -n "$ALLOW" ]; then
  echo "</table><p>$PW <input type=submit value=\"Save and apply\"></p></form>"
  echo "<h2>Password</h2><form method=post action=iri.cgi><input type=hidden name=action value=set-password>"
  echo "<p>current $PW new <input type=password name=new1 size=14> again <input type=password name=new2 size=14>"
  echo "<input type=submit value=\"Change password\"> (at least 6 characters; kept on the SD card, also for SSH)</p></form>"
else
  echo "</table>"
fi
echo "<p style=\"color:#666\">Frequency and sample rate are fixed by the FPGA design. Settings are saved to SD:/iri/iri.conf.</p></body></html>"
