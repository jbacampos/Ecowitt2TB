#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "telemetry_diff.h"
#include "lightning.h"

namespace {

// In-memory fake of lightning::Storage. `failMode` can inject write
// failures: 1 = every append/truncate/replace fails, 2 = replace fails
// (ACK rewrite), 3 = append fails only after the first successful one
// (claim's snapshot append), 4 = truncate fails.
struct FakeStorage : lightning::Storage {
    uint8_t data[lightning::MAX_FILE_BYTES];
    size_t size;
    int failMode;
    int appendCount;

    FakeStorage() : size(0), failMode(0), appendCount(0) { memset(data, 0, sizeof(data)); }

    size_t readAll(uint8_t *out, size_t capacity) override {
        const size_t n = size < capacity ? size : capacity;
        memcpy(out, data, n);
        return size > capacity ? capacity + 1 : n;
    }
    bool append(const uint8_t *bytes, size_t count) override {
        ++appendCount;
        if (failMode == 1)
            return false;
        if (failMode == 3 && appendCount > 1)
            return false;
        if (size + count > sizeof(data))
            return false;
        memcpy(data + size, bytes, count);
        size += count;
        return true;
    }
    bool truncate(size_t newSize) override {
        if (failMode == 1 || failMode == 4)
            return false;
        if (newSize > size)
            return false;
        size = newSize;
        return true;
    }
    bool replace(const uint8_t *bytes, size_t count) override {
        if (failMode == 1 || failMode == 2)
            return false;
        if (count > sizeof(data))
            return false;
        memcpy(data, bytes, count);
        size = count;
        return true;
    }
};

lightning::Observation obsOf(const char *distance, const char *date, const char *count,
                             const char *battery) {
    return lightning::makeObservation(distance, date, count, battery, NAN, NAN, NAN);
}

lightning::EventRecord eventOf(const char *date, float distance, bool hasDistance,
                               uint32_t count, bool hasCount, uint64_t detectedAtMs) {
    lightning::EventRecord event;
    strncpy(event.date, date, lightning::MAX_DATE_LEN - 1);
    event.hasDistance = hasDistance;
    event.distanceKm = distance;
    event.hasCount = hasCount;
    event.count = count;
    event.detectedAtMs = detectedAtMs;
    return event;
}

void testFirstReading() {
    FakeStorage storage;
    lightning::EventStore store(storage);
    assert(store.load());
    assert(store.haveSnapshot());
    assert(store.pendingCount() == 0);

    const lightning::Observation obs = obsOf("1 km", "2026-12-26T12:37:08", "16", "5");
    assert(obs.present);
    assert(obs.hasDistance && obs.distanceKm == 1.0f);
    assert(obs.hasDate && strcmp(obs.date, "2026-12-26T12:37:08") == 0);
    assert(obs.hasCount && obs.count == 16u);
    assert(obs.hasBattery && obs.battery == 5.0f);

    // First valid state: all available fields published (initial photo).
    const uint32_t mask = lightning::changedFieldMask(obs, store.snapshot(), false);
    assert(mask == (lightning::FIELD_DISTANCE | lightning::FIELD_LAST_STRIKE |
                    lightning::FIELD_COUNT | lightning::FIELD_BATTERY));

    lightning::SnapshotRecord merged = store.snapshot();
    assert(lightning::mergeIntoSnapshot(obs, merged));
    assert(store.commitSnapshot(merged, 1000));
    assert(store.snapshot().hasDate);
    assert(strcmp(store.snapshot().date, "2026-12-26T12:37:08") == 0);
    assert(strcmp(store.lastClaimedDate(), "2026-12-26T12:37:08") == 0);
    puts("ok: first reading (initial photo)");
}

void testNoChangeAndSingleFieldChanges() {
    lightning::SnapshotRecord reference;
    reference.hasDistance = true;
    reference.distanceKm = 1.0f;
    reference.hasDate = true;
    strncpy(reference.date, "2026-12-26T12:37:08", lightning::MAX_DATE_LEN - 1);
    reference.hasCount = true;
    reference.count = 16;
    reference.hasBattery = true;
    reference.battery = 5.0f;
    strncpy(reference.lastClaimedDate, "2026-12-26T12:37:08", lightning::MAX_DATE_LEN - 1);

    // Identical reading: nothing to publish, no merge change.
    lightning::Observation obs = obsOf("1 km", "2026-12-26T12:37:08", "16", "5");
    assert(lightning::changedFieldMask(obs, reference, true) == 0);
    assert(!lightning::mergeIntoSnapshot(obs, reference));

    // Distance only.
    obs = obsOf("3.5 km", "2026-12-26T12:37:08", "16", "5");
    assert(lightning::changedFieldMask(obs, reference, true) == lightning::FIELD_DISTANCE);

    // Battery only.
    obs = obsOf("1 km", "2026-12-26T12:37:08", "16", "4");
    assert(lightning::changedFieldMask(obs, reference, true) == lightning::FIELD_BATTERY);

    // Count only (increase).
    obs = obsOf("1 km", "2026-12-26T12:37:08", "17", "5");
    assert(lightning::changedFieldMask(obs, reference, true) == lightning::FIELD_COUNT);

    // Daily reset: count drops to 0 -- a legitimate change, published.
    obs = obsOf("1 km", "2026-12-26T12:37:08", "0", "5");
    assert(lightning::changedFieldMask(obs, reference, true) == lightning::FIELD_COUNT);
    lightning::SnapshotRecord merged = reference;
    assert(lightning::mergeIntoSnapshot(obs, merged));
    assert(merged.hasCount && merged.count == 0u);

    // Last-strike date only.
    obs = obsOf("1 km", "2026-12-26T13:01:44", "16", "5");
    assert(lightning::changedFieldMask(obs, reference, true) == lightning::FIELD_LAST_STRIKE);
    puts("ok: no-change and single-field changes (incl. daily reset)");
}

void testMissingOrInvalidObject() {
    // Absent/fully invalid: never treated as zero, never published.
    lightning::Observation absent = obsOf(0, 0, 0, 0);
    assert(!absent.present);
    lightning::Observation invalid = obsOf("abc", "not a date", "-3", "x");
    assert(!invalid.present);
    assert(!invalid.hasDistance && !invalid.hasDate && !invalid.hasCount && !invalid.hasBattery);

    // Partially valid: only the valid fields exist; the rest stays absent
    // (not zero) and the diff omits them.
    lightning::Observation partial = obsOf("2 km", "bad", "7", 0);
    assert(partial.present);
    assert(partial.hasDistance && partial.distanceKm == 2.0f);
    assert(!partial.hasDate);
    assert(partial.hasCount && partial.count == 7u);
    assert(!partial.hasBattery);

    lightning::SnapshotRecord reference;
    reference.hasDistance = true;
    reference.distanceKm = 2.0f;
    reference.hasCount = true;
    reference.count = 7;
    assert(lightning::changedFieldMask(partial, reference, true) == 0);

    // Date validation edge cases.
    assert(lightning::isValidIsoDate("2026-12-26T12:37:08"));
    assert(!lightning::isValidIsoDate("2026-12-26 12:37:08"));  // space, not T
    assert(!lightning::isValidIsoDate("2026-13-26T12:37:08"));  // month 13
    assert(!lightning::isValidIsoDate("2026-12-26T24:00:00"));  // hour 24
    assert(!lightning::isValidIsoDate("26/12/2026 12:37:08"));  // alternate format
    assert(!lightning::isValidIsoDate("2026-12-26T12:37:08Z")); // trailing Z: not the GW3000 format
    assert(!lightning::isValidIsoDate("1999-12-26T12:37:08"));  // implausible year
    assert(!lightning::isValidIsoDate(""));
    assert(!lightning::isValidIsoDate(0));
    puts("ok: missing/invalid object and date validation");
}

void testStrikeClaimAndDuplicates() {
    FakeStorage storage;
    lightning::EventStore store(storage);
    assert(store.load());

    const lightning::EventRecord first = eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000);
    assert(store.isNewStrike(first.date));
    assert(store.claimStrike(first, 1000));
    assert(store.pendingCount() == 1);
    assert(strcmp(store.pending(0).date, first.date) == 0);
    assert(store.pending(0).distanceKm == 1.0f);
    assert(store.pending(0).count == 16u);
    assert(store.pending(0).detectedAtMs == 1000u);
    assert(strcmp(store.lastClaimedDate(), first.date) == 0);

