# Feeding aggregators

The decoder can send every validated ACARS message to up to four destinations: `FEED1` to `FEED4` and
`FEED_JSON` together hold at most four. Set them in the web page (**Settings**) over the USB connection,
enter the root password and press **Save and apply**: the decoder restarts with the new settings. Over
SSH, `/media/iri/iri/iri_cfg.sh set STATION=... FEED1=...` does the same. (Edited by hand in
`iri/iri.conf` on the card, they apply at the next boot.)

Feeds only send once the clock is set (see [GETTING_STARTED.md](GETTING_STARTED.md), step 8); messages
decoded before that are not sent later.

## airframes.io

1. Sign up for an account at airframes.io and register your station there. Note its **station ID**.
2. Set:
   - `STATION` = your station ID, exactly as registered (letters, digits, `-` and `_`, up to 32);
   - `FEED1` = `tcp:feed.airframes.io:5590`.
3. Press **Save and apply**. The feed connects when the first message is ready to send, so until then
   **Network** shows `connected:false`. After that it shows `connected:true`, and `sent` grows as
   messages arrive.

## acarshub (your own server)

Set a feed to `udp:<acarshub host>:5558` (its Iridium input), with a `STATION` of your choice.

## Your own programs

- `tcp:HOST:PORT` or `udp:HOST:PORT`: one JSON line per validated ACARS block, in the same format as
  iridium-toolkit, so tools that read that format work unchanged.
- `FEED_JSON` = `udp:HOST:PORT`: one JSON datagram per message with the full decoded application
  content (CPDLC, ADS-C and others, from libacars).

The first format is the iridium-toolkit one: `app`, `source` (`transport`, `protocol`, `station_id`),
`acars` (`timestamp`, `errors`, `link_direction`, `block_end`, `mode`, `tail`, `label`, `block_id`,
`ack`, `flight`, `message_number`, `text`), `freq`, `level` and `header`. The application format holds
an `iridium` object with the station, time, frequency, signal level and the decoded `acars` content.

## Checking a feed

**Network** lists each feed: `kind`, `target`, `connected` (TCP only; false until the first message is
sent), `sent`, `dropped` (messages lost: the connection was down, a send failed or the queue
overflowed), `held_no_time` (messages discarded because the clock was not set yet; they are never sent
later), `reconnects` and `errors`. A TCP feed reconnects by itself, at most every 10 s, when the next
message is ready; messages decoded while it is down are lost.
