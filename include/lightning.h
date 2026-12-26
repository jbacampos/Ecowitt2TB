#pragma once

// Independent lightning-sensor module for the GW3000 `lightning` object:
//
//   "lightning": [{"distance": "1 km", "date": "2026-12-26T12:37:08",
//                  "timestamp": "12/26/2026 12:37:08",
//                  "count": "16", "battery": "5"}]
//
// This header deliberately has no dependency on Arduino, MQTT or LittleFS:
// src/main.cpp wires it to concrete types (JSON extraction, ThingsBoard
// publishing, LittleFS storage), while test/lightning_native.cpp exercises it
// on the host against an in-memory fake storage.
//
// ThingsBoard telemetry fields (published incrementally, never queued into
// the 22-field weather vector):
//   lightning_distance_km   number  estimated distance of the last strike
//   lightning_last_strike   string  GW3000 ISO date, preserved verbatim
//   lightning_count_today   number  daily strike count as reported
//   lightning_battery       number  raw numeric battery indicator as reported
//
// The GW3000 ISO date carries NO timezone. It is never converted to epoch
// here: the original string is preserved verbatim for identity comparison
// and publication, because neither UTC nor UTC-3 can be confirmed for it.
// (See LIGHTNING.md, "Date and time".) Event/current-state payloads use the
// ESP8266 collection/detection time as ThingsBoard `ts`, never a value
// derived from the strike-date string.

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "telemetry_diff.h"

namespace lightning {

// "2026-12-26T12:37:08" (19 chars) + NUL.
static const size_t MAX_DATE_LEN = 20;

// Fixed-size on-disk record (see LIGHTNING.md for the byte layout).
static const size_t RECORD_SIZE = 72;
static const uint16_t RECORD_MAGIC = 0x4C4E; // "NL"
static const uint8_t RECORD_VERSION = 1;
static const uint8_t RECORD_TYPE_SNAPSHOT = 1;
static const uint8_t RECORD_TYPE_EVENT = 2;

// Pending-event capacity. Events are rare (one appended record per newly
// observed strike date); 32 pending records bound the log file to ~2.3 KB
// and exist only while MQTT is unavailable or unpublished. The pending
// array and the scratch buffer below are permanent DRAM: keep this small
// enough to leave a large contiguous heap block for the BearSSL handshake
// (default buffers alone need a ~16 KB contiguous block; see setup()).
//
// WARNING (ESP8266): MAX_FILE_BYTES is 2376 B, but even that must never be
// a stack array -- the continuation stack that runs setup()/loop() is only
// 4 KB, and larger stack frames silently overflow into adjacent memory
// (observed in the field: Wi-Fi never connected after load()). The single
// scratch buffer lives in BSS as an EventStore member (see scratch_).
static const size_t MAX_PENDING_EVENTS = 32;
static const size_t MAX_FILE_BYTES = (MAX_PENDING_EVENTS + 1) * RECORD_SIZE;

static const char *const LOG_PATH = "/lightning-events.log";
static const char *const TMP_PATH = "/lightning-events.tmp";

// Bits of the incremental ThingsBoard field mask.
static const uint32_t FIELD_DISTANCE = 1UL << 0;
static const uint32_t FIELD_LAST_STRIKE = 1UL << 1;
static const uint32_t FIELD_COUNT = 1UL << 2;
static const uint32_t FIELD_BATTERY = 1UL << 3;

// ---- CRC32 and little-endian helpers (self-contained on purpose) ----------
// Same CRC-32 (IEEE) polynomial as telemetry_record.h so that all on-disk
// formats in this project share one checksum algorithm, but duplicated here
// to keep this module independent from the weather queue format.

inline uint32_t crc32(const uint8_t *data, size_t length) {
    uint32_t crc = 0xFFFFFFFFUL;
    for (size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
    }
    return ~crc;
}

inline void put16(uint8_t *out, uint16_t value) {
    out[0] = static_cast<uint8_t>(value);
    out[1] = static_cast<uint8_t>(value >> 8);
}

inline void put32(uint8_t *out, uint32_t value) {
    for (uint8_t i = 0; i < 4; ++i)
        out[i] = static_cast<uint8_t>(value >> (8 * i));
}

inline void put64(uint8_t *out, uint64_t value) {
    for (uint8_t i = 0; i < 8; ++i)
        out[i] = static_cast<uint8_t>(value >> (8 * i));
}

inline uint16_t get16(const uint8_t *in) {
    return static_cast<uint16_t>(in[0]) | (static_cast<uint16_t>(in[1]) << 8);
}

inline uint32_t get32(const uint8_t *in) {
    uint32_t value = 0;
    for (uint8_t i = 0; i < 4; ++i)
        value |= static_cast<uint32_t>(in[i]) << (8 * i);
    return value;
}

inline uint64_t get64(const uint8_t *in) {
    uint64_t value = 0;
    for (uint8_t i = 0; i < 8; ++i)
        value |= static_cast<uint64_t>(in[i]) << (8 * i);
    return value;
}

inline void putFloat(uint8_t *out, float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof(bits));
    put32(out, bits);
}

