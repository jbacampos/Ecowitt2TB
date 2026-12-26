# Lightning sensor integration (GW3000)

The lightning sensor exposed by the GW3000 in `/get_livedata_info` is
integrated as an **independent module** (`include/lightning.h`, wired in
`src/main.cpp`). It does not join the 22-field weather vector, does not
modify `include/telemetry_record.h` or the binary weather queue format, and
does not alter `last_alive` / `sensor_faults` behavior.

## Source object

```json
"lightning": [{
  "distance": "1 km",
  "date": "2026-12-26T12:37:08",
  "timestamp": "12/26/2026 12:37:08",
  "count": "16",
  "battery": "5"
}]
```

| Field | Meaning | Firmware handling |
|---|---|---|
| `distance` | Estimated distance of the last strike | Parsed with the existing strict numeric parser (`"1 km"` → `1.0`); must be finite and `>= 0` |
| `date` | ISO datetime of the last strike | Validated syntactically (`YYYY-MM-DDTHH:MM:SS`, plausible ranges) and **preserved verbatim**; string identity is the event key |
| `timestamp` | Alternate text rendering of `date` | **Ignored** — no information beyond `date` |
| `count` | Daily strike count | Parsed as a non-negative integer; published as reported (see limits below) |
| `battery` | Battery indicator | Parsed as a non-negative number and published **as reported**; the unit/scale (levels 0–5 vs. percent vs. voltage) is **not confirmed** by the gateway payload — do not interpret it further without field evidence |

A missing/absent object, an empty array, a non-object element, or a field
that fails to parse yields an *absent* field — never zero. An observation
with no valid field at all is treated as "no data": nothing is published,
the last known state is not wiped, and the weather collection is unaffected.

## ThingsBoard telemetry

Current state (incremental — only changed fields are published; stable
values are never re-published):

| Key | Type | Notes |
|---|---|---|
| `lightning_distance_km` | number | From `distance` |
| `lightning_last_strike` | string | From `date`, verbatim (no timezone — see below) |
| `lightning_count_today` | number | From `count` |
| `lightning_battery` | number | From `battery`, as reported |

The first valid reading after boot (with no usable persisted snapshot
baseline) publishes all available fields as an initial photograph.
Subsequent collections publish only the fields that changed relative to the
last state known to have been **accepted by `mqtt.publish()`**. The daily
count reset (`16 → 0` at midnight) is an ordinary change and is published.
An absent/invalid field in a later reading is omitted from the payload —
it is never emitted as `0` or `null` (unlike the weather vector's NaN
rule): a temporarily missing lightning object must not erase the known
state on ThingsBoard.

## Events

A new occurrence is recognized **only** when `lightning.date` changes to a
newer value than the newest already-claimed date. Each new occurrence
produces exactly one event record containing:

- the strike datetime (`date`, verbatim),
- the estimated distance at detection time,
- the daily count observed at detection time,
- the ESP8266 detection time (epoch ms, when NTP/gateway time is known).

Changes in distance, battery or count alone never create events. If the
count jumps by several units between two polls, **one** event is created
(for the newest observed date). The intermediate strikes' times and
distances are not exposed by the GW3000 and are never invented.

## Date and time — limitation (no timezone)

The GW3000 `date` has no timezone suffix. A live probe during development
showed the gateway reporting `2026-12-26T12:37:08` while the local clock
was `16:35 -03:00`; that value is the *last strike* time, not the current
time, so it proves nothing about the gateway's zone. **No assumption is
made**: the string is stored and published verbatim, never converted to
epoch, and no UTC/UTC-3 offset is applied. Consequently:

- `lightning_last_strike` is a string without zone — consumers must not
  treat it as UTC.
- Payload `ts` values always come from the ESP8266 collection/detection
  time (`collectedAt`), never from the strike date.
- The strike date is never replaced by the ESP8266 collection time: it
  travels, unchanged, in `lightning_last_strike` and in the event record.

