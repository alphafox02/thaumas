# Thaumas decoder

Thaumas decodes aircraft ACARS carried over Iridium from the burst IQ records of the Thaumas FPGA image
for Pluto-class boards such as the OpenSourceSDRLab PlutoSky 7020. It reads the FPGA's DDR ring directly
on the board (`live`), or saved ring files on any Linux machine (`replay`). It recovers IDA frames,
assembles SBD messages, validates ACARS blocks (parity and checksum), joins multi-block messages, and
decodes the application layer (CPDLC, ADS-C and others) with
[libacars](https://github.com/szpajder/libacars). Results go to stdout as JSON events, to status files,
and optionally to ACARS aggregators.

The ring record format, registers and reader rules are described in `docs/FPGA_INTERFACE.md`.

## Building

You need a C11 compiler, GNU make, Python 3 (for the tests), and libacars 2. The supported libacars
is v2.2.3; the build scripts pin its source archive by SHA-256
(`8539cc9570e43b1a9257bf33c724cb9b2825c034d43e81f2cfef21bb96a52a86`, tag commit
`88402846bd0521627503e13c7c69e513f37979a0`). Download it from
<https://codeload.github.com/szpajder/libacars/tar.gz/refs/tags/v2.2.3>.

### On a PC

With a system libacars that `pkg-config` finds:

```sh
make
make check
```

Or with the pinned version in a local prefix (needs CMake; nothing is installed system-wide):

```sh
tools/build-libacars-host.sh /path/to/libacars-v2.2.3.tar.gz build/libacars-2.2.3
make ACARS_CFLAGS=-I$PWD/build/libacars-2.2.3/include/libacars-2 \
     ACARS_LIBS=$PWD/build/libacars-2.2.3/lib/libacars-2.a check
```

The prefix holds only the static library, so `PKG_CONFIG_PATH=$PWD/build/libacars-2.2.3/lib/pkgconfig make
check` (and `make sanitize`) links the same pinned version.

### For the board (static ARMv7 hard-float)

```sh
tools/build-armhf.sh --static arm-linux-gnueabihf-gcc /usr/arm-linux-gnueabihf \
    /path/to/libacars-v2.2.3.tar.gz build/pluto-static
```

This builds libacars and the decoder for Cortex-A9 and links them statically, so the binary has no
interpreter or shared-library dependencies. It runs the full test suite under `qemu-arm` (Cortex-A9),
and writes the build provenance, the ELF report and the libacars licence notices next to the binary.
The build is reproducible: the same source gives the same bytes. It needs the Debian/Ubuntu
`gcc-arm-linux-gnueabihf`, `cmake` and `qemu-user` packages.

## Running

```
thaumas-decoder replay [--capture-window] [--summary | --frames | --ida-fragments |
                       --sbd-messages | --acars] [--lo-hz HZ] [options] FILE [FILE ...]
thaumas-decoder live --exclusive [--seconds N] [--lo-hz HZ] [options]
thaumas-decoder decode-ida BITS
thaumas-decoder decode-sbd [--uplink] HEX [HEX ...]
```

Run `thaumas-decoder` without arguments for the full option list.

### Replay

`replay` reads ring files (`-` for stdin) in ring order. Use `--capture-window` for files cut from a
running ring. Outputs:

- `--acars`: validated ACARS events (one JSON object a line), with the libacars application tree under
  `application`. Multi-block messages are joined; a chain whose final block never arrives is still
  emitted, with `"integrity": "incomplete"` and an `assembly` object saying why.
- `--sbd-messages`, `--ida-fragments`, `--frames`: the lower layers, for inspection.
- `--summary`: counters only.

Counters and diagnostics go to stderr. The exit status is non-zero on malformed data, burst loss or I/O
errors.

### Live, on the board

```sh
thaumas-decoder live --exclusive --ida-search bounded --fallback-samples-per-second 0 \
    --lo-hz 1621249998 --ring-batch --decode-worker
```

- `--exclusive` confirms that no other reader owns the ring; the decoder also takes
  `/tmp/thaumas-decoder-ring.lock` and stops if the read pointer changes under it.
- `--lo-hz` must be the receiver's LO in Hz; it sets the frequency in events and feeds.
- `--ring-batch --decode-worker` reads the ring on one core and decodes on the other.
- Live starts at the live edge of the ring; `--drain-backlog` reads the existing backlog instead.
- It runs until SIGTERM (or `--seconds N`) and prints a summary on exit. Ring epoch changes (soft
  resets) are handled without exiting.

### Search

`--ida-search` chooses how frames are found in each burst: `bounded` (the live default: the FPGA's
frame-start hints, with an optional budgeted fallback), `full` (the replay default; `--ida-search full`
opts live out of `bounded`), `wide-full`, and hint-first variants for offline use. With `bounded`,
`--search-ladder N` widens the search for bursts the downlink hint search misses while the CPU has
headroom: 1 adds uplink hints, 2 adds a wider downlink hint search, 3 (replay only) adds the full wide
search. Live uses an adaptive ladder up to 2 by default.
`--hint-track` replaces level 2 with phase-tracked slicing at the hinted windows;
`--hint-track-wide` tries that first and then the wider hint search. Live level 2 does that by
default (`--hint-track-wide`); `--no-hint-track` keeps the wider hint search alone. Replay keeps the
wider hint search unless a flag is given. Live prints its search choice at start, for example
`live: ida_search=bounded search_ladder=2 hint_track=track-wide`.

### PPS time

When the FPGA's PPS input has a GPS 1 PPS and the system clock is synced, IDA fragments and ACARS
events get a receive time from the PPS edges: `"rx_time_utc":"2026-12-03T20:09:05.511474469Z"` with
`"time_quality":"pps_locked"` (within 2 s of an edge) or `"holdover"` (up to 10 s after the last good
edge). The system clock only names each edge's UTC second; the sample rate between edges is measured,
so the oscillator's offset (typically under a ppm) is corrected too.

- An edge is labelled from the sample index and the system clock read together (live: only while the
  feed's time marker exists), and must fall within 0.3 s of a whole second. Later edges are labelled
  by their edge count; a clock that disagrees restarts the PPS clock.
- Each edge interval must be 1 s within 50 ppm. A bad interval, missing pulses, a capture epoch
  change or a disagreeing clock restarts it; times are given again from the second good edge. Missing
  pulses (the FPGA counts only edges it saw) are counted as `pps_gaps` and `pps_missed_edges`, other
  bad intervals as `pps_rate_rejects`.
- Without PPS, or past the holdover limit, nothing changes: no `rx_time_utc` on fragments, and ACARS
  events keep `"rx_time_utc":null,"time_quality":"unanchored"`. Feed timestamps stay the send time.
- With PPS records, the status line ends with `| pps: locked -0.768 ppm clock -44.123 ms` (state, measured
  rate offset, system clock minus PPS), the JSON gets `"pps":{...}`, and the status page lists fragments
  and events at their PPS time. The exit summary adds `pps_edges`, `pps_labelled`, rejects and
  `pps_clock_offset_ms`.
- Replay: `--pps-anchor INDEX@UNIX_SECONDS[.FRACTION]` stands in for the clock (a sample index and the
  UTC time it was current), for example from `SAMPLE_IDX` and `date +%s.%N` read together.

### Status files

Live mode writes, once a second and atomically:

- `/tmp/iri_status.txt` and `/tmp/iri_status.json`: rates, counters, CPU, ring backlog, search level
  and feed counters;
- `/tmp/iri_frames.txt`: the last 300 IDA fragments;
- `/tmp/iri_acars.txt`: the last 100 ACARS events.

`--no-status-files` turns them off and `--status-dir DIR` moves them. Replay writes them only with
`--status-files`.

### Feeding aggregators

Up to four endpoints:

- `--feed tcp:HOST:PORT`: toolkit-format JSON, one line per validated block;
- `--feed udp:HOST:PORT`: the same, one datagram per block (for example acarshub);
- `--feed-json udp:HOST:PORT`: application JSON, one datagram per event, with the libacars tree; a
  multi-block message that never got its final block is sent too, as its joined text with `"more":true`
  and `"reassembly":"in progress"`;
- `--station ID`: the station ID sent with every message;
- `--feed-queue N`: queue size (default 1000, oldest dropped first).

Messages are fed only while the clock is valid: the marker file given by `--feed-sync-file` must
exist (live default `/tmp/iri_time_synced`, written by the board's time sync after each clock set)
and the clock must be after 2025-01-01. Messages decoded before that are discarded, never sent later
with a wrong timestamp. The feeder has its own thread and a bounded queue, so the decoder never waits
on the network. On exit, each endpoint reports `feed_sent`, `feed_dropped` (connection down, send
failure or queue overflow) and `feed_held_no_time` (discarded because the clock was not valid yet);
TCP sockets use a 30 s user timeout and keepalive to detect dead connections.

A TCP endpoint connects at start and, while it is down, retries every 10 s on a timer (never per
message); a connection the server closed while idle is replaced before the next message needs it.
Messages that arrive while it is down are dropped at once. Each outage is logged once each way, for
example `feed: tcp:HOST:PORT connect failed (name lookup failed); retrying every 10 s, ...` and
`feed: tcp:HOST:PORT connected after 40 s down (4 failed attempts, first: name lookup failed; 3 blocks
dropped meanwhile)`. After a lost connection, that line names the loss first and then the first failed
reconnect's own reason, for example `(lost: <reason>; 1 failed attempt, first: connect: Connection refused;
0 blocks dropped meanwhile)`. The exit summary adds `feed_connect_failures`.

For a public aggregator such as airframes.io, use the host, port and station ID from its feeder
documentation.

### Ring-alert feed

`--feed-ira udp:HOST:PORT` sends the headers of Iridium ring alerts (IRA) to one UDP endpoint of its
own, for local tools such as a map page or a collector script. It is off by default, needs `--lo-hz`
and the bounded search, and never sends to the ACARS feeds above. Ring alerts are read only from
bursts on the ring-alert channel (`--ira-band LOW_HZ HIGH_HZ`, default 1626200000 1626350000) that
gave no aircraft frame, and only their header: the paging section after it is never decoded.

Each message is one compact JSON object per datagram, ending in a newline, with the same outer shape
as `--feed-json` and an `ira` object where that feed has `acars`:

```json
{"iridium":{"app":{"name":"thaumas-decoder","ver":"0.1"},"station":"MYSTATION",
 "t":{"sec":1796616707,"usec":180017},"freq":1626266325,"sig_level":-24.10,
 "ira":{"sat":42,"beam":21,"position_type":"footprint","lat":-33.897,"lon":151.185,
        "xyz_km":[-4632,2548,-3552],"sb":18,"corrected_bits":0,"time_quality":"pps_locked",
        "freq_sigma_hz":1.5}}}
```

- `t`: UTC of the burst. `time_quality` says how it was found: `pps_locked` or `holdover`, PPS time
  as for ACARS events; `system_clock`, without PPS, the system clock as of the burst's own sample (a
  sample index and the system clock read together at decode, less the samples since the burst, so
  the decode's own delay drops out); `decode_time`, the system clock when the burst was decoded, if
  no such reading is available. Nothing is sent while the clock is not valid (the same rule as the
  other feeds).
- `freq`: the carrier in whole Hz, measured over the whole frame (from the unique word to the frame's
  end, up to 444 symbols), not over the unique word alone. The paging section's symbols are never
  decided: its fourth power removes the QPSK modulation and leaves a tone at four times the remaining
  offset, whose peak gives the frequency. `freq_sigma_hz` is its estimated standard deviation: the
  Cramer-Rao bound at the frame's own signal-to-noise ratio, scaled by 2.2 and with a 1.4 Hz floor,
  both measured on recorded ring alerts against each satellite's Doppler curve.
- `sig_level`: dB, on the same relative scale as `--feed-json`.
- `position_type`: `satellite` (the satellite's own position) or `footprint` (the centre of the
  beam's footprint on the ground), told apart by the radius.
- `xyz_km`: ECEF in km, 4 times the header's raw values; `lat` and `lon` are geocentric degrees. No
  altitude is given.
- `corrected_bits`: bits the BCH code corrected, over the three header codewords. A header is accepted
  with up to two corrected bits per codeword (the code's limit; a parity bit per codeword rejects a
  third error).

A header that needed corrections is held, and the valid header nearest to it in time decides: one
within 10 s with the same satellite and position type, and the same beam for a footprint. If that
header's position is within 2·|Δt| + 3 units of 4 km, the held one is sent late, with its own `t`;
if it is farther, or there is none, the held one is dropped. A header that needed more corrected bits
than the held one can confirm it but never contradicts it: if it disagrees, it is passed over. (Equally
near headers that disagree: the confirming one wins.) A wrong position can fall within the tolerance of a distant header but not
of a near one, so the nearest one decides. Headers with no corrections are sent at once. `--feed-ira-interval SECONDS` (default 0, everything) sends at
most one message per satellite (or per satellite and beam, for footprints) per interval.

Sends are non-blocking from the decode thread, with no queue and no retries: a failed send is dropped
and counted. The exit summary prints `ira_feed_sent`, `ira_feed_held`, `ira_feed_confirmed`,
`ira_feed_unconfirmed_dropped`, `ira_feed_thinned`, `ira_feed_send_errors`, `ira_feed_no_time`,
`ira_feed_decode_time` (valid headers timed at decode, `time_quality` `decode_time`) and
`ira_feed_contradicted` (held headers dropped because the nearest header disagreed), and the status
files show the same counters under `"ira"`.

### Running unattended

`tools/iri-decoder-supervise.sh` (busybox `sh`) restarts the decoder when it exits, with backoff for
repeated quick failures, and keeps its logs bounded in RAM:

```sh
nohup sh iri-decoder-supervise.sh /path/to/thaumas-decoder live --exclusive ... \
    > /dev/null 2>&1 < /dev/null &
```

- stderr and supervisor notes go to `/tmp/iri_decoder.log` (`IRI_LOG`); stdout events are discarded
  unless `IRI_EVENTS` names a file; files are rotated past `IRI_LOG_MAX` bytes (1 MiB).
- While `/tmp/iri_decoder.stop` (`IRI_STOP`) exists, the decoder is not restarted: create it, stop the
  decoder with SIGTERM, use the ring by hand, then remove the file.
- SIGTERM to the supervisor stops both cleanly.

## Tests

`make check` runs the C mock-ring tests and the Python suite against the built decoder. Most end-to-end
tests generate their input with `tools/synth_ring.py`, which builds synthetic ring files from ACARS
text (RRC-shaped DQPSK IQ with IDA framing). The fixtures are synthetic or published examples; see
`fixtures/README.md`. `tools/sbd-acars-check.py` checks that every valid ACARS-shaped SBD message in a
ring comes out as ACARS. `tools/ring-cut.c` cuts a ring file down to chosen bursts.

Changes must also pass `make sanitize` (the same tests under AddressSanitizer and UndefinedBehaviorSanitizer,
leaks included) and `make lint`: clang-format (`.clang-format`), gcc `-fanalyzer` with `-Wshadow -Wformat=2
-Werror`, clang-tidy (`.clang-tidy`), shellcheck and ruff (`ruff.toml`). The lint tools install with
`pip install clang-format clang-tidy shellcheck-py ruff`; `make lint CLANG_FORMAT=... CLANG_TIDY=...
SHELLCHECK=... RUFF=...` points at them if they are not on `PATH`.

## Licence

Copyright (C) 2026 CEMAXECUTER LLC and the Thaumas contributors.

This program is free software: you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation, either version 3 of the License, or
(at your option) any later version. See `LICENSE`.

libacars is MIT-licensed and includes code under its own notices; see `THIRD_PARTY_NOTICES.md`.