inline float getFloat(const uint8_t *in) {
    const uint32_t bits = get32(in);
    float value;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

// ---- Observation (one live reading of the GW3000 `lightning` object) ------

struct Observation {
    bool present;      // object existed and yielded at least one valid field
    bool hasDistance;  // distance parsed to a finite number >= 0
    float distanceKm;  // estimated distance of the last strike, in km

    bool hasDate;      // date is a syntactically valid ISO local datetime
    char date[MAX_DATE_LEN]; // "YYYY-MM-DDTHH:MM:SS", preserved verbatim

    bool hasCount;     // count parsed to a finite integer >= 0
    uint32_t count;    // daily count as reported by the GW3000

    bool hasBattery;   // battery parsed to a finite number >= 0
    float battery;     // raw numeric indicator as reported (unit unconfirmed)

    Observation()
        : present(false), hasDistance(false), distanceKm(NAN), hasDate(false),
          date(), hasCount(false), count(0), hasBattery(false), battery(NAN) {}
};

// Validates the GW3000 ISO date syntactically: exactly "YYYY-MM-DDTHH:MM:SS"
// with plausible ranges (year 2000..2099, month 1..12, day 1..31, hour 0..23,
// minute/second 0..59). No timezone exists in the string, so nothing is
// interpreted or converted: a valid string is kept byte-for-byte, and only
// string identity is used for event detection. Month/day cross-validation
// (e.g. Feb 30) is intentionally not done -- identity, not calendar math,
// is what the module needs.
inline bool isValidIsoDate(const char *text) {
    if (text == 0 || strlen(text) != 19)
        return false;
    const uint8_t digitPos[14] = { 0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18 };
    for (size_t i = 0; i < 14; ++i) {
        const char c = text[digitPos[i]];
        if (c < '0' || c > '9')
            return false;
    }
    if (text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
        text[16] != ':')
        return false;
    const int year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 +
                     (text[2] - '0') * 10 + (text[3] - '0');
    const int month = (text[5] - '0') * 10 + (text[6] - '0');
    const int day = (text[8] - '0') * 10 + (text[9] - '0');
    const int hour = (text[11] - '0') * 10 + (text[12] - '0');
    const int minute = (text[14] - '0') * 10 + (text[15] - '0');
    const int second = (text[17] - '0') * 10 + (text[18] - '0');
    return year >= 2000 && year <= 2099 && month >= 1 && month <= 12 &&
           day >= 1 && day <= 31 && hour <= 23 && minute <= 59 && second <= 59;
}

inline bool isValidCount(float value) {
    return telemetry_diff::isValidField(value) && value >= 0.0f &&
           value <= 4294967295.0f && value == static_cast<float>(static_cast<uint32_t>(value));
}

// Builds an Observation from the raw GW3000 fields. `distanceText`,
// `countText` and `batteryText` are parsed with telemetry_diff::parseNumeric
// (so "1 km" -> 1.0); each invalid field is simply absent from the result.
// `present` is true only when at least one field is valid -- an absent or
// fully invalid object is "no data", never zero. The alternate `timestamp`
// text field is not used at all.
inline Observation makeObservation(const char *distanceText, const char *dateText,
                                   const char *countText, const char *batteryText,
                                   float distanceValue, float countValue,
                                   float batteryValue) {
    Observation obs;

    if (distanceText != 0) {
        const float parsed = telemetry_diff::parseNumeric(distanceText);
        if (telemetry_diff::isValidField(parsed) && parsed >= 0.0f) {
            obs.hasDistance = true;
            obs.distanceKm = parsed;
        }
    } else if (telemetry_diff::isValidField(distanceValue) && distanceValue >= 0.0f) {
        obs.hasDistance = true;
        obs.distanceKm = distanceValue;
    }

    if (dateText != 0 && isValidIsoDate(dateText)) {
        obs.hasDate = true;
        strncpy(obs.date, dateText, MAX_DATE_LEN - 1);
        obs.date[MAX_DATE_LEN - 1] = '\0';
    }

    if (countText != 0) {
        const float parsed = telemetry_diff::parseNumeric(countText);
        if (isValidCount(parsed)) {
            obs.hasCount = true;
            obs.count = static_cast<uint32_t>(parsed);
        }
    } else if (isValidCount(countValue)) {
        obs.hasCount = true;
        obs.count = static_cast<uint32_t>(countValue);
    }

    if (batteryText != 0) {
        const float parsed = telemetry_diff::parseNumeric(batteryText);
        if (telemetry_diff::isValidField(parsed) && parsed >= 0.0f) {
            obs.hasBattery = true;
            obs.battery = parsed;
        }
    } else if (telemetry_diff::isValidField(batteryValue) && batteryValue >= 0.0f) {
        obs.hasBattery = true;
        obs.battery = batteryValue;
    }

    obs.present = obs.hasDistance || obs.hasDate || obs.hasCount || obs.hasBattery;
    return obs;
}

// ---- Record encode/decode (72 bytes, shared layout) -----------------------
//
//   off  size  field
//     0     2  magic 0x4C4E ("NL"), little-endian
//     2     1  version (= 1)
//     3     1  type: 1 = snapshot, 2 = event
//     4     1  flags: bit0 hasDistance, bit1 hasDate, bit2 hasCount,
//                    bit3 hasBattery (events never set bit3)
//     5     2  record size (= 72), little-endian
//     7    20  date, NUL-terminated ASCII (19 chars + NUL maximum). For an
//                event: the strike ISO datetime verbatim. For a snapshot:
//                the last known `lightning_last_strike` value.
//    27     8  timestampMs (uint64, epoch milliseconds): event detection
//                time / snapshot commit time; 0 = unknown (NTP not synced)
//    35     4  distanceKm (IEEE-754 float32; NaN when absent)
//    39     4  count (uint32; snapshot: last known count; event: daily count
//                observed at detection; meaningless when bit2 clear)
//    43     4  battery (IEEE-754 float32; NaN when absent / always in events)
//    47    20  lastClaimedDate (snapshots only: newest strike date already
//                claimed -- event appended or published; empty in events
//                and before the first strike is observed)
//    67     1  reserved, must be zero
//    68     4  CRC32 (IEEE) over bytes 0..67
//
// The strike date itself is stored ONLY as the verbatim string: it has no
// timezone, so no epoch value may be derived from it (see LIGHTNING.md).

struct EventRecord {
    char date[MAX_DATE_LEN]; // strike ISO datetime, verbatim (no timezone)
    float distanceKm;        // estimated distance of this strike
    uint32_t count;          // daily count observed at detection time
    uint64_t detectedAtMs;   // ESP8266 detection time (epoch ms, 0 if unknown*)
    bool hasDistance;
    bool hasCount;

    EventRecord() : date(), distanceKm(NAN), count(0), detectedAtMs(0),
                    hasDistance(false), hasCount(false) {}
};

struct SnapshotRecord {
    bool hasDistance;
    float distanceKm;
    bool hasDate;
    char date[MAX_DATE_LEN];
    bool hasCount;
    uint32_t count;
    bool hasBattery;
    float battery;
    // Date of the newest occurrence already claimed (event appended or
    // published). Survives event ACKs and reboots; this is what prevents
    // re-registering the same strike after a restart once the log holds no
    // pending event for it any more.
    char lastClaimedDate[MAX_DATE_LEN];
    uint64_t updatedAtMs; // ESP8266 commit time (epoch ms, 0 if unknown)

    SnapshotRecord()
        : hasDistance(false), distanceKm(NAN), hasDate(false), date(),
          hasCount(false), count(0), hasBattery(false), battery(NAN),
          lastClaimedDate(), updatedAtMs(0) {}
};

inline void encodeRecord(uint8_t out[RECORD_SIZE], uint8_t type, uint8_t flags,
                         const char *date, const char *lastClaimedDate,
                         uint64_t timestampMs, float distanceKm, uint32_t count,
                         float battery) {
    memset(out, 0, RECORD_SIZE);
    put16(out, RECORD_MAGIC);
    out[2] = RECORD_VERSION;
    out[3] = type;
    out[4] = flags;
    put16(out + 5, static_cast<uint16_t>(RECORD_SIZE));
    if (date != 0)
        strncpy(reinterpret_cast<char *>(out + 7), date, MAX_DATE_LEN - 1);
    put64(out + 27, timestampMs);
    putFloat(out + 35, distanceKm);
    put32(out + 39, count);
    putFloat(out + 43, battery);
    if (lastClaimedDate != 0)
        strncpy(reinterpret_cast<char *>(out + 47), lastClaimedDate, MAX_DATE_LEN - 1);
    out[67] = 0;
    put32(out + 68, crc32(out, 68));
}

inline void encodeEvent(uint8_t out[RECORD_SIZE], const EventRecord &event) {
    uint8_t flags = 0;
    if (event.hasDistance)
        flags |= 1;
    if (event.date[0] != '\0')
        flags |= 2;
    if (event.hasCount)
        flags |= 4;
    encodeRecord(out, RECORD_TYPE_EVENT, flags, event.date, 0, event.detectedAtMs,
                 event.hasDistance ? event.distanceKm : NAN,
                 event.hasCount ? event.count : 0, NAN);
}

inline void encodeSnapshot(uint8_t out[RECORD_SIZE], const SnapshotRecord &snap) {
    uint8_t flags = 0;
    if (snap.hasDistance)
        flags |= 1;
    if (snap.hasDate)
        flags |= 2;
    if (snap.hasCount)
        flags |= 4;
    if (snap.hasBattery)
        flags |= 8;
    encodeRecord(out, RECORD_TYPE_SNAPSHOT, flags, snap.hasDate ? snap.date : 0,
                 snap.lastClaimedDate[0] != '\0' ? snap.lastClaimedDate : 0,
                 snap.updatedAtMs, snap.hasDistance ? snap.distanceKm : NAN,
                 snap.hasCount ? snap.count : 0,
                 snap.hasBattery ? snap.battery : NAN);
}

// Decodes and validates one record (magic, version, size, CRC, field sanity).
// On false the outputs are left untouched.
inline bool decodeRecord(const uint8_t in[RECORD_SIZE], uint8_t &type,
                         EventRecord &event, SnapshotRecord &snap) {
    if (get16(in) != RECORD_MAGIC || in[2] != RECORD_VERSION ||
        get16(in + 5) != RECORD_SIZE || get32(in + 68) != crc32(in, 68))
        return false;
    const uint8_t recordType = in[3];
    const uint8_t flags = in[4];
    if (recordType != RECORD_TYPE_SNAPSHOT && recordType != RECORD_TYPE_EVENT)
        return false;
    if (flags & 0xF0)
        return false;
    if (in[67] != 0)
        return false;

    char date[MAX_DATE_LEN] = {};
    memcpy(date, in + 7, MAX_DATE_LEN);
    date[MAX_DATE_LEN - 1] = '\0';
    if (date[0] != '\0' && !isValidIsoDate(date))
        return false;
    const float distanceKm = getFloat(in + 35);
    const uint32_t count = get32(in + 39);
    const float battery = getFloat(in + 43);
    const uint64_t timestampMs = get64(in + 27);

    if ((flags & 1) && !(telemetry_diff::isValidField(distanceKm) && distanceKm >= 0.0f))
        return false;
    if ((flags & 4) && !isValidCount(static_cast<float>(count)))
        return false;
    if (recordType == RECORD_TYPE_EVENT) {
        if (flags & 8) // events never carry battery state
            return false;
        if (!isnan(battery)) // events always store NaN here (CRC catches flips anyway)
            return false;
        if (!(flags & 2)) // an event is, by definition, a strike date
            return false;
    } else {
        if ((flags & 8) && !(telemetry_diff::isValidField(battery) && battery >= 0.0f))
            return false;
        if ((flags & 2) && date[0] == '\0')
            return false;
        char claimed[MAX_DATE_LEN] = {};
        memcpy(claimed, in + 47, MAX_DATE_LEN);
        claimed[MAX_DATE_LEN - 1] = '\0';
        if (claimed[0] != '\0' && !isValidIsoDate(claimed))
            return false;
    }

    type = recordType;
    if (recordType == RECORD_TYPE_EVENT) {
        event = EventRecord();
        strncpy(event.date, date, MAX_DATE_LEN - 1);
        event.hasDistance = (flags & 1) != 0;
        event.distanceKm = event.hasDistance ? distanceKm : NAN;
        event.hasCount = (flags & 4) != 0;
        event.count = event.hasCount ? count : 0;
        event.detectedAtMs = timestampMs;
    } else {
        snap = SnapshotRecord();
        snap.hasDistance = (flags & 1) != 0;
        snap.distanceKm = snap.hasDistance ? distanceKm : NAN;
        snap.hasDate = (flags & 2) != 0;
        if (snap.hasDate)
            strncpy(snap.date, date, MAX_DATE_LEN - 1);
        snap.hasCount = (flags & 4) != 0;
        snap.count = snap.hasCount ? count : 0;
        snap.hasBattery = (flags & 8) != 0;
        snap.battery = snap.hasBattery ? battery : NAN;
        memcpy(snap.lastClaimedDate, in + 47, MAX_DATE_LEN);
        snap.lastClaimedDate[MAX_DATE_LEN - 1] = '\0';
        snap.updatedAtMs = timestampMs;
    }
    return true;
}

// ---- Incremental diff of the four current-state fields --------------------

// Bits of the fields that must appear in the next ThingsBoard payload:
//   * no baseline yet     -> every present field is included (initial photo)
//   * present and changed -> included
//   * present and equal   -> omitted
//   * absent in the reading -> omitted (never published as zero/null):
//     a temporarily missing lightning object must not wipe the last known
//     state on ThingsBoard, unlike the weather vector's NaN -> null rule.
// An invalid reading is never a "change": the caller must not advance the
// reference with it. `current` is expected to have `present == true`.
inline uint32_t changedFieldMask(const Observation &current, const SnapshotRecord &reference,
                                 bool haveBaseline) {
    uint32_t mask = 0;
    if (!haveBaseline) {
        if (current.hasDistance)
            mask |= FIELD_DISTANCE;
        if (current.hasDate)
            mask |= FIELD_LAST_STRIKE;
        if (current.hasCount)
            mask |= FIELD_COUNT;
        if (current.hasBattery)
            mask |= FIELD_BATTERY;
        return mask;
    }
    if (current.hasDistance && (!reference.hasDistance || current.distanceKm != reference.distanceKm))
        mask |= FIELD_DISTANCE;
    if (current.hasDate && (!reference.hasDate || strcmp(current.date, reference.date) != 0))
        mask |= FIELD_LAST_STRIKE;
    if (current.hasCount && (!reference.hasCount || current.count != reference.count))
        mask |= FIELD_COUNT;
    if (current.hasBattery && (!reference.hasBattery || current.battery != reference.battery))
        mask |= FIELD_BATTERY;
    return mask;
}

// Merges a valid observation into the reference snapshot. Fields absent from
// the observation keep their previous value (absence is not zero). The
// observation's date, when newer than the current claim marker, advances
// lastClaimedDate: the caller commits the merged snapshot only after the
// state (or the durable event) was accepted, which is exactly what
// "claimed" means. Returns true when anything changed.
inline bool mergeIntoSnapshot(const Observation &obs, SnapshotRecord &snap) {
    bool changed = false;
    if (obs.hasDate && (snap.lastClaimedDate[0] == '\0' ||
                        strcmp(obs.date, snap.lastClaimedDate) > 0)) {
        strncpy(snap.lastClaimedDate, obs.date, MAX_DATE_LEN - 1);
        snap.lastClaimedDate[MAX_DATE_LEN - 1] = '\0';
        changed = true;
    }
    if (obs.hasDistance && (!snap.hasDistance || obs.distanceKm != snap.distanceKm)) {
        snap.hasDistance = true;
        snap.distanceKm = obs.distanceKm;
        changed = true;
    }
    if (obs.hasDate && (!snap.hasDate || strcmp(obs.date, snap.date) != 0)) {
        snap.hasDate = true;
        strncpy(snap.date, obs.date, MAX_DATE_LEN - 1);
        snap.date[MAX_DATE_LEN - 1] = '\0';
        changed = true;
    }
    if (obs.hasCount && (!snap.hasCount || obs.count != snap.count)) {
        snap.hasCount = true;
        snap.count = obs.count;
        changed = true;
    }
    if (obs.hasBattery && (!snap.hasBattery || obs.battery != snap.battery)) {
        snap.hasBattery = true;
        snap.battery = obs.battery;
        changed = true;
    }
    return changed;
}

// ---- Event detection and storage ------------------------------------------

// Minimal storage surface the EventStore needs. Implemented over LittleFS in
// src/main.cpp and over an in-memory buffer in the native tests.
//   readAll   fills `out` with the log content (up to `capacity` bytes) and
//             returns the byte count; a missing file reads as 0.
//   append    appends exactly `size` bytes durably (open "a", write, flush,
//             close, size verification -- like appendWeather() in main.cpp).
//   truncate  cuts the log file to exactly `size` bytes.
//   replace   atomically replaces the log with `data[0..size)` (write the
//             tmp file, verify it, rename over the log).
struct Storage {
    virtual ~Storage() {}
    virtual size_t readAll(uint8_t *out, size_t capacity) = 0;
    virtual bool append(const uint8_t *data, size_t size) = 0;
    virtual bool truncate(size_t size) = 0;
    virtual bool replace(const uint8_t *data, size_t size) = 0;
};

// Persistent lightning state: the last known current-state snapshot, the
// newest claimed strike date, and the queue of pending (unpublished) strike
// events, stored in one append-only LittleFS log:
//
//   [snapshot][event][event]...[event]
//
// * The snapshot is always the first record. It is appended again whenever
//   the known state changes, and by the ACK rewrite below (which carries
//   the freshest lastClaimedDate).
// * Events follow in detection order (chronological by construction).
// * Recovery keeps the longest valid prefix: whole records that decode and
//   validate, in order. A later snapshot supersedes earlier ones (that is
//   what makes an ACK rewrite a valid log). A torn tail is truncated; a
//   corrupt record stops the scan and everything from there on is dropped.
// * An event is removed only by ackPending(), which the caller invokes
//   after mqtt.publish() accepted the event payload. Pending events hence
//   survive MQTT outages and reboots and replay in order; and because
//   lastClaimedDate lives in the snapshot -- not only in the pending queue
//   -- an acknowledged strike is never re-registered after a reboot.
//
// Event identity is the strike `date` string alone. Distance, battery or
// count changes never create events; a count jump of several units between
// polls yields exactly one event (for the newest observed date), because
// the intermediate strikes' times/distances are not exposed by the GW3000.
class EventStore {
public:
    bool ready; // true after a successful load()

    explicit EventStore(Storage &storage)
        : ready(false), storage_(storage), snapshot_(), pendingCount_(0),
          logSize_(0), haveSnapshot_(false) {}

    // Loads and validates the log. A missing/empty log starts fresh. A
    // torn or corrupt tail is repaired by truncation when possible; an
    // unrepairable file leaves the store not-ready (nothing overwritten,
    // no events invented).
    bool load() {
        ready = false;
        pendingCount_ = 0;
        haveSnapshot_ = false;
        snapshot_ = SnapshotRecord();

        // scratch_ is a member (BSS), never a stack array (see the
        // MAX_FILE_BYTES warning at the top of this header).
        const size_t size = storage_.readAll(scratch_, sizeof(scratch_));
        if (size > MAX_FILE_BYTES)
            return false;

        size_t offset = 0;
        size_t validEnd = 0;
        bool sawSnapshot = false;
        while (offset + RECORD_SIZE <= size) {
            uint8_t type = 0;
            EventRecord event;
            SnapshotRecord snap;
            if (!decodeRecord(scratch_ + offset, type, event, snap))
                break;
            if (type == RECORD_TYPE_SNAPSHOT) {
                snapshot_ = snap;
                haveSnapshot_ = true;
                sawSnapshot = true;
            } else {
                if (!sawSnapshot)
                    break; // events before any snapshot: unusable prefix
                if (isPending(event.date))
                    break; // duplicate claim inside the log: stop here
                if (pendingCount_ >= MAX_PENDING_EVENTS)
                    break;
                pending_[pendingCount_++] = event;
            }
            offset += RECORD_SIZE;
            validEnd = offset;
        }

        if (validEnd == 0) {
            // No valid snapshot: start empty. A file holding only garbage
            // is cleared so future appends start from a clean slate; if the
            // clear fails the store stays not-ready rather than guessing.
            if (size != 0 && !storage_.truncate(0))
                return false;
            logSize_ = 0;
            return appendSnapshot(snapshot_) && (ready = true);
        }

        if (validEnd != size && !storage_.truncate(validEnd))
            return false; // torn/corrupt tail could not be repaired
        logSize_ = validEnd;
        ready = true;
        return true;
    }

    bool haveSnapshot() const { return haveSnapshot_; }
    const SnapshotRecord &snapshot() const { return snapshot_; }
    size_t pendingCount() const { return pendingCount_; }
    const EventRecord &pending(size_t index) const { return pending_[index]; }

    bool isPending(const char *date) const {
        for (size_t i = 0; i < pendingCount_; ++i)
            if (strcmp(pending_[i].date, date) == 0)
                return true;
        return false;
    }

    // The newest strike date already claimed (appended or published).
    const char *lastClaimedDate() const { return snapshot_.lastClaimedDate; }

    // True when `date` is a strike that must become a new pending event:
    // valid, different from the newest claimed date, not already pending,
    // and not older than the newest claim (zero-padded ISO strings compare
    // chronologically). The claim is only ever advanced, never rewound.
    bool isNewStrike(const char *date) const {
        if (date == 0 || date[0] == '\0' || !isValidIsoDate(date))
            return false;
        if (strcmp(date, snapshot_.lastClaimedDate) == 0)
            return false;
        if (isPending(date))
            return false;
        if (snapshot_.lastClaimedDate[0] != '\0' &&
            strcmp(date, snapshot_.lastClaimedDate) < 0)
            return false;
        return true;
    }

    // Claims a new strike: appends its event record durably, then advances
    // lastClaimedDate with a fresh snapshot record -- all before returning,
    // so the event survives an immediate reboot. Returns false without
    // claiming anything when the log is full or a write fails.
    bool claimStrike(const EventRecord &event, uint64_t nowMs) {
        if (!ready || !isNewStrike(event.date) || pendingCount_ >= MAX_PENDING_EVENTS)
            return false;

        uint8_t bytes[RECORD_SIZE];
        encodeEvent(bytes, event);
        if (!storage_.append(bytes, RECORD_SIZE))
            return false;
        logSize_ += RECORD_SIZE;
        pending_[pendingCount_++] = event;

        SnapshotRecord updated = snapshot_;
        strncpy(updated.lastClaimedDate, event.date, MAX_DATE_LEN - 1);
        updated.lastClaimedDate[MAX_DATE_LEN - 1] = '\0';
        updated.updatedAtMs = nowMs;
        if (!appendSnapshot(updated)) {
            // The event is durable and pending; only the claim marker
            // lags. Keep it in the pending queue: a reboot recovers it
            // from the log, and isNewStrike() stays false for its date
            // via the pending check, so it can never be duplicated.
            return false;
        }
        snapshot_ = updated;
        return true;
    }

    // Commits a merged current-state snapshot (call only when
    // mergeIntoSnapshot() reported a change, or to record a claim advance).
    bool commitSnapshot(const SnapshotRecord &snap, uint64_t nowMs) {
        if (!ready)
            return false;
        SnapshotRecord stamped = snap;
        stamped.updatedAtMs = nowMs;
        if (!appendSnapshot(stamped))
            return false;
        snapshot_ = stamped;
        return true;
    }

    // Acknowledges the oldest pending event: rewrites the log without it.
    // The caller must invoke this only after mqtt.publish() accepted the
    // event payload. The rewrite also persists the freshest snapshot (with
    // lastClaimedDate), so the acknowledged strike can never be claimed
    // again after a reboot.
    bool ackPending(uint64_t nowMs) {
        if (!ready || pendingCount_ == 0)
            return false;

        SnapshotRecord snap = snapshot_;
        snap.updatedAtMs = nowMs;
        // scratch_ (BSS member), not a stack array -- see load().
        size_t size = 0;
        uint8_t bytes[RECORD_SIZE];
        encodeSnapshot(bytes, snap);
        memcpy(scratch_ + size, bytes, RECORD_SIZE);
        size += RECORD_SIZE;
        for (size_t i = 1; i < pendingCount_; ++i) {
            encodeEvent(bytes, pending_[i]);
            memcpy(scratch_ + size, bytes, RECORD_SIZE);
            size += RECORD_SIZE;
        }
        if (!storage_.replace(scratch_, size))
            return false;
        logSize_ = size;
        for (size_t i = 1; i < pendingCount_; ++i)
            pending_[i - 1] = pending_[i];
        --pendingCount_;
        snapshot_ = snap;
        return true;
    }

private:
    bool appendSnapshot(const SnapshotRecord &snap) {
        if (logSize_ + RECORD_SIZE > MAX_FILE_BYTES)
            return false;
        uint8_t bytes[RECORD_SIZE];
        encodeSnapshot(bytes, snap);
        if (!storage_.append(bytes, RECORD_SIZE))
            return false;
        logSize_ += RECORD_SIZE;
        haveSnapshot_ = true;
        return true;
    }

    Storage &storage_;
    SnapshotRecord snapshot_;
    EventRecord pending_[MAX_PENDING_EVENTS];
    // Single whole-log scratch buffer. Used by load() and ackPending(),
    // which never nest, so sharing is safe. Member (BSS), not stack
    // (see the MAX_FILE_BYTES warning at the top of this header).
    uint8_t scratch_[MAX_FILE_BYTES];
    size_t pendingCount_;
    size_t logSize_;
    bool haveSnapshot_;
};

} // namespace lightning