To lift this limitation, confirm the GW3000 timezone setting (gateway app
or a controlled strike followed by an immediate poll) and then add an
explicit, documented conversion — do not guess it silently.

## Persistence: `/lightning-events.log`

Independent append-only LittleFS log (max 129 records × 72 B ≈ 9.3 KB):

```
[snapshot][event][event]…[event]
```

Two fixed-size record types share one 72-byte little-endian layout:

| Off | Size | Field |
|---|---|---|
| 0 | 2 | magic `0x4C4E` ("NL") |
| 2 | 1 | version = 1 |
| 3 | 1 | type: 1 = snapshot, 2 = event |
| 4 | 1 | flags: bit0 hasDistance, bit1 hasDate, bit2 hasCount, bit3 hasBattery (events never set bit3) |
| 5 | 2 | record size = 72 |
| 7 | 20 | `date` (NUL-terminated ASCII): event strike datetime / snapshot last known `lightning_last_strike` |
| 27 | 8 | ESP8266 timestamp, epoch ms (event detection time / snapshot commit time; 0 = unknown) |
| 35 | 4 | distanceKm, IEEE-754 float32 (NaN when absent) |
| 39 | 4 | count, uint32 (meaningless when bit2 clear) |
| 43 | 4 | battery, IEEE-754 float32 (snapshots only; NaN in events) |
| 47 | 20 | `lastClaimedDate` (snapshots only; empty in events) |
| 67 | 1 | reserved, must be 0 |
| 68 | 4 | CRC32 (IEEE) over bytes 0..67 |

Integrity: every record is CRC-protected and field-validated on decode
(magic, version, size, reserved byte, flag sanity, date syntax, numeric
ranges). Recovery after reboot keeps the **longest valid prefix**:

- A later snapshot supersedes earlier ones (that is what makes an ACK
  rewrite a valid log).
- A torn tail (power loss mid-append) is truncated away.
- A corrupt record stops the scan; it and everything after it are cut.
  (Flash corruption mid-file is unrecoverable by construction — the CRC
  detects it, and truncation keeps the store usable rather than wedging.)
- A file with no valid snapshot is cleared and restarted empty; if the
  repair itself fails, the module stays disabled for that boot and the
  file is preserved untouched.

Semantics:

- The **snapshot** record is the durable current state *and* the newest
  claimed strike date (`lastClaimedDate`). It is appended whenever a claim
  is made and whenever published state changes are committed.
- **Pending events** are appended durably *before* any publication attempt
  (claim order: event record, then snapshot advancing `lastClaimedDate`).
  They survive MQTT outages and reboots and replay in detection order
  (chronological by construction).
- An event is removed **only** via `ackPending()` — invoked exclusively
  after `mqtt.publish()` accepted its payload — which rewrites the log
  without it (write `/lightning-events.tmp`, verify, atomic rename). The
  rewrite carries the freshest snapshot, so an acknowledged strike can
  never be re-registered after a reboot.
- Replay (historical events) and current-state publication are separate
  flows: replay never presents an old event as current state, and the
  newest strike — already published as current state — is acknowledged
  without a duplicate historical echo ("flash guard" in
  `publishPendingLightning()`). Accepted limitation: if the ACK rewrite
  fails right after a successful publish, one duplicate event payload may
  be replayed after reboot (at-least-once at the storage layer, exactly
  one removal rule: only after publish acceptance).

Current state and event history are therefore kept separate: the snapshot
answers "what is the sensor reporting now", the pending tail answers
"which strikes still need to reach ThingsBoard".

## Tests

`test/lightning_native.cpp` (host, in-memory fake storage) covers: first
reading (initial photograph), unchanged reading, isolated distance/battery/
count/last-strike changes, daily count reset, several strikes between
polls, missing/invalid object, reboot with pending events, replay after
MQTT recovery, no duplicate registration (including after ACK + reboot),
and incomplete/corrupt log recovery. See `test/README`.
