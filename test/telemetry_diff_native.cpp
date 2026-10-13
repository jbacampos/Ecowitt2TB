#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>

#include "telemetry_diff.h"

namespace {

using telemetry_diff::FIELD_COUNT;

void fill(float *values, float value) {
    for (uint8_t i = 0; i < FIELD_COUNT; ++i)
        values[i] = value;
}

bool maskHas(uint32_t mask, uint8_t index) { return (mask & (1UL << index)) != 0; }

void testParseNumeric() {
    // Números válidos, inclusive zero.
    assert(telemetry_diff::parseNumeric("0") == 0.0f);
    assert(telemetry_diff::parseNumeric("0.0") == 0.0f);
    assert(telemetry_diff::parseNumeric("-0.0") == 0.0f);
    assert(telemetry_diff::parseNumeric("21") == 21.0f);
    assert(telemetry_diff::parseNumeric("21.5") == 21.5f);
    assert(telemetry_diff::parseNumeric("-3.25") == -3.25f);
    assert(telemetry_diff::parseNumeric(" 1.0 ") == 1.0f);

    // Sufixos de unidade reais do GW3000.
    assert(telemetry_diff::parseNumeric("21.5 C") == 21.5f);
    assert(telemetry_diff::parseNumeric("12.3mm") == 12.3f);
    assert(telemetry_diff::parseNumeric("999.9 hPa") == 999.9f);
    assert(telemetry_diff::parseNumeric("54%") == 54.0f);
    assert(telemetry_diff::parseNumeric("0.00 W/m2") == 0.0f);
    assert(telemetry_diff::parseNumeric("233\u00b0") == 233.0f);

    // Expoentes válidos.
    assert(telemetry_diff::parseNumeric("1e3") == 1000.0f);
    assert(telemetry_diff::parseNumeric("1E3") == 1000.0f);
    assert(telemetry_diff::parseNumeric("1e+3") == 1000.0f);
    assert(telemetry_diff::parseNumeric("1.5e2") == 150.0f);
    assert(telemetry_diff::parseNumeric("2.5e-1") == 0.25f);

    // Expoentes malformados.
    assert(isnan(telemetry_diff::parseNumeric("1e")));
    assert(isnan(telemetry_diff::parseNumeric("1E")));
    assert(isnan(telemetry_diff::parseNumeric("1e+")));
    assert(isnan(telemetry_diff::parseNumeric("1e-")));
    assert(isnan(telemetry_diff::parseNumeric("1eX")));
    assert(isnan(telemetry_diff::parseNumeric("e5")));
    assert(isnan(telemetry_diff::parseNumeric("1e2e3")));
    assert(isnan(telemetry_diff::parseNumeric("1e999")));

    // Sinais.
    assert(telemetry_diff::parseNumeric("+5") == 5.0f);
    assert(telemetry_diff::parseNumeric("-5") == -5.0f);
    assert(telemetry_diff::parseNumeric("+.5") == 0.5f);
    assert(telemetry_diff::parseNumeric("-0.5") == -0.5f);
    assert(isnan(telemetry_diff::parseNumeric("+")));
    assert(isnan(telemetry_diff::parseNumeric("-")));
    assert(isnan(telemetry_diff::parseNumeric("--5")));
    assert(isnan(telemetry_diff::parseNumeric("5-")));
    assert(isnan(telemetry_diff::parseNumeric("+5+")));
    assert(isnan(telemetry_diff::parseNumeric("-5-3")));

    // Conteúdo residual inválido (segundo número ou sufixo malformado).
    assert(isnan(telemetry_diff::parseNumeric("12 34")));
    assert(isnan(telemetry_diff::parseNumeric("12.3 .5")));
    assert(isnan(telemetry_diff::parseNumeric("12.3+5")));
    assert(isnan(telemetry_diff::parseNumeric("12.3 -5")));

    // Ausente / vazio / não numérico / malformado.
    assert(isnan(telemetry_diff::parseNumeric(0)));
    assert(isnan(telemetry_diff::parseNumeric("")));
    assert(isnan(telemetry_diff::parseNumeric("   ")));
    assert(isnan(telemetry_diff::parseNumeric(".")));
    assert(isnan(telemetry_diff::parseNumeric("..")));
    assert(isnan(telemetry_diff::parseNumeric("--")));
    assert(isnan(telemetry_diff::parseNumeric("N/A")));
    assert(isnan(telemetry_diff::parseNumeric("abc")));
    assert(isnan(telemetry_diff::parseNumeric("1.2.3")));
    assert(isnan(telemetry_diff::parseNumeric("1 2")));
    assert(isnan(telemetry_diff::parseNumeric("0x10")));

    // NaN / infinito explícitos.
    assert(isnan(telemetry_diff::parseNumeric("nan")));
    assert(isnan(telemetry_diff::parseNumeric("inf")));
    assert(isnan(telemetry_diff::parseNumeric("-inf")));
    assert(isnan(telemetry_diff::parseNumeric("infinity")));
}

void testIncrementalDiff() {
    float current[FIELD_COUNT];
    float reference[FIELD_COUNT];

    // Primeira amostra (sem referência): todos os campos válidos entram;
    // campos inválidos ficam de fora.
    fill(current, 10.0f);
    current[1] = NAN;
    current[9] = NAN;
    fill(reference, 0.0f);
    uint32_t mask = telemetry_diff::changedFieldMask(current, reference, false);
    for (uint8_t i = 0; i < FIELD_COUNT; ++i) {
        if (i == 1 || i == 9)
            assert(!maskHas(mask, i));
        else
            assert(maskHas(mask, i));
    }

    // Sem alterações: máscara vazia.
    fill(reference, 10.0f);
    reference[1] = NAN;
    reference[9] = NAN;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);