    // Same date again: never a second event.
    assert(!store.isNewStrike(first.date));
    assert(!store.claimStrike(first, 2000));
    assert(store.pendingCount() == 1);

    // Older date: never rewound/claimed.
    assert(!store.isNewStrike("2026-12-26T11:00:00"));

    // Several strikes between polls (count jumps by 3, date jumps once):
    // exactly one event, carrying the newest observed date/count.
    const lightning::EventRecord newest = eventOf("2026-12-26T12:41:03", 4.0f, true, 19, true, 3000);
    assert(store.claimStrike(newest, 3000));
    assert(store.pendingCount() == 2);
    assert(strcmp(store.pending(1).date, "2026-12-26T12:41:03") == 0);
    assert(store.pending(1).count == 19u);
    assert(strcmp(store.lastClaimedDate(), "2026-12-26T12:41:03") == 0);

    // Distance/battery/count changes alone never create events -- there is
    // simply no code path for them: claimStrike is driven only by dates.
    puts("ok: strike claim, duplicates, several strikes between polls");
}

void testRebootPersistenceAndReplay() {
    FakeStorage storage;
    {
        lightning::EventStore store(storage);
        assert(store.load());
        assert(store.claimStrike(eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000), 1000));
        assert(store.claimStrike(eventOf("2026-12-26T12:41:03", 4.0f, true, 19, true, 3000), 3000));
        // Simulate MQTT outage handling: nothing ACKed yet.
    }
    {
        // Reboot: a fresh store over the same bytes recovers both events,
        // in order, and knows the newest claim.
        lightning::EventStore store(storage);
        assert(store.load());
        assert(store.pendingCount() == 2);
        assert(strcmp(store.pending(0).date, "2026-12-26T12:37:08") == 0);
        assert(strcmp(store.pending(1).date, "2026-12-26T12:41:03") == 0);
        assert(strcmp(store.lastClaimedDate(), "2026-12-26T12:41:03") == 0);
        // Not re-registered after reboot.
        assert(!store.isNewStrike("2026-12-26T12:41:03"));
        assert(!store.isNewStrike("2026-12-26T12:37:08"));

        // Replay after MQTT recovery: oldest first, ACKed one by one.
        assert(store.ackPending(9000));
        assert(store.pendingCount() == 1);
        assert(strcmp(store.pending(0).date, "2026-12-26T12:41:03") == 0);
        assert(store.ackPending(9001));
        assert(store.pendingCount() == 0);
        assert(!store.ackPending(9002)); // nothing left to ACK
    }
    {
        // Reboot after full replay: empty queue, claim marker survives, so
        // the already-published strike is never re-registered.
        lightning::EventStore store(storage);
        assert(store.load());
        assert(store.pendingCount() == 0);
        assert(strcmp(store.lastClaimedDate(), "2026-12-26T12:41:03") == 0);
        assert(!store.isNewStrike("2026-12-26T12:41:03"));
        assert(store.isNewStrike("2026-12-26T13:00:00"));
    }
    puts("ok: reboot persistence, chronological replay, no re-registration");
}

