#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Run the Thaumas decoder unattended on the Pluto: restart it when it exits, keep the logs bounded
# (/tmp is RAM), and stand aside while a stop file exists so the ring can be used by hand.
#
# Usage: iri-decoder-supervise.sh DECODER ARGS...      (busybox sh; run it under nohup at boot)
# Environment (all optional):
#   IRI_LOG       decoder stderr plus supervisor notes   (default /tmp/iri_decoder.log)
#   IRI_EVENTS    decoder stdout, one JSON event a line  (default /dev/null: the status files and feeds
#                 already carry the events; set a path to keep them)
#   IRI_LOG_MAX   size in bytes at which a file is copied to FILE.1 and truncated (default 1048576)
#   IRI_STOP      while this file exists, do not start the decoder (default /tmp/iri_decoder.stop)
#
# To use the board by hand: touch /tmp/iri_decoder.stop, then kill the decoder (SIGTERM ends it cleanly
# with its summary in the log). Remove the stop file to let the supervisor start it again.
# SIGTERM to the supervisor stops the decoder and the supervisor.

LOG=${IRI_LOG:-/tmp/iri_decoder.log}
EVENTS=${IRI_EVENTS:-/dev/null}
MAX=${IRI_LOG_MAX:-1048576}
STOP=${IRI_STOP:-/tmp/iri_decoder.stop}
child=
rotator=
sleeper=

note() { echo "supervise: $(date -u +%Y-%m-%dT%H:%M:%SZ) $*" >> "$LOG"; }

# Copy-and-truncate: the decoder keeps its O_APPEND descriptor, so it continues at the new end.
rotate() {
    [ "$1" = /dev/null ] && return 0
    [ -f "$1" ] || return 0
    size=$(wc -c < "$1")
    if [ "$size" -gt "$MAX" ]; then
        cp "$1" "$1.1" && : > "$1"
    fi
}

# sleep in the background and wait for it, so a SIGTERM is handled at once
pause() { sleep "$1" & sleeper=$!; wait "$sleeper"; sleeper=; }

finish() {
    [ -n "$rotator" ] && kill "$rotator" 2>/dev/null
    [ -n "$sleeper" ] && kill "$sleeper" 2>/dev/null
    if [ -n "$child" ] && kill -0 "$child" 2>/dev/null; then
        kill -TERM "$child" 2>/dev/null
        # wait returns early if another signal arrives, so poll until the decoder is gone
        while kill -0 "$child" 2>/dev/null; do sleep 1; done
        note "decoder stopped with the supervisor"
    fi
    exit 0
}
trap finish TERM INT

[ $# -ge 1 ] || { echo "usage: $0 DECODER ARGS..." >&2; exit 2; }

# Rotation runs on its own so the main loop can wait on the decoder and see an exit at once.
( trap - TERM INT; while :; do rotate "$LOG"; rotate "$EVENTS"; sleep 10; done ) &
rotator=$!

backoff=5
while :; do
    if [ -e "$STOP" ]; then
        note "stop file $STOP present: waiting"
        while [ -e "$STOP" ]; do pause 5; done
        note "stop file removed"
    fi
    note "start $*"
    started=$(date +%s)
    "$@" >> "$EVENTS" 2>> "$LOG" &
    child=$!
    wait "$child"
    rc=$?
    child=
    ran=$(( $(date +%s) - started ))
    # A decoder that ran for a while restarts quickly; one that keeps failing at once backs off to 5 min.
    if [ "$ran" -ge 60 ]; then backoff=5; elif [ "$backoff" -lt 300 ]; then backoff=$((backoff * 2)); fi
    [ "$backoff" -gt 300 ] && backoff=300
    note "decoder exited rc=$rc after ${ran}s; restarting in ${backoff}s"
    pause "$backoff"
done
