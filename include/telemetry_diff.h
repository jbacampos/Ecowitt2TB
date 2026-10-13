#pragma once

// Pure helpers for incremental weather telemetry, gateway value parsing and
// per-sensor fault detection.
//
// This header deliberately has no dependency on Arduino, MQTT, LittleFS or
// ThingsBoard: src/main.cpp wires it to the concrete types, while
// test/telemetry_diff_native.cpp exercises it on the host.

#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

namespace telemetry_diff {

// Number of weather fields. Must match the order produced by weatherValues()
// (and consumed by valuesWeather()) in src/main.cpp.
static const uint8_t FIELD_COUNT = 22;

// Wind direction fields are the only ones compared with circular equivalence.
static const uint8_t WIND_DIRECTION_INDEX = 7;
static const uint8_t WIND_DIRECTION_10MIN_INDEX = 8;

// True for finite values (neither NaN nor +/-Infinity). Uses the compiler
// builtin when available so this header does not depend on the <math.h>
// classification macros, which <cmath> undefines on some toolchains.
inline bool isFiniteValue(double value) {
#if defined(__GNUC__)
    return __builtin_isfinite(value) != 0;
#else
    return value == value && value - value == 0.0;
#endif
}

// A field is valid only when it is finite: NaN and +/-Infinity both mean
// "no measurement".
inline bool isValidField(float value) { return isFiniteValue(value); }

// Converts a finite double to float, returning NAN otherwise.
inline float finiteFloat(double value) {
    if (!isFiniteValue(value))
        return NAN;
    const float converted = static_cast<float>(value);
    return isFiniteValue(converted) ? converted : NAN;
}

// Parses a numeric value as returned by the GW3000.
//
// Grammar (whitespace = space/tab/CR/LF; `unit` is optional):
//   [ws] [+|-] digits [ "." digits ] [ ("e"|"E") [+|-] digits ] [ws] [unit]
//
// Accepted: "0", "0.0", "-3.25", "1e3", " 1.0 ", "21.5 C", "12.3mm", "54%",
// "0.00 W/m2", "233°".
//
// Rejected (NAN):
//   * null/empty text or text without a single digit ("", ".", "--");
//   * incomplete exponents ("1e", "1E", "1e+", "1e-", "1eX", "1e2e3");
//   * hexadecimal and any form strtod() extends beyond the grammar ("0x10");
//   * a second numeric fragment used as suffix ("1 2", "12.3 .5", "12.3+5");
//   * non-finite results ("nan", "inf", overflow like "1e999").
inline float parseNumeric(const char *text) {
    if (text == 0)
        return NAN;

    const char *p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        ++p;
    if (*p == '\0')
        return NAN;

    const char *numberStart = p;

    // Hexadecimal floats ("0x10") are not a gateway format; reject them before
    // strtod(), which accepts them on several implementations.
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        return NAN;

    if (*p == '+' || *p == '-')
        ++p;

    bool sawDigit = false;
    while (isdigit(static_cast<unsigned char>(*p))) {
        sawDigit = true;
        ++p;
    }
    if (*p == '.') {
        ++p;
        while (isdigit(static_cast<unsigned char>(*p))) {
            sawDigit = true;
            ++p;
        }
    }
    if (!sawDigit)
        return NAN;

    if (*p == 'e' || *p == 'E') {
        ++p;
        if (*p == '+' || *p == '-')
            ++p;
        const char *exponentDigits = p;
        while (isdigit(static_cast<unsigned char>(*p)))
            ++p;
        if (p == exponentDigits)
            return NAN; // "1e", "1e+", "1e-" or "1eX"
    }

    // strtod() must consume exactly the token validated above.
    char *end = 0;
    const double parsed = strtod(numberStart, &end);
    if (end != p)
        return NAN;

    // Optional unit suffix: it can never start a second number.
    const char *tail = p;
    while (*tail == ' ' || *tail == '\t')
        ++tail;
    if (*tail != '\0') {
        const char first = *tail;
        if (isdigit(static_cast<unsigned char>(first)) || first == '.' || first == '+' ||
            first == '-' || first == 'e' || first == 'E')
            return NAN;
        for (const char *cursor = tail + 1; *cursor != '\0'; ++cursor) {
            if (*cursor == '.' || *cursor == '+' || *cursor == '-')
                return NAN;
        }
    }

    return finiteFloat(parsed);
}

// Normalizes a wind direction into [0, 360). Used for comparison only: the
// value published to ThingsBoard keeps the gateway representation.
//
// The result is canonical so that every representation of the same angle
// compares equal: 360/720/-360/-0 collapse to +0.0, and a tiny negative angle
// whose "+360" addition rounds up to 360.0f (float32 spacing near 360 is
// ~3.05e-5) is collapsed back to 0.0 as well. This removes the only
// floating-point artefact at the 0/360 boundary without any angular tolerance.
inline float normalizeDirection(float value) {
    if (!isValidField(value))
        return value;

    float normalized = fmodf(value, 360.0f); // exact for |value| < 360
    if (normalized < 0.0f)
        normalized += 360.0f;

    // -1e-6f + 360.0f rounds to exactly 360.0f in float32.
    if (normalized >= 360.0f)
        normalized -= 360.0f;

    // Canonicalize -0.0f (from 0/-0/-360/...) to +0.0f.
    if (normalized == 0.0f)
        return 0.0f;

    return normalized;
}

// Exact comparison between two valid values. Wind directions are compared
// modulo 360 so that 360 and 0 are equivalent.
inline bool fieldEqual(uint8_t index, float current, float reference) {
    if (!isValidField(current) || !isValidField(reference))
        return false;
    if (index == WIND_DIRECTION_INDEX || index == WIND_DIRECTION_10MIN_INDEX)
        return normalizeDirection(current) == normalizeDirection(reference);
    return current == reference;
}

// Bit mask (bit i = field i) of the fields that must appear in the next
// payload:
//   * no reference yet      -> a valid field is included
//   * valid and different   -> included
//   * valid and equal       -> omitted
//   * became invalid        -> included so the builder emits JSON null
inline uint32_t changedFieldMask(const float current[FIELD_COUNT],
                                 const float reference[FIELD_COUNT],
                                 bool haveBaseline) {
    uint32_t mask = 0;
    for (uint8_t i = 0; i < FIELD_COUNT; ++i) {
        const bool currentValid = isValidField(current[i]);
        const bool referenceValid = haveBaseline && isValidField(reference[i]);
        if (!currentValid) {
            if (referenceValid)
                mask |= (1UL << i);
            continue;
        }
        if (!referenceValid || !fieldEqual(i, current[i], reference[i]))
            mask |= (1UL << i);
    }
    return mask;
}

// True when at least one of the "core" fields selected by coreMask is valid.
inline bool hasValidCore(const float values[FIELD_COUNT], uint32_t coreMask) {
    for (uint8_t i = 0; i < FIELD_COUNT; ++i)
        if ((coreMask & (1UL << i)) != 0 && isValidField(values[i]))
            return true;
    return false;
}

// Advances the per-field consecutive-invalid counters for one collection and
// returns the aggregated fault mask. A monitored field enters the fault state
// after `threshold` consecutive invalid readings and leaves it immediately on
// the first valid reading. Fields outside monitorMask are never flagged.
inline uint32_t updateSensorFaults(uint8_t consecutiveInvalid[FIELD_COUNT],
                                   bool fault[FIELD_COUNT],
                                   const float values[FIELD_COUNT],
                                   uint32_t monitorMask, uint32_t threshold) {
    for (uint8_t i = 0; i < FIELD_COUNT; ++i) {
        if ((monitorMask & (1UL << i)) == 0) {
            consecutiveInvalid[i] = 0;
            fault[i] = false;
            continue;
        }
        if (isValidField(values[i])) {
            consecutiveInvalid[i] = 0;
            fault[i] = false;
            continue;
        }
        if (fault[i])
            continue;
        if (consecutiveInvalid[i] < 0xFF)
            ++consecutiveInvalid[i];
        if (static_cast<uint32_t>(consecutiveInvalid[i]) >= threshold)
            fault[i] = true;
    }

    uint32_t mask = 0;
    for (uint8_t i = 0; i < FIELD_COUNT; ++i)
        if (fault[i])
            mask |= (1UL << i);
    return mask;
}

inline void resetSensorFaults(uint8_t consecutiveInvalid[FIELD_COUNT],
                              bool fault[FIELD_COUNT]) {
    for (uint8_t i = 0; i < FIELD_COUNT; ++i) {
        consecutiveInvalid[i] = 0;
        fault[i] = false;
    }
}

} // namespace telemetry_diff