void testCorruptAndTornRecovery() {
    // Torn tail (power loss mid-append): only the partial bytes are cut.
    {
        FakeStorage storage;
        {
            lightning::EventStore store(storage);
            assert(store.load());
            assert(store.claimStrike(eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000), 1000));
        }
        const size_t goodSize = storage.size;
        for (size_t i = 0; i < 17; ++i)
            storage.data[storage.size++] = static_cast<uint8_t>(0xA5);

        lightning::EventStore store(storage);
        assert(store.load());
        assert(storage.size == goodSize);
        assert(store.pendingCount() == 1);
        assert(strcmp(store.pending(0).date, "2026-12-26T12:37:08") == 0);
        assert(strcmp(store.lastClaimedDate(), "2026-12-26T12:37:08") == 0);
    }

    // Corrupt middle record: the valid prefix is kept, the rest is cut,
    // and the store stays fully usable afterwards.
    {
        FakeStorage storage;
        {
            lightning::EventStore store(storage);
            assert(store.load());
            assert(store.claimStrike(eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000), 1000));
            assert(store.claimStrike(eventOf("2026-12-26T12:41:03", 4.0f, true, 19, true, 3000), 3000));
        }
        storage.data[lightning::RECORD_SIZE * 2 + 40] ^= 0xFF;

        lightning::EventStore store(storage);
        assert(store.load());
        assert(storage.size == lightning::RECORD_SIZE * 2);
        assert(store.pendingCount() == 1);
        assert(strcmp(store.pending(0).date, "2026-12-26T12:37:08") == 0);
        assert(store.isNewStrike("2026-12-26T12:41:03"));
    }

    // Fully garbage file: discarded, fresh empty store.
    {
        FakeStorage storage;
        memset(storage.data, 0x5A, 200);
        storage.size = 200;
        lightning::EventStore store(storage);
        assert(store.load());
        assert(store.pendingCount() == 0);
        assert(storage.size == lightning::RECORD_SIZE);
    }

    // Garbage that cannot be truncated: store refuses to become ready.
    {
        FakeStorage storage;
        memset(storage.data, 0x5A, 200);
        storage.size = 200;
        storage.failMode = 4;
        lightning::EventStore store(storage);
        assert(!store.load());
        assert(!store.ready);
    }
    puts("ok: torn tail, corrupt record and garbage recovery");
}