    // Um único campo alterado.
    reference[4] = 10.25f;
    mask = telemetry_diff::changedFieldMask(current, reference, true);
    assert(mask == (1UL << 4));

    // Campo válido -> NAN: entra na máscara para emitir JSON null.
    current[4] = NAN;
    mask = telemetry_diff::changedFieldMask(current, reference, true);
    assert(mask == (1UL << 4));

    // Campo inválido -> inválido: omitido.
    reference[4] = NAN;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);

    // Campo inválido -> válido: incluído.
    current[4] = 10.25f;
    mask = telemetry_diff::changedFieldMask(current, reference, true);
    assert(mask == (1UL << 4));
}

void testWindDirection() {
    const uint8_t dir = telemetry_diff::WIND_DIRECTION_INDEX;
    const uint8_t dir10 = telemetry_diff::WIND_DIRECTION_10MIN_INDEX;
    float current[FIELD_COUNT];
    float reference[FIELD_COUNT];
    fill(current, 1.0f);
    fill(reference, 1.0f);

    // 360 e 0 são equivalentes para comparação.
    current[dir] = 360.0f;
    reference[dir] = 0.0f;
    current[dir10] = 0.0f;
    reference[dir10] = 360.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);

    // 370 e 10 também são equivalentes.
    current[dir] = 370.0f;
    reference[dir] = 10.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);

    // Mudança real continua sendo detectada.
    current[dir] = 0.0f;
    reference[dir] = 90.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == (1UL << dir));

    assert(telemetry_diff::normalizeDirection(360.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(0.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(370.0f) == 10.0f);
    assert(telemetry_diff::normalizeDirection(-10.0f) == 350.0f);
    assert(telemetry_diff::normalizeDirection(359.9f) == 359.9f);
    assert(isnan(telemetry_diff::normalizeDirection(NAN)));
}

void testWindDirectionBoundary() {
    const uint8_t dir = telemetry_diff::WIND_DIRECTION_INDEX;
    const uint8_t dir10 = telemetry_diff::WIND_DIRECTION_10MIN_INDEX;

    // Todas as representações do mesmo ângulo normalizam para o mesmo valor.
    assert(telemetry_diff::normalizeDirection(0.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(-0.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(360.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(720.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(-360.0f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(-720.0f) == 0.0f);

    // Artefato de ponto flutuante na fronteira: "-1e-6f + 360.0f" arredonda
    // para 360.0f em float32; a canonicalização devolve 0.0f.
    assert(telemetry_diff::normalizeDirection(-1e-6f) == 0.0f);
    assert(telemetry_diff::normalizeDirection(-1e-5f) == 0.0f);

    // Ângulos não fronteiriços permanecem intactos.
    assert(telemetry_diff::normalizeDirection(1.0f) == 1.0f);
    assert(telemetry_diff::normalizeDirection(359.9f) == 359.9f);
    assert(telemetry_diff::normalizeDirection(-10.0f) == 350.0f);
    assert(telemetry_diff::normalizeDirection(370.0f) == 10.0f);

    // Nenhuma publicação redundante nas fronteiras 0/360.
    float current[FIELD_COUNT];
    float reference[FIELD_COUNT];
    fill(current, 1.0f);
    fill(reference, 1.0f);
    current[dir] = 360.0f;
    reference[dir] = 0.0f;
    current[dir10] = 0.0f;
    reference[dir10] = 360.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);
    assert(telemetry_diff::changedFieldMask(reference, current, true) == 0);

    // O caso do arredondamento também não publica.
    current[dir] = -1e-6f;
    reference[dir] = 0.0f;
    current[dir10] = 360.0f;
    reference[dir10] = 360.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) == 0);

    // O valor original não é alterado (normaliza-se apenas para comparar).
    assert(current[dir] == -1e-6f);

    // Uma mudança real continua sendo detectada, inclusive cruzando o norte.
    current[dir] = 1.0f;
    reference[dir] = 359.0f;
    assert(telemetry_diff::changedFieldMask(current, reference, true) != 0);
}

void testInvalidValuesAreNotNumeric() {
    float current[FIELD_COUNT];
    float reference[FIELD_COUNT];
    fill(current, 5.0f);
    fill(reference, 5.0f);

    // Infinito é inválido: entra na máscara apenas para emitir JSON null.
    current[2] = INFINITY;
    current[3] = -INFINITY;
    const uint32_t mask = telemetry_diff::changedFieldMask(current, reference, true);
    assert(mask == ((1UL << 2) | (1UL << 3)));
    assert(!telemetry_diff::isValidField(INFINITY));
    assert(!telemetry_diff::isValidField(-INFINITY));
    assert(telemetry_diff::isValidField(0.0f));
}

void testValidCollection() {
    // Campos centrais: temperature_out(0), humidity_out(2), pressure_relative(4),
    // wind_speed(5) e rain_total(19).
    const uint32_t coreMask = (1UL << 0) | (1UL << 2) | (1UL << 4) | (1UL << 5) | (1UL << 19);
    float values[FIELD_COUNT];

    fill(values, NAN);
    assert(!telemetry_diff::hasValidCore(values, coreMask));

    values[5] = 3.4f; // wind_speed (central)
    assert(telemetry_diff::hasValidCore(values, coreMask));

    fill(values, NAN);
    values[3] = 10.0f; // dew_point_out: não central, não basta isoladamente
    assert(!telemetry_diff::hasValidCore(values, coreMask));

    // last_alive exige timestamp != 0 E um campo central válido.
    const uint64_t collectedAt = 1700000000000ULL;
    assert(!(collectedAt != 0 && telemetry_diff::hasValidCore(values, coreMask)));
    values[0] = 21.0f; // temperature_out (central)
    assert(collectedAt != 0 && telemetry_diff::hasValidCore(values, coreMask));
    const uint64_t noTimestamp = 0;
    assert(!(noTimestamp != 0 && telemetry_diff::hasValidCore(values, coreMask)));
}

void testSensorFaults() {
    const uint32_t monitorMask = (1UL << 0) | (1UL << 5); // duas posições monitoradas
    const uint32_t threshold = 5;
    uint8_t consecutiveInvalid[FIELD_COUNT];
    bool fault[FIELD_COUNT];
    float values[FIELD_COUNT];

    telemetry_diff::resetSensorFaults(consecutiveInvalid, fault);
    fill(values, 10.0f);

    // Quatro leituras inválidas consecutivas: sem falha.
    values[0] = NAN;
    for (uint8_t i = 0; i < 4; ++i)
        assert(telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, monitorMask, threshold) == 0);
    assert(consecutiveInvalid[0] == 4);

    // Falha global de HTTP/JSON não chama o coletor; os contadores permanecem.

    // Quinta leitura inválida consecutiva: falha ativada.
    uint32_t mask = telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, monitorMask, threshold);
    assert(mask == (1UL << 0));

    // Uma coleta válida remove a falha imediatamente.
    values[0] = 10.0f;
    mask = telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, monitorMask, threshold);
    assert(mask == 0);
    assert(consecutiveInvalid[0] == 0);

    // Campo fora da máscara nunca ativa falha.
    telemetry_diff::resetSensorFaults(consecutiveInvalid, fault);
    fill(values, 10.0f);
    values[7] = NAN; // wind_direction: não monitorado nesta máscara
    for (uint8_t i = 0; i < 10; ++i)
        assert(telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, monitorMask, threshold) == 0);

    // Array ausente afeta vários campos: um único valor agregado com vários bits.
    const uint32_t rainMask = (1UL << 12) | (1UL << 13) | (1UL << 14) | (1UL << 15) |
                              (1UL << 16) | (1UL << 17) | (1UL << 18) | (1UL << 19);
    telemetry_diff::resetSensorFaults(consecutiveInvalid, fault);
    fill(values, 10.0f);
    for (uint8_t i = 12; i <= 19; ++i)
        values[i] = NAN;
    mask = 0;
    for (uint8_t i = 0; i < 5; ++i)
        mask = telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, rainMask, threshold);
    assert(mask == rainMask);

    // Alteração do valor agregado marca publicação pendente (máscara != anterior).
    const uint32_t previous = mask;
    values[12] = 0.5f; // rain_rate volta a ser válido
    mask = telemetry_diff::updateSensorFaults(consecutiveInvalid, fault, values, rainMask, threshold);
    assert(mask != previous);
    assert(mask == (rainMask & ~(1UL << 12)));
}

} // namespace

int main() {
    testParseNumeric();
    testIncrementalDiff();
    testWindDirection();
    testWindDirectionBoundary();
    testInvalidValuesAreNotNumeric();
    testValidCollection();
    testSensorFaults();
    puts("telemetry_diff native tests passed");
    return 0;
}