void testStorageFailureHandling() {
    // append fails on the claim's snapshot step: event stays pending in
    // RAM (and in the log prefix), claim marker not advanced, no duplicate.
    {
        FakeStorage storage;
        lightning::EventStore store(storage);
        assert(store.load());
        storage.appendCount = 0;
        storage.failMode = 3; // first append ok, second fails
        const lightning::EventRecord event = eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000);
        assert(!store.claimStrike(event, 1000));
        assert(store.pendingCount() == 1);
        assert(!store.isNewStrike(event.date));
        assert(store.pending(0).count == 16u);

        storage.failMode = 0;
        lightning::EventStore rebooted(storage);
        assert(rebooted.load());
        assert(rebooted.pendingCount() == 1);
        assert(!rebooted.isNewStrike(event.date));
    }

    // ACK rewrite fails: event stays pending and replayable.
    {
        FakeStorage storage;
        lightning::EventStore store(storage);
        assert(store.load());
        assert(store.claimStrike(eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000), 1000));
        storage.failMode = 2;
        assert(!store.ackPending(2000));
        assert(store.pendingCount() == 1);

        storage.failMode = 0;
        assert(store.ackPending(2000));
        assert(store.pendingCount() == 0);
    }

    // Everything failing from the start: load() refuses, claim refuses.
    {
        FakeStorage storage;
        storage.failMode = 1;
        lightning::EventStore store(storage);
        assert(!store.load());
        assert(!store.claimStrike(eventOf("2026-12-26T12:37:08", 1.0f, true, 16, true, 1000), 1000));
    }
    puts("ok: storage failure handling (claim/ack/load)");
}

void testRecordRoundTrip() {
    uint8_t bytes[lightning::RECORD_SIZE];
    const lightning::EventRecord event =
        eventOf("2026-12-26T12:37:08", 1.5f, true, 16, true, 0x123456789ULL);
    lightning::encodeEvent(bytes, event);
    uint8_t type = 0;
    lightning::EventRecord decodedEvent;
    lightning::SnapshotRecord decodedSnap;
    assert(lightning::decodeRecord(bytes, type, decodedEvent, decodedSnap));
    assert(type == lightning::RECORD_TYPE_EVENT);
    assert(strcmp(decodedEvent.date, "2026-12-26T12:37:08") == 0);
    assert(decodedEvent.hasDistance && decodedEvent.distanceKm == 1.5f);
    assert(decodedEvent.hasCount && decodedEvent.count == 16u);
    assert(decodedEvent.detectedAtMs == 0x123456789ULL);

    const lightning::EventRecord bare = eventOf("2026-12-26T12:37:08", NAN, false, 0, false, 0);
    lightning::encodeEvent(bytes, bare);
    assert(lightning::decodeRecord(bytes, type, decodedEvent, decodedSnap));
    assert(!decodedEvent.hasDistance && isnan(decodedEvent.distanceKm));
    assert(!decodedEvent.hasCount);

    lightning::SnapshotRecord snap;
    snap.hasDistance = true;
    snap.distanceKm = 2.5f;
    snap.hasDate = true;
    strncpy(snap.date, "2026-12-26T12:37:08", lightning::MAX_DATE_LEN - 1);
    snap.hasCount = true;
    snap.count = 16;
    snap.hasBattery = true;
    snap.battery = 5.0f;
    strncpy(snap.lastClaimedDate, "2026-12-26T12:37:08", lightning::MAX_DATE_LEN - 1);
    snap.updatedAtMs = 42424242ULL;
    lightning::encodeSnapshot(bytes, snap);
    assert(lightning::decodeRecord(bytes, type, decodedEvent, decodedSnap));
    assert(type == lightning::RECORD_TYPE_SNAPSHOT);
    assert(decodedSnap.hasDistance && decodedSnap.distanceKm == 2.5f);
    assert(decodedSnap.hasDate && strcmp(decodedSnap.date, "2026-12-26T12:37:08") == 0);
    assert(decodedSnap.hasCount && decodedSnap.count == 16u);
    assert(decodedSnap.hasBattery && decodedSnap.battery == 5.0f);
    assert(strcmp(decodedSnap.lastClaimedDate, "2026-12-26T12:37:08") == 0);
    assert(decodedSnap.updatedAtMs == 42424242ULL);

    bytes[10] ^= 0x01;
    lightning::EventRecord tmpEvent;
    lightning::SnapshotRecord tmpSnap;
    assert(!lightning::decodeRecord(bytes, type, tmpEvent, tmpSnap));
    puts("ok: record encode/decode round-trip and CRC");
}

} // namespace

int main() {
    testFirstReading();
    testNoChangeAndSingleFieldChanges();
    testMissingOrInvalidObject();
    testStrikeClaimAndDuplicates();
    testRebootPersistenceAndReplay();
    testCorruptAndTornRecovery();
    testStorageFailureHandling();
    testRecordRoundTrip();
    puts("lightning native tests passed");
    return 0;
}




