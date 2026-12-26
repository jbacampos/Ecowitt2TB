#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <WiFiClientSecure.h>
#include <algorithm>
#include <time.h>
#include <vector>

#define MQTT_MAX_PACKET_SIZE 1024
#include <PubSubClient.h>

#include "config.h"
#include "lightning.h"
#include "telemetry_diff.h"
#include "telemetry_record.h"

// Opt-in LittleFS integration test. Build with -DECOWITT_QUEUE_FS_TEST=1,
// then send 't' on the serial monitor. Normal firmware builds keep this off.
#ifndef ECOWITT_QUEUE_FS_TEST
#define ECOWITT_QUEUE_FS_TEST 0
#endif

// Garante que as máscaras de configuração caibam nos 22 campos meteorológicos.
static_assert((SENSOR_MONITOR_MASK & ~((1UL << telemetry_diff::FIELD_COUNT) - 1)) == 0,
              "SENSOR_MONITOR_MASK excede os 22 campos meteorológicos");
static_assert((LAST_ALIVE_CORE_MASK & ~((1UL << telemetry_diff::FIELD_COUNT) - 1)) == 0,
              "LAST_ALIVE_CORE_MASK excede os 22 campos meteorológicos");
static_assert(SENSOR_FAULT_CONSECUTIVE_COLLECTIONS >= 1 && SENSOR_FAULT_CONSECUTIVE_COLLECTIONS <= 255,
              "SENSOR_FAULT_CONSECUTIVE_COLLECTIONS deve estar entre 1 e 255");

// ============================================================
// Estrutura dos dados meteorológicos
// ============================================================

struct WeatherData {
   uint64_t collectedAt;
   bool timestampFromGateway;

   float temperature_out;
   float feels_like_out;
   float humidity_out;
   float dew_point_out;
   float pressure_relative;

   float wind_speed;
   float wind_gust;
   float wind_direction;
   float wind_direction_10min;

   float solar_radiation;

   float temperature_in;
   float humidity_in;

   float rain_rate;
   float rain_event;
   float rain_hour;
   float rain_day;
   float rain_week;
   float rain_month;
   float rain_year;
   float rain_total;

   float wh40h_battery_voltage;
   float ws90_battery_voltage;
};

// Observação do sensor de raios na coleta atual (módulo independente da
// telemetria meteorológica: nunca entra no vetor de 22 campos).
struct LightningData {
   lightning::Observation observation;
};

// ============================================================
// Objetos
// ============================================================

WiFiClientSecure secureClient;
PubSubClient mqtt(secureClient);

const char *PENDING_TELEMETRY_FILE = "/pending-telemetry.jsonl";
bool publishPayload(const String &payload, uint64_t collectedAt);
void publishPendingLightning();
void updatePublishedStateFromJson(JsonVariantConst values);

namespace {
const uint32_t SEGMENT_MAGIC = 0x53435154UL;
const uint32_t FOOTER_MAGIC = 0x46515453UL;
const uint8_t SEGMENT_VERSION = 1;
const size_t SEGMENT_HEADER_SIZE = 24;
const size_t SEGMENT_FOOTER_SIZE = 12;
const size_t SEGMENT_MAX_SIZE = SEGMENT_HEADER_SIZE + telemetry_queue::MAX_RECORDS_PER_SEGMENT * telemetry_queue::RECORD_SIZE + SEGMENT_FOOTER_SIZE;
const size_t REPLAY_MAX_RECORDS = 5;
const unsigned long REPLAY_BUDGET_MS = 20;
const size_t MAX_SEGMENTS = 128;
const size_t FILESYSTEM_SAFETY_MARGIN = 16 * 1024;
const uint32_t SEGMENT_SEQUENCE_RESERVATION = 16;
const uint32_t RECORD_SEQUENCE_RESERVATION = 64;
const uint32_t SEQUENCE_META_MAGIC = 0x4D515451UL;
const size_t SEQUENCE_META_SIZE = 20;
const char *SEQUENCE_META_FILES[2] = { "/q-seq-a.dat", "/q-seq-b.dat" };

struct SegmentInfo {
   uint32_t sequence;
   uint32_t firstRecordSequence;
   String path;
   uint16_t count;
   bool closed;
   bool valid;
   bool recoverableTail;
};

std::vector<SegmentInfo> segments;
uint32_t nextSegmentSequence = 1;
uint32_t nextRecordSequence = 1;
int replaySegment = 0;
uint16_t replayRecord = 0;
bool queueReady = false;
size_t legacyPosition = 0;
uint32_t highestSegmentSequence = 0;
uint32_t reservedSegmentLimit = 1;
uint32_t reservedRecordLimit = 1;
uint32_t sequenceMetaGeneration = 0;
int sequenceMetaSlot = -1;

// Nomes dos 22 campos na mesma ordem de weatherValues()/valuesWeather().
const char *const FIELD_KEYS[telemetry_diff::FIELD_COUNT] = {
   "temperature_out", "feels_like_out", "humidity_out", "dew_point_out", "pressure_relative",
   "wind_speed",      "wind_gust",      "wind_direction", "wind_direction_10min", "solar_radiation",
   "temperature_in",  "humidity_in",    "rain_rate",    "rain_event",    "rain_hour",
   "rain_day",        "rain_week",      "rain_month",   "rain_year",     "rain_total",
   "wh40h_battery_voltage", "ws90_battery_voltage"
};

// Referência em RAM dos últimos valores meteorológicos publicados. Não é
// persistida: após o boot ela é reconstruída com uma publicação completa.
telemetry_queue::Values publishedState;
bool haveBaseline = false;

// Diagnóstico de falhas por sensor (contadores em RAM, não persistidos).
uint8_t sensorConsecutiveInvalid[telemetry_diff::FIELD_COUNT] = {};
bool sensorFault[telemetry_diff::FIELD_COUNT] = {};
uint32_t sensorFaults = 0;
bool sensorFaultsDirty = true;

// ------------------------------------------------------------
// Sensor de raios: armazenamento LittleFS do módulo independente
// (formato documentado em LIGHTNING.md). Nunca toca nos segmentos
// da fila meteorológica.
// ------------------------------------------------------------

class LightningLittleFsStorage : public lightning::Storage {
public:
   size_t readAll(uint8_t *out, size_t capacity) override {
      File file = LittleFS.open(lightning::LOG_PATH, "r");
      if (!file)
         return 0;
      const size_t want = capacity < file.size() ? capacity : file.size();
      const size_t got = file.read(out, want) == static_cast<int>(want) ? want : 0;
      const size_t total = file.size();
      file.close();
      // Arquivo maior que a capacidade: devolve um valor acima da
      // capacidade para load() rejeitá-lo sem truncar/alimentar lixo.
      return total > capacity ? capacity + 1 : got;
   }

   bool append(const uint8_t *data, size_t size) override {
      File file = LittleFS.open(lightning::LOG_PATH, "a");
      if (!file)
         return false;
      const size_t before = file.size();
      const bool ok = file.write(data, size) == size;
      file.flush();
      file.close();
      if (!ok)
         return false;
      File verify = LittleFS.open(lightning::LOG_PATH, "r");
      const bool sizeOk = verify && verify.size() == before + size;
      if (verify)
         verify.close();
      return sizeOk;
   }

   bool truncate(size_t size) override {
      File file = LittleFS.open(lightning::LOG_PATH, "r+");
      if (!file) {
         if (size != 0)
            return false;
         File created = LittleFS.open(lightning::LOG_PATH, "w");
         if (created)
            created.close();
         return true;
      }
      const bool ok = file.truncate(static_cast<uint32_t>(size));
      file.flush();
      file.close();
      if (!ok)
         return false;
      File verify = LittleFS.open(lightning::LOG_PATH, "r");
      const bool sizeOk = verify && verify.size() == size;
      if (verify)
         verify.close();
      return sizeOk;
   }

   bool replace(const uint8_t *data, size_t size) override {
      File file = LittleFS.open(lightning::TMP_PATH, "w");
      if (!file)
         return false;
      const bool ok = file.write(data, size) == size;
      file.flush();
      file.close();
      if (!ok)
         return false;
      File verify = LittleFS.open(lightning::TMP_PATH, "r");
      const bool sizeOk = verify && verify.size() == size;
      if (verify)
         verify.close();
      if (!sizeOk)
         return false;
      if (!LittleFS.rename(lightning::TMP_PATH, lightning::LOG_PATH)) {
         Serial.println("Raios: falha no rename do log temporário; fila preservada.");
         return false;
      }
      return true;
   }
};

LightningLittleFsStorage lightningStorage;
lightning::EventStore lightningStore(lightningStorage);
bool lightningReady = false;
// Referência em RAM do último estado de raios publicado (comparação
// incremental). Reconstruída como fotografia inicial após o boot quando
// ainda não há snapshot persistido utilizável.
bool haveLightningBaseline = false;
lightning::SnapshotRecord lightningPublishedState;
} // namespace

// ============================================================
// Utilitário
// ============================================================

// Converte um valor JSON do GW3000 em float. Texto é interpretado por
// telemetry_diff::parseNumeric(), que rejeita vazio/não numérico/malformado
// (retornando NAN) em vez de aceitar 0.0 silenciosamente.
float jsonNumberOrText(JsonVariantConst value) {
   if (value.is<const char *>())
      return telemetry_diff::parseNumeric(value.as<const char *>());

   if (value.is<float>() || value.is<double>() || value.is<int>())
      return telemetry_diff::finiteFloat(value.as<double>());

   return NAN;
}

float getValue(JsonArray array, const char *id) {
   for (JsonObject item : array) {
      const char *itemId = item["id"];

      if (itemId && strcmp(itemId, id) == 0)
         return jsonNumberOrText(item["val"]);
   }

   return NAN;
}

float getArrayVoltage(JsonArray array) {
   if (array.isNull())
      return NAN;
   for (JsonObject item : array) {
      if (item.isNull())
         continue;
      const char *id = item["id"];
      if (!id || strcmp(id, "0x13") != 0)
         continue;
      if (item["voltage"].isNull())
         return NAN;
      return jsonNumberOrText(item["voltage"]);
   }
   return NAN;
}

String getTextValue(JsonArray array, const char *id) {
   for (JsonObject item : array) {
      const char *itemId = item["id"];
      const char *value = item["val"];

      if (itemId && value && strcmp(itemId, id) == 0)
         return String(value);
   }

   return "";
}

bool isClockSynchronized() {
   // Datas posteriores a 2024 indicam que o NTP já ajustou o relógio.
   return time(nullptr) >= 1704067200;
}

uint64_t currentTimestampMs() { return static_cast<uint64_t>(time(nullptr)) * 1000ULL + (millis() % 1000UL); }

String formatTimestamp(uint64_t timestampMs) {
   time_t timestamp = static_cast<time_t>(timestampMs / 1000ULL);
   tm timeInfo;
   localtime_r(&timestamp, &timeInfo);

   char timeText[9];
   strftime(timeText, sizeof(timeText), "%H:%M:%S", &timeInfo);

   return String(timeText);
}

uint64_t parseGatewayTimestamp(const String &timestampText) {
   int year, month, day, hour, minute, second;
   int valuesRead = sscanf(timestampText.c_str(), "%d%*[-/]%d%*[-/]%d %d:%d:%d", &year, &month, &day, &hour, &minute, &second);

   if (valuesRead != 6 || year < 2024 || month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || minute > 59 || second > 59)
      return 0;

   tm timeInfo = {};
   timeInfo.tm_year = year - 1900;
   timeInfo.tm_mon = month - 1;
   timeInfo.tm_mday = day;
   timeInfo.tm_hour = hour;
   timeInfo.tm_min = minute;
   timeInfo.tm_sec = second;
   timeInfo.tm_isdst = -1;

   time_t timestamp = mktime(&timeInfo);
   return timestamp > 0 ? static_cast<uint64_t>(timestamp) * 1000ULL : 0;
}

// ============================================================
// Conexão Wi-Fi
// ============================================================

void connectWiFi() {
   Serial.print("Conectando ao Wi-Fi");

   WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

   while (WiFi.status() != WL_CONNECTED) {
      delay(500);
      Serial.print(".");
   }

   Serial.println();
   Serial.print("Wi-Fi conectado. IP: ");
   Serial.println(WiFi.localIP());
}

// ============================================================
// Conexão ThingsBoard MQTT
// ============================================================

void connectMQTT() {
   static unsigned long lastAttempt = 0;

   if (mqtt.connected())
      return;

   if (lastAttempt != 0 && millis() - lastAttempt < MQTT_RETRY_INTERVAL)
      return;

   lastAttempt = millis();

   Serial.print("Conectando ao ThingsBoard MQTT...");

   if (mqtt.connect(TB_CLIENT_ID, TB_USERNAME, TB_PASSWORD)) {
      Serial.println(" OK");
   } else {
      // Diagnóstico permanente: distingue falta de heap para o handshake
      // TLS (maior bloco livre pequeno / erro SSL de memória) de problemas
      // de rede/broker (estado -2 com heap folgado).
      char sslError[64] = {};
      const int sslCode = secureClient.getLastSSLError(sslError, sizeof(sslError));
      Serial.print(" FALHOU, estado = ");
      Serial.print(mqtt.state());
      Serial.print(", heap livre=");
      Serial.print(ESP.getFreeHeap());
      Serial.print(", maior bloco=");
      Serial.print(ESP.getMaxFreeBlockSize());
      Serial.print(", SSL=");
      Serial.print(sslCode);
      Serial.print(" (");
      Serial.print(sslError);
      Serial.println(")");
   }
}

// ============================================================
// Leitura do GW3000
// ============================================================

// Extrai lightning[0] do JSON do GW3000. Ausência/invalidez do objeto vira
// observação não presente (nunca zero) e jamais invalida a coleta
// meteorológica. O texto alternativo `timestamp` é ignorado: `date` é a
// representação preservada verbatim (sem fuso conhecido -- ver LIGHTNING.md).
bool extractLightning(JsonVariantConst root, LightningData &lightningData) {
   lightningData.observation = lightning::Observation();

   JsonArrayConst items = root["lightning"].as<JsonArrayConst>();
   if (items.isNull() || items.size() == 0)
      return false;

   JsonObjectConst item = items[0].as<JsonObjectConst>();
   if (item.isNull())
      return false;

   const char *distanceText = item["distance"].is<const char *>() ? item["distance"].as<const char *>() : nullptr;
   const char *dateText = item["date"].is<const char *>() ? item["date"].as<const char *>() : nullptr;
   const char *countText = item["count"].is<const char *>() ? item["count"].as<const char *>() : nullptr;
   const char *batteryText = item["battery"].is<const char *>() ? item["battery"].as<const char *>() : nullptr;

   lightningData.observation = lightning::makeObservation(
       distanceText, dateText, countText, batteryText,
       jsonNumberOrText(item["distance"]), jsonNumberOrText(item["count"]),
       jsonNumberOrText(item["battery"]));

   return lightningData.observation.present;
}

bool readEcowitt(WeatherData &data, LightningData &lightningData) {
   const String url = String("http://") + ECOWITT_HOST + ":" + ECOWITT_PORT + "/get_livedata_info?";

   Serial.print("GET ");
   Serial.println(url);

   // O servidor HTTP do GW3000 recusa conexões ocasionalmente (HTTP erro -1).
   // Tenta algumas vezes no mesmo ciclo para não perder a coleta inteira.
   String payload;
   bool fetched = false;

   for (uint8_t attempt = 1; attempt <= ECOWITT_HTTP_ATTEMPTS && !fetched; ++attempt) {
      WiFiClient httpClient;
      HTTPClient http;
      http.setTimeout(ECOWITT_HTTP_TIMEOUT_MS);

      const bool began = http.begin(httpClient, url);
      int httpCode = 0;

      if (began) {
         httpCode = http.GET();
         if (httpCode == HTTP_CODE_OK)
            payload = http.getString();
         http.end();
      }

      if (httpCode == HTTP_CODE_OK) {
         fetched = true;
         break;
      }

      Serial.print("Leitura GW3000 falhou (");
      if (!began) {
         Serial.print("falha ao iniciar HTTP");
      } else {
         Serial.print("HTTP erro ");
         Serial.print(httpCode);
         if (httpCode < 0) {
            Serial.print(" = ");
            Serial.print(http.errorToString(httpCode));
         }
      }
      Serial.print("); tentativa ");
      Serial.print(attempt);
      Serial.print("/");
      Serial.print(ECOWITT_HTTP_ATTEMPTS);
      Serial.print("; alvo ");
      Serial.print(ECOWITT_HOST);
      Serial.print(":");
      Serial.print(ECOWITT_PORT);
      Serial.print("; IP local ");
      Serial.println(WiFi.localIP().toString());

      if (attempt < ECOWITT_HTTP_ATTEMPTS)
         delay(ECOWITT_HTTP_RETRY_DELAY_MS);
   }

   if (!fetched)
      return false;

   Serial.print("JSON recebido: ");
   Serial.println(payload);

   JsonDocument doc;

   DeserializationError error = deserializeJson(doc, payload);

   if (error) {
      Serial.print("Erro JSON: ");
      Serial.println(error.c_str());
      return false;
   }

   // --------------------------------------------------------
   // common_list
   // --------------------------------------------------------

   JsonArray common = doc["common_list"].as<JsonArray>();

   data.temperature_out = getValue(common, "0x02");

   data.feels_like_out = getValue(common, "3");

   data.humidity_out = getValue(common, "0x07");

   data.dew_point_out = getValue(common, "0x03");

   data.wind_speed = getValue(common, "0x0B");

   data.wind_gust = getValue(common, "0x0C");

   data.wind_direction = getValue(common, "0x0A");

   data.wind_direction_10min = getValue(common, "0x6D");

   data.solar_radiation = getValue(common, "0x15");

   // O item 0x18 contém a data e hora do snapshot do GW3000.
   String gatewayTime = getTextValue(common, "0x18");
   data.collectedAt = parseGatewayTimestamp(gatewayTime);
   data.timestampFromGateway = data.collectedAt != 0;

   if (!data.timestampFromGateway && isClockSynchronized()) {
      data.collectedAt = currentTimestampMs();
      Serial.println("Timestamp do GW3000 indisponível; usando NTP do ESP.");
   }

   // --------------------------------------------------------
   // wh25
   // --------------------------------------------------------

   JsonArray wh25 = doc["wh25"].as<JsonArray>();

   if (!wh25.isNull() && wh25.size() > 0) {
      JsonObject indoor = wh25[0];

      data.temperature_in = jsonNumberOrText(indoor["intemp"]);

      data.humidity_in = jsonNumberOrText(indoor["inhumi"]);

      data.pressure_relative = jsonNumberOrText(indoor["rel"]);
   } else {
      data.temperature_in = NAN;
      data.humidity_in = NAN;
      data.pressure_relative = NAN;
   }

   // --------------------------------------------------------
   // rain (WH40H) e piezoRain (WS90)
   // --------------------------------------------------------

   JsonArray rain = doc["rain"].as<JsonArray>();
   JsonArray piezoRain = doc["piezoRain"].as<JsonArray>();

   // Chuva proveniente do pluviômetro tradicional WH40H (rain[])
   data.rain_event = getValue(rain, "0x0D");

   data.rain_rate = getValue(rain, "0x0E");

   // 0x7D = novo Rain Hour
   data.rain_hour = getValue(rain, "0x7D");

   data.rain_day = getValue(rain, "0x10");

   data.rain_week = getValue(rain, "0x11");

   data.rain_month = getValue(rain, "0x12");

   data.rain_year = getValue(rain, "0x13");

   // 0x14 = Rain Totals
   data.rain_total = getValue(rain, "0x14");

   // Baterias
   data.wh40h_battery_voltage = getArrayVoltage(rain);
   data.ws90_battery_voltage = getArrayVoltage(piezoRain);

   // --------------------------------------------------------
   // Sensor de raios (módulo independente; ausência não invalida a coleta)
   // --------------------------------------------------------
   extractLightning(doc.as<JsonVariantConst>(), lightningData);

   return true;
}

// ============================================================
// Exibição dos dados
// ============================================================

void printWeatherData(const WeatherData &d) {
   Serial.println("========== DADOS ==========");

   Serial.printf("Temperatura externa : %.2f\n", d.temperature_out);

   Serial.printf("Feel Like           : %.2f\n", d.feels_like_out);

   Serial.printf("Umidade externa     : %.2f\n", d.humidity_out);

   Serial.printf("Ponto de orvalho    : %.2f\n", d.dew_point_out);

   Serial.printf("Pressao relativa    : %.2f\n", d.pressure_relative);

   Serial.printf("Vento               : %.2f\n", d.wind_speed);

   Serial.printf("Rajada              : %.2f\n", d.wind_gust);

   Serial.printf("Direcao             : %.2f\n", d.wind_direction);

   Serial.printf("Direcao media 10 min : %.2f\n", d.wind_direction_10min);

   Serial.printf("Radiacao solar      : %.2f\n", d.solar_radiation);

   Serial.printf("Temperatura interna : %.2f\n", d.temperature_in);

   Serial.printf("Umidade interna     : %.2f\n", d.humidity_in);

   Serial.printf("Chuva [WH40H] evento : %.2f\n", d.rain_event);

   Serial.printf("Chuva [WH40H] taxa   : %.2f\n", d.rain_rate);

   Serial.printf("Chuva [WH40H] hora   : %.2f\n", d.rain_hour);

   Serial.printf("Chuva [WH40H] dia    : %.2f\n", d.rain_day);

   Serial.printf("Chuva [WH40H] semana : %.2f\n", d.rain_week);

   Serial.printf("Chuva [WH40H] mes    : %.2f\n", d.rain_month);

   Serial.printf("Chuva [WH40H] ano    : %.2f\n", d.rain_year);

   Serial.printf("Chuva [WH40H] total  : %.2f\n", d.rain_total);

   Serial.printf("Bateria WH40H       : %.2f V\n", d.wh40h_battery_voltage);

   Serial.printf("Bateria WS90        : %.2f V\n", d.ws90_battery_voltage);

   Serial.println("===========================");
}

void printLightningData(const LightningData &d) {
   Serial.println("========== RAIOS ==========");
   if (!d.observation.present) {
      Serial.println("Sensor de raios: sem dados válidos nesta coleta.");
      Serial.println("=============================");
      return;
   }
   if (d.observation.hasDistance)
      Serial.printf("Distancia           : %.2f km\n", d.observation.distanceKm);
   if (d.observation.hasDate)
      Serial.printf("Ultima descarga     : %s\n", d.observation.date);
   if (d.observation.hasCount)
      Serial.printf("Descargas hoje      : %lu\n", static_cast<unsigned long>(d.observation.count));
   if (d.observation.hasBattery)
      Serial.printf("Bateria (indicador) : %.1f\n", d.observation.battery);
   Serial.println("=============================");
}

// ============================================================
// Publicação MQTT e fila LittleFS
// ============================================================

void makeTelemetryPayload(const WeatherData &d, uint64_t collectedAt, String &payload) {
   JsonDocument doc;
   JsonObject values = doc["values"].to<JsonObject>();

   doc["ts"] = collectedAt;

   values["temperature_out"] = d.temperature_out;
   values["feels_like_out"] = d.feels_like_out;
   values["humidity_out"] = d.humidity_out;
   values["dew_point_out"] = d.dew_point_out;
   values["pressure_relative"] = d.pressure_relative;

   values["wind_speed"] = d.wind_speed;
   values["wind_gust"] = d.wind_gust;
   values["wind_direction"] = d.wind_direction;
   values["wind_direction_10min"] = d.wind_direction_10min;

   values["solar_radiation"] = d.solar_radiation;

   values["temperature_in"] = d.temperature_in;
   values["humidity_in"] = d.humidity_in;

   values["rain_rate"] = d.rain_rate;
   values["rain_event"] = d.rain_event;
   values["rain_hour"] = d.rain_hour;
   values["rain_day"] = d.rain_day;
   values["rain_week"] = d.rain_week;
   values["rain_month"] = d.rain_month;
   values["rain_year"] = d.rain_year;
   values["rain_total"] = d.rain_total;

   values["wh40h_battery_voltage"] = d.wh40h_battery_voltage;
   values["ws90_battery_voltage"] = d.ws90_battery_voltage;

   payload = "";
   serializeJson(doc, payload);
}

// Monta o payload incremental. `fieldMask` seleciona os campos meteorológicos
// a incluir (bit i = campo i). Campo incluído mas inválido vira JSON `null`
// para invalidar no ThingsBoard o valor publicado anteriormente.
void buildIncrementalPayload(const telemetry_queue::Values &values, uint64_t collectedAt, uint32_t fieldMask, bool includeLastAlive,
                             bool includeSensorFaults, String &payload) {
   JsonDocument doc;
   JsonObject out = doc["values"].to<JsonObject>();
   doc["ts"] = collectedAt;

   for (uint8_t i = 0; i < telemetry_diff::FIELD_COUNT; ++i) {
      if ((fieldMask & (1UL << i)) == 0)
         continue;

      if (telemetry_diff::isValidField(values.value[i]))
         out[FIELD_KEYS[i]] = values.value[i];
      else
         out[FIELD_KEYS[i]] = nullptr;
   }

   if (includeLastAlive)
      out["last_alive"] = collectedAt;

   if (includeSensorFaults)
      out["sensor_faults"] = sensorFaults;

   payload = "";
   serializeJson(doc, payload);
}

namespace {

telemetry_queue::Values weatherValues(const WeatherData &d) {
   telemetry_queue::Values values = { { d.temperature_out,
                                        d.feels_like_out,
                                        d.humidity_out,
                                        d.dew_point_out,
                                        d.pressure_relative,
                                        d.wind_speed,
                                        d.wind_gust,
                                        d.wind_direction,
                                        d.wind_direction_10min,
                                        d.solar_radiation,
                                        d.temperature_in,
                                        d.humidity_in,
                                        d.rain_rate,
                                        d.rain_event,
                                        d.rain_hour,
                                        d.rain_day,
                                        d.rain_week,
                                        d.rain_month,
                                        d.rain_year,
                                        d.rain_total,
                                        d.wh40h_battery_voltage,
                                        d.ws90_battery_voltage } };
   return values;
}

WeatherData valuesWeather(const telemetry_queue::Values &v, uint64_t timestamp) {
   WeatherData d{};
   d.collectedAt = timestamp;
   d.temperature_out = v.value[0];
   d.feels_like_out = v.value[1];
   d.humidity_out = v.value[2];
   d.dew_point_out = v.value[3];
   d.pressure_relative = v.value[4];
   d.wind_speed = v.value[5];
   d.wind_gust = v.value[6];
   d.wind_direction = v.value[7];
   d.wind_direction_10min = v.value[8];
   d.solar_radiation = v.value[9];
   d.temperature_in = v.value[10];
   d.humidity_in = v.value[11];
   d.rain_rate = v.value[12];
   d.rain_event = v.value[13];
   d.rain_hour = v.value[14];
   d.rain_day = v.value[15];
   d.rain_week = v.value[16];
   d.rain_month = v.value[17];
   d.rain_year = v.value[18];
   d.rain_total = v.value[19];
   d.wh40h_battery_voltage = v.value[20];
   d.ws90_battery_voltage = v.value[21];
   return d;
}

bool writeExact(File &file, const uint8_t *data, size_t size) { return file.write(data, size) == size; }

bool readExact(File &file, uint8_t *data, size_t size) { return file.read(data, size) == static_cast<int>(size); }

String segmentPath(uint32_t sequence) {
   char name[24];
   snprintf(name, sizeof(name), "/q-%08lu.seg", static_cast<unsigned long>(sequence));
   return String(name);
}

bool readSequenceMeta(int slot, uint32_t &generation, uint32_t &segmentLimit, uint32_t &recordLimit) {
   File file = LittleFS.open(SEQUENCE_META_FILES[slot], "r");
   uint8_t data[SEQUENCE_META_SIZE];
   bool valid = file && file.size() == sizeof(data) && readExact(file, data, sizeof(data));
   if (file)
      file.close();
   if (!valid || telemetry_queue::get32(data) != SEQUENCE_META_MAGIC || telemetry_queue::get32(data + 16) != telemetry_queue::crc32(data, 16))
      return false;
   generation = telemetry_queue::get32(data + 4);
   segmentLimit = telemetry_queue::get32(data + 8);
   recordLimit = telemetry_queue::get32(data + 12);
   return segmentLimit != 0 && recordLimit != 0;
}

bool writeSequenceMeta(uint32_t segmentLimit, uint32_t recordLimit) {
   const int target = sequenceMetaSlot == 0 ? 1 : 0;
   const uint32_t generation = sequenceMetaGeneration + 1;
   uint8_t data[SEQUENCE_META_SIZE] = {};
   telemetry_queue::put32(data, SEQUENCE_META_MAGIC);
   telemetry_queue::put32(data + 4, generation);
   telemetry_queue::put32(data + 8, segmentLimit);
   telemetry_queue::put32(data + 12, recordLimit);
   telemetry_queue::put32(data + 16, telemetry_queue::crc32(data, 16));
   File file = LittleFS.open(SEQUENCE_META_FILES[target], "w");
   bool ok = file && writeExact(file, data, sizeof(data));
   if (file) {
      file.flush();
      file.close();
   }
   uint32_t checkGeneration, checkSegments, checkRecords;
   bool verified = ok && readSequenceMeta(target, checkGeneration, checkSegments, checkRecords) && checkGeneration == generation &&
                   checkSegments == segmentLimit && checkRecords == recordLimit;
   if (!verified)
      return false;
   sequenceMetaSlot = target;
   sequenceMetaGeneration = generation;
   reservedSegmentLimit = segmentLimit;
   reservedRecordLimit = recordLimit;
   return true;
}

bool reserveSequenceRanges(uint32_t segmentFloor, uint32_t recordFloor) {
   const uint32_t segmentBase = max(reservedSegmentLimit, max(segmentFloor, nextSegmentSequence));
   const uint32_t recordBase = max(reservedRecordLimit, max(recordFloor, nextRecordSequence));
   if (segmentBase > 99999999UL - SEGMENT_SEQUENCE_RESERVATION || recordBase > UINT32_MAX - RECORD_SEQUENCE_RESERVATION - 1) {
      Serial.println("Espaço de sequências esgotado; fila desativada.");
      return false;
   }
   return writeSequenceMeta(segmentBase + SEGMENT_SEQUENCE_RESERVATION, recordBase + RECORD_SEQUENCE_RESERVATION);
}

bool initializeSequenceMeta(uint32_t segmentFloor, uint32_t recordFloor, uint32_t &segmentResume, uint32_t &recordResume) {
   const bool exists[2] = { LittleFS.exists(SEQUENCE_META_FILES[0]), LittleFS.exists(SEQUENCE_META_FILES[1]) };
   uint32_t generation[2] = {}, segmentLimit[2] = {}, recordLimit[2] = {};
   bool valid[2] = { readSequenceMeta(0, generation[0], segmentLimit[0], recordLimit[0]), readSequenceMeta(1, generation[1], segmentLimit[1], recordLimit[1]) };
   sequenceMetaSlot = -1;
   const bool hadValidMeta = valid[0] || valid[1];
   if (!hadValidMeta && (exists[0] || exists[1])) {
      Serial.println("Metadados de sequência inválidos; fila em quarentena.");
      return false;
   }
   if (valid[0] || valid[1]) {
      sequenceMetaSlot = valid[1] && (!valid[0] || static_cast<int32_t>(generation[1] - generation[0]) > 0) ? 1 : 0;
      sequenceMetaGeneration = generation[sequenceMetaSlot];
      reservedSegmentLimit = segmentLimit[sequenceMetaSlot];
      reservedRecordLimit = recordLimit[sequenceMetaSlot];
      segmentResume = reservedSegmentLimit;
      recordResume = reservedRecordLimit;
   } else {
      sequenceMetaGeneration = 0;
      reservedSegmentLimit = segmentFloor;
      reservedRecordLimit = recordFloor;
      segmentResume = segmentFloor;
      recordResume = recordFloor;
   }
   if (!reserveSequenceRanges(segmentFloor, recordFloor))
      return false;
   if (hadValidMeta) {
      segmentResume = max(segmentResume, reservedSegmentLimit - SEGMENT_SEQUENCE_RESERVATION);
      recordResume = max(recordResume, reservedRecordLimit - RECORD_SEQUENCE_RESERVATION);
   }
   return true;
}

bool parseSegmentName(const String &name, uint32_t &sequence) {
   if (name.length() != 14 || name[0] != 'q' || name[1] != '-')
      return false;
   for (uint8_t i = 2; i < 10; ++i)
      if (name[i] < '0' || name[i] > '9')
         return false;
   if (name.substring(10) != ".seg")
      return false;
   sequence = static_cast<uint32_t>(strtoul(name.substring(2, 10).c_str(), nullptr, 10));
   return sequence != 0;
}

bool getFilesystemSpace(size_t &total, size_t &used) {
   FSInfo info;
   if (!LittleFS.info(info))
      return false;
   total = info.totalBytes;
   used = info.usedBytes;
   return true;
}

bool writeSegmentHeader(File &file, uint32_t sequence) {
   uint8_t header[SEGMENT_HEADER_SIZE] = {};
   telemetry_queue::put32(header, SEGMENT_MAGIC);
   header[4] = SEGMENT_VERSION;
   header[5] = static_cast<uint8_t>(SEGMENT_HEADER_SIZE);
   telemetry_queue::put32(header + 8, sequence);
   telemetry_queue::put32(header + 20, telemetry_queue::crc32(header, 20));
   return writeExact(file, header, sizeof(header));
}

bool createSegment(uint32_t sequence, String &path) {
   size_t total, used;
   if (!getFilesystemSpace(total, used) || total <= used || total - used <= FILESYSTEM_SAFETY_MARGIN + SEGMENT_MAX_SIZE) {
      Serial.println("LittleFS sem espaço seguro para novo segmento.");
      return false;
   }
   path = segmentPath(sequence);
   if (LittleFS.exists(path)) {
      Serial.println("Nome de segmento já existe; recusa sobrescrever arquivo.");
      return false;
   }
   File file = LittleFS.open(path, "w");
   if (!file)
      return false;
   bool ok = writeSegmentHeader(file, sequence);
   file.flush();
   file.close();
   File check = LittleFS.open(path, "r");
   bool headerValid = check && check.size() == SEGMENT_HEADER_SIZE;
   if (check)
      check.close();
   if (!ok || !headerValid) {
      Serial.println("Falha ao validar header do segmento novo.");
      return false;
   }
   return true;
}

bool closeSegment(SegmentInfo &segment) {
   if (segment.closed)
      return true;
   const size_t recordsEnd = SEGMENT_HEADER_SIZE + segment.count * telemetry_queue::RECORD_SIZE;
   // A previous interrupted footer write may have left a partial footer.
   // Re-establish the canonical end of records before retrying the footer.
   File repair = LittleFS.open(segment.path, "r+");
   bool repaired = repair && repair.truncate(recordsEnd);
   if (repair) {
      repair.flush();
      repair.close();
   }
   if (!repaired)
      return false;
   File file = LittleFS.open(segment.path, "a");
   if (!file)
      return false;
   uint8_t footer[SEGMENT_FOOTER_SIZE] = {};
   telemetry_queue::put32(footer, FOOTER_MAGIC);
   telemetry_queue::put32(footer + 4, segment.count);
   telemetry_queue::put32(footer + 8, telemetry_queue::crc32(footer, 8));
   bool ok = writeExact(file, footer, sizeof(footer));
   file.flush();
   file.close();
   if (!ok)
      return false;
   File check = LittleFS.open(segment.path, "r");
   bool footerValid = false;
   if (check && check.size() == SEGMENT_HEADER_SIZE + segment.count * telemetry_queue::RECORD_SIZE + SEGMENT_FOOTER_SIZE &&
       check.seek(check.size() - SEGMENT_FOOTER_SIZE)) {
      uint8_t stored[SEGMENT_FOOTER_SIZE];
      footerValid = readExact(check, stored, sizeof(stored)) && telemetry_queue::get32(stored) == FOOTER_MAGIC &&
                    telemetry_queue::get32(stored + 4) == segment.count && telemetry_queue::get32(stored + 8) == telemetry_queue::crc32(stored, 8);
   }
   if (check)
      check.close();
   if (!footerValid)
      return false;
   segment.closed = true;
   return true;
}

bool appendWeather(const WeatherData &data) {
   if (!queueReady)
      return false;
   if (nextRecordSequence >= reservedRecordLimit || nextSegmentSequence >= reservedSegmentLimit) {
      SegmentInfo *current = nullptr;
      for (auto &segment : segments)
         if (segment.valid && !segment.closed)
            current = &segment;
      if (current && nextRecordSequence >= reservedRecordLimit && current->count && !closeSegment(*current))
         return false;
      if (!reserveSequenceRanges(nextSegmentSequence, nextRecordSequence))
         return false;
   }
   if (nextSegmentSequence > 99999999UL) {
      Serial.println("Espaço de sequências de segmento esgotado.");
      return false;
   }
   if (nextRecordSequence == UINT32_MAX) {
      Serial.println("Espaço de sequências de registro esgotado.");
      return false;
   }
   SegmentInfo *active = nullptr;
   for (auto &segment : segments)
      if (segment.valid && !segment.closed)
         active = &segment;

   if (active && active->count >= telemetry_queue::MAX_RECORDS_PER_SEGMENT) {
      if (!closeSegment(*active)) {
         if (active->closed)
            active->recoverableTail = false;
         return false;
      }
      active = nullptr;
   }
   if (!active && !segments.empty()) {
      SegmentInfo &last = segments.back();
      if (!last.closed)
         return false;
      const uint32_t expectedFirst = last.firstRecordSequence + last.count;
      if (nextRecordSequence < expectedFirst)
         return false;
   }
   if (!active) {
      String path;
      if (!createSegment(nextSegmentSequence, path))
         return false;
      SegmentInfo segment = { nextSegmentSequence++, nextRecordSequence, path, 0, false, true, false };
      segments.push_back(segment);
      active = &segments.back();
   }

   size_t total, used;
   if (!getFilesystemSpace(total, used) || total <= used ||
       total - used <= FILESYSTEM_SAFETY_MARGIN +
                           (active->count == 0
                                ? SEGMENT_MAX_SIZE
                                : telemetry_queue::RECORD_SIZE + (active->count + 1 == telemetry_queue::MAX_RECORDS_PER_SEGMENT ? SEGMENT_FOOTER_SIZE : 0))) {
      Serial.println("LittleFS: margem de segurança impede enfileirar amostra.");
      return false;
   }

   File file = LittleFS.open(active->path, "a");
   if (!file || file.size() != SEGMENT_HEADER_SIZE + active->count * telemetry_queue::RECORD_SIZE) {
      if (file)
         file.close();
      Serial.println("Segmento ativo com tamanho inesperado; append cancelado.");
      return false;
   }
   uint8_t record[telemetry_queue::RECORD_SIZE];
   telemetry_queue::encodeRecord(record, nextRecordSequence, data.collectedAt, weatherValues(data));
   bool ok = writeExact(file, record, sizeof(record));
   file.flush();
   file.close();
   File verify = LittleFS.open(active->path, "r");
   const size_t expectedSize = SEGMENT_HEADER_SIZE + (active->count + 1) * telemetry_queue::RECORD_SIZE;
   const bool verified = verify && verify.size() == expectedSize;
   if (verify)
      verify.close();
   if (!ok || !verified) {
      Serial.println("Falha ao gravar registro binário completo.");
      return false;
   }
   ++active->count;
   ++nextRecordSequence;
   if (active->count == telemetry_queue::MAX_RECORDS_PER_SEGMENT && !closeSegment(*active)) {
      if (active->closed)
         active->recoverableTail = false;
      Serial.println("Falha ao fechar segmento cheio; dados preservados.");
      return false;
   }
   return true;
}

bool inspectSegment(SegmentInfo &segment, uint32_t &lastRecordSequence, bool &haveRecordSequence) {
   File file = LittleFS.open(segment.path, "r");
   if (!file)
      return false;
   uint8_t header[SEGMENT_HEADER_SIZE];
   bool valid = readExact(file, header, sizeof(header)) && telemetry_queue::get32(header) == SEGMENT_MAGIC && header[4] == SEGMENT_VERSION &&
                header[5] == SEGMENT_HEADER_SIZE && telemetry_queue::get32(header + 8) == segment.sequence &&
                telemetry_queue::get32(header + 20) == telemetry_queue::crc32(header, 20);
   uint32_t expected = 0;
   uint16_t count = 0;
   while (valid && count < telemetry_queue::MAX_RECORDS_PER_SEGMENT && file.size() - file.position() >= telemetry_queue::RECORD_SIZE) {
      uint8_t record[telemetry_queue::RECORD_SIZE];
      uint64_t timestamp;
      telemetry_queue::Values values;
      if (!readExact(file, record, sizeof(record))) {
         valid = false;
         break;
      }
      const uint32_t storedSequence = telemetry_queue::recordSequence(record);
      if (count == 0) {
         expected = storedSequence;
         segment.firstRecordSequence = expected;
         if (haveRecordSequence && expected <= lastRecordSequence) {
            valid = false;
            break;
         }
      } else if (storedSequence != expected) {
         valid = false;
         break;
      }
      if (!telemetry_queue::decodeRecord(record, expected, timestamp, values)) {
         valid = false;
         break;
      }
      ++count;
      lastRecordSequence = expected;
      haveRecordSequence = true;
      ++expected;
   }
   size_t tail = file.size() - file.position();
   bool closed = false;
   if (valid && tail == SEGMENT_FOOTER_SIZE) {
      uint8_t footer[SEGMENT_FOOTER_SIZE];
      closed = readExact(file, footer, sizeof(footer)) && telemetry_queue::get32(footer) == FOOTER_MAGIC && telemetry_queue::get32(footer + 4) == count &&
               telemetry_queue::get32(footer + 8) == telemetry_queue::crc32(footer, 8);
      valid = closed;
   } else if (count == telemetry_queue::MAX_RECORDS_PER_SEGMENT && tail < SEGMENT_FOOTER_SIZE) {
      // Includes no footer and a power-loss-truncated footer.
      segment.recoverableTail = true;
   } else if (tail != 0 && count < telemetry_queue::MAX_RECORDS_PER_SEGMENT) {
      segment.recoverableTail = true;
   } else if (tail != 0 || count == telemetry_queue::MAX_RECORDS_PER_SEGMENT) {
      valid = false;
   }
   file.close();
   segment.count = count;
   segment.closed = closed;
   segment.valid = valid;
   return valid;
}

bool recoverQueue() {
   segments.clear();
   highestSegmentSequence = 0;
   Dir dir = LittleFS.openDir("/");
   while (dir.next()) {
      uint32_t sequence;
      if (!parseSegmentName(dir.fileName(), sequence))
         continue;
      if (sequence > highestSegmentSequence)
         highestSegmentSequence = sequence;
      if (segments.size() >= MAX_SEGMENTS) {
         Serial.println("Limite de segmentos excedido; recuperação interrompida.");
         return false;
      }
      SegmentInfo segment = { sequence, 0, String("/") + dir.fileName(), 0, false, false, false };
      segments.push_back(segment);
   }
   std::sort(segments.begin(), segments.end(), [](const SegmentInfo &a, const SegmentInfo &b) { return a.sequence < b.sequence; });
   if (highestSegmentSequence >= 99999999UL) {
      Serial.println("Sequências de segmento esgotadas; fila preservada.");
      return false;
   }
   nextSegmentSequence = highestSegmentSequence + 1;
   uint32_t lastRecord = 0;
   bool haveRecord = false;
   for (size_t i = 0; i < segments.size(); ++i) {
      if (i && segments[i - 1].sequence == segments[i].sequence) {
         Serial.println("Sequência de segmento duplicada; fila em quarentena lógica.");
         return false;
      }
      if (!inspectSegment(segments[i], lastRecord, haveRecord)) {
         Serial.print("Segmento inválido preservado: ");
         Serial.println(segments[i].path);
         return false;
      }
      if (segments[i].recoverableTail && i + 1 != segments.size()) {
         Serial.print("Cauda incompleta fora do segmento mais recente: ");
         Serial.println(segments[i].path);
         return false;
      }
      if (!segments[i].closed && i + 1 != segments.size()) {
         Serial.print("Segmento aberto não é o mais recente: ");
         Serial.println(segments[i].path);
         return false;
      }
   }
   // The first remaining record may follow segments removed by an earlier replay.
   if (haveRecord && lastRecord == UINT32_MAX) {
      Serial.println("Sequências de registro esgotadas; fila preservada.");
      return false;
   }
   nextRecordSequence = lastRecord + 1;
   if (!segments.empty() && segments.back().recoverableTail) {
      // ESP8266 LittleFS implements truncate for a writable file handle.
      File active = LittleFS.open(segments.back().path, "r+");
      const size_t validEnd = SEGMENT_HEADER_SIZE + segments.back().count * telemetry_queue::RECORD_SIZE;
      bool truncated = active && active.truncate(validEnd);
      if (!truncated) {
         if (active)
            active.close();
         Serial.println("Não foi possível remover a cauda parcial; fila permanece preservada.");
         return false;
      }
      active.flush();
      active.close();
      File verify = LittleFS.open(segments.back().path, "r");
      bool verified = verify && verify.size() == validEnd;
      if (verify)
         verify.close();
      if (!verified) {
         Serial.println("Tamanho após truncate inválido; fila permanece em quarentena.");
         return false;
      }
      segments.back().recoverableTail = false;
   }
   uint32_t segmentResume, recordResume;
   if (!initializeSequenceMeta(nextSegmentSequence, nextRecordSequence, segmentResume, recordResume))
      return false;
   if (segmentResume > 99999999UL || recordResume == UINT32_MAX)
      return false;
   if (!segments.empty() && !segments.back().closed) {
      if (!closeSegment(segments.back()))
         return false;
   }
   nextSegmentSequence = max(nextSegmentSequence, segmentResume);
   nextRecordSequence = max(nextRecordSequence, recordResume);
   replaySegment = 0;
   replayRecord = 0;
   queueReady = true;
   size_t total, used;
   if (getFilesystemSpace(total, used)) {
      Serial.printf("LittleFS total=%u usado=%u livre=%u\n", static_cast<unsigned>(total), static_cast<unsigned>(used), static_cast<unsigned>(total - used));
   }
   return true;
}

bool readQueuedRecord(const SegmentInfo &segment, uint16_t index, uint64_t &timestamp, telemetry_queue::Values &values) {
   File file = LittleFS.open(segment.path, "r");
   if (!file || !file.seek(SEGMENT_HEADER_SIZE + static_cast<size_t>(index) * telemetry_queue::RECORD_SIZE)) {
      if (file)
         file.close();
      return false;
   }
   uint8_t bytes[telemetry_queue::RECORD_SIZE];
   bool ok = readExact(file, bytes, sizeof(bytes)) && telemetry_queue::decodeRecord(bytes, telemetry_queue::recordSequence(bytes), timestamp, values) &&
             telemetry_queue::recordSequence(bytes) == segment.firstRecordSequence + index;
   file.close();
   return ok;
}

bool removeCompletedSegment(const SegmentInfo &segment) {
   if (!LittleFS.remove(segment.path)) {
      Serial.print("Falha ao remover segmento concluído: ");
      Serial.println(segment.path);
      return false;
   }
   return true;
}

#if ECOWITT_QUEUE_FS_TEST
const char *QUEUE_FS_TEST_STATE = "/q-fs-test.state";
const uint32_t QUEUE_FS_TEST_MAGIC = 0x54534651UL;
const size_t QUEUE_FS_TEST_STATE_SIZE = 20;
enum QueueFsTestPhase : uint32_t { QUEUE_FS_TEST_IDLE = 0, QUEUE_FS_TEST_EXPECT_SEGMENT = 1, QUEUE_FS_TEST_EXPECT_EMPTY = 2 };
struct QueueFsTestState {
   uint32_t phase;
   uint32_t segmentSequence;
   uint32_t firstRecordSequence;
};
struct QueueFsTestMetaSnapshot {
   uint32_t generation[2];
   uint32_t segmentLimit[2];
   uint32_t recordLimit[2];
   bool valid[2];
};
QueueFsTestState queueFsTestState = { QUEUE_FS_TEST_IDLE, 0, 0 };
bool queueFsTestStateValid = true;
QueueFsTestMetaSnapshot queueFsTestMetaBeforeRecovery = {};
bool queueFsTestMetaSnapshotValid = false;

bool writeQueueFsTestState(const QueueFsTestState &state) {
   uint8_t bytes[QUEUE_FS_TEST_STATE_SIZE] = {};
   telemetry_queue::put32(bytes, QUEUE_FS_TEST_MAGIC);
   telemetry_queue::put32(bytes + 4, state.phase);
   telemetry_queue::put32(bytes + 8, state.segmentSequence);
   telemetry_queue::put32(bytes + 12, state.firstRecordSequence);
   telemetry_queue::put32(bytes + 16, telemetry_queue::crc32(bytes, 16));
   File file = LittleFS.open(QUEUE_FS_TEST_STATE, "w");
   bool ok = file && writeExact(file, bytes, sizeof(bytes));
   if (file) {
      file.flush();
      file.close();
   }
   File verify = LittleFS.open(QUEUE_FS_TEST_STATE, "r");
   uint8_t check[QUEUE_FS_TEST_STATE_SIZE];
   bool valid = verify && verify.size() == sizeof(check) && readExact(verify, check, sizeof(check));
   if (verify)
      verify.close();
   if (!ok || !valid || memcmp(bytes, check, sizeof(bytes)) != 0)
      return false;
   queueFsTestState = state;
   return true;
}

bool loadQueueFsTestState() {
   if (!LittleFS.exists(QUEUE_FS_TEST_STATE))
      return true;
   File file = LittleFS.open(QUEUE_FS_TEST_STATE, "r");
   uint8_t bytes[QUEUE_FS_TEST_STATE_SIZE];
   bool valid = file && file.size() == sizeof(bytes) && readExact(file, bytes, sizeof(bytes));
   if (file)
      file.close();
   if (!valid || telemetry_queue::get32(bytes) != QUEUE_FS_TEST_MAGIC || telemetry_queue::get32(bytes + 16) != telemetry_queue::crc32(bytes, 16))
      return false;
   queueFsTestState.phase = telemetry_queue::get32(bytes + 4);
   queueFsTestState.segmentSequence = telemetry_queue::get32(bytes + 8);
   queueFsTestState.firstRecordSequence = telemetry_queue::get32(bytes + 12);
   return queueFsTestState.phase <= QUEUE_FS_TEST_EXPECT_EMPTY;
}

bool queueFsTestSegmentExists() {
   Dir dir = LittleFS.openDir("/");
   while (dir.next()) {
      uint32_t sequence;
      if (parseSegmentName(dir.fileName(), sequence))
         return true;
   }
   return false;
}

bool queueIsEmptyForTest() { return segments.empty() && !queueFsTestSegmentExists() && !LittleFS.exists(PENDING_TELEMETRY_FILE); }

bool verifyTestRecords(const SegmentInfo &segment, uint32_t firstRecord) {
   if (!segment.valid || !segment.closed || segment.count != 3 || segment.firstRecordSequence != firstRecord || nextRecordSequence <= firstRecord + 2)
      return false;
   for (uint16_t i = 0; i < 3; ++i) {
      uint64_t timestamp;
      telemetry_queue::Values values;
      if (!readQueuedRecord(segment, i, timestamp, values) || timestamp != 1700000000000ULL + (i + 1) * 1000 || values.value[0] != 21.5f + i + 1 ||
          values.value[2] != 57.0f)
         return false;
   }
   return true;
}

bool printQueueStorageMetrics() {
   size_t totalBytes, usedBytes;
   if (!getFilesystemSpace(totalBytes, usedBytes) || segments.empty()) {
      Serial.println("QUEUE: medição indisponível (LittleFS/segmentos).");
      return false;
   }

   uint32_t recordCount = 0;
   size_t queueBytes = 0;
   for (const auto &segment : segments) {
      File file = LittleFS.open(segment.path, "r");
      if (!file) {
         Serial.println("QUEUE: medição indisponível (falha ao abrir segmento).");
         return false;
      }
      queueBytes += file.size();
      file.close();
      recordCount += segment.count;
   }
   if (!recordCount || usedBytes < queueBytes || totalBytes <= usedBytes - queueBytes + FILESYSTEM_SAFETY_MARGIN) {
      Serial.println("QUEUE: medição indisponível (capacidade útil insuficiente).");
      return false;
   }

   const double bytesPerRecord = static_cast<double>(queueBytes) / recordCount;
   const double recordsPerMb = 1000000.0 / bytesPerRecord;
   // Preserve current non-queue filesystem usage and the queue's existing
   // safety margin when estimating the space available to future queue data.
   const size_t queueCapacityBytes = totalBytes - (usedBytes - queueBytes) - FILESYSTEM_SAFETY_MARGIN;
   const double estimatedRecords = queueCapacityBytes / bytesPerRecord;
   const double estimatedHours = estimatedRecords / 60.0;
   const double estimatedDays = estimatedHours / 24.0;

   Serial.printf("QUEUE: %lu registros\n", static_cast<unsigned long>(recordCount));
   Serial.printf("QUEUE: %lu segmentos\n", static_cast<unsigned long>(segments.size()));
   Serial.printf("QUEUE: %lu bytes\n", static_cast<unsigned long>(queueBytes));
   Serial.printf("QUEUE: %.1f bytes/registro\n", bytesPerRecord);
   Serial.printf("QUEUE: ~%.0f registros/MB\n", recordsPerMb);
   Serial.printf("QUEUE: ~%.0f horas @ 1 registro/min\n", estimatedHours);
   Serial.printf("QUEUE: ~%.2f dias @ 1 registro/min\n", estimatedDays);
   Serial.printf("QUEUE: capacidade estimada=%lu bytes (LittleFS útil menos uso não-fila e margem de %lu bytes)\n",
                 static_cast<unsigned long>(queueCapacityBytes),
                 static_cast<unsigned long>(FILESYSTEM_SAFETY_MARGIN));
   return true;
}

bool captureSequenceMetadataBeforeRecovery() {
   queueFsTestMetaSnapshotValid = false;
   for (int slot = 0; slot < 2; ++slot) {
      queueFsTestMetaBeforeRecovery.valid[slot] =
          LittleFS.exists(SEQUENCE_META_FILES[slot]) && readSequenceMeta(slot,
                                                                         queueFsTestMetaBeforeRecovery.generation[slot],
                                                                         queueFsTestMetaBeforeRecovery.segmentLimit[slot],
                                                                         queueFsTestMetaBeforeRecovery.recordLimit[slot]);
   }
   queueFsTestMetaSnapshotValid = queueFsTestMetaBeforeRecovery.valid[0] && queueFsTestMetaBeforeRecovery.valid[1];
   return queueFsTestMetaSnapshotValid;
}

bool verifyRecoveredSequenceMetadata(uint32_t previousSegment, uint32_t previousRecord, uint32_t &expectedSegment, uint32_t &expectedRecord) {
   if (!queueFsTestMetaSnapshotValid || sequenceMetaSlot < 0 || sequenceMetaSlot > 1)
      return false;

   // Recovery writes its reservation to the opposite slot. The still-active
   // slot after recovery therefore identifies the slot selected beforehand.
   const int selectedSlot = 1 - sequenceMetaSlot;
   const uint32_t selectedGeneration = queueFsTestMetaBeforeRecovery.generation[selectedSlot];
   const uint32_t selectedSegmentLimit = queueFsTestMetaBeforeRecovery.segmentLimit[selectedSlot];
   const uint32_t selectedRecordLimit = queueFsTestMetaBeforeRecovery.recordLimit[selectedSlot];
   const uint32_t otherGeneration = queueFsTestMetaBeforeRecovery.generation[sequenceMetaSlot];
   const bool selectedWasLatest = selectedSlot == 1
                                      ? (!queueFsTestMetaBeforeRecovery.valid[0] || static_cast<int32_t>(selectedGeneration - otherGeneration) > 0)
                                      : (!queueFsTestMetaSnapshotValid || static_cast<int32_t>(otherGeneration - selectedGeneration) <= 0);

   if (!queueFsTestMetaBeforeRecovery.valid[selectedSlot] || !selectedWasLatest || sequenceMetaGeneration != selectedGeneration + 1 ||
       reservedSegmentLimit != selectedSegmentLimit + SEGMENT_SEQUENCE_RESERVATION ||
       reservedRecordLimit != selectedRecordLimit + RECORD_SEQUENCE_RESERVATION || nextSegmentSequence != selectedSegmentLimit ||
       nextRecordSequence != selectedRecordLimit || nextSegmentSequence <= previousSegment || nextRecordSequence <= previousRecord)
      return false;

   expectedSegment = selectedSegmentLimit;
   expectedRecord = selectedRecordLimit;
   return true;
}

bool startQueueFsRebootTest() {
   if (!queueFsTestStateValid || queueFsTestState.phase != QUEUE_FS_TEST_IDLE || !queueIsEmptyForTest()) {
      Serial.println("TEST ABORTADO: fase inicial exige fila de teste vazia.");
      return false;
   }
   // Exercise both alternating high-water slots even for this short test.
   if (!reserveSequenceRanges(nextSegmentSequence, nextRecordSequence) || !reserveSequenceRanges(nextSegmentSequence, nextRecordSequence))
      return false;
   const uint32_t firstSegment = nextSegmentSequence;
   const uint32_t firstRecord = nextRecordSequence;
   WeatherData sample{};
   sample.collectedAt = 1700000000000ULL;
   sample.temperature_out = 21.5f;
   sample.humidity_out = 57.0f;
   for (uint8_t i = 0; i < 3; ++i) {
      sample.collectedAt += 1000;
      sample.temperature_out += 1.0f;
      if (!appendWeather(sample))
         return false;
   }
   if (segments.size() != 1 || segments[0].sequence != firstSegment || segments[0].firstRecordSequence != firstRecord || !closeSegment(segments[0]))
      return false;
   if (!printQueueStorageMetrics())
      return false;
   QueueFsTestState state = { QUEUE_FS_TEST_EXPECT_SEGMENT, firstSegment, firstRecord };
   if (!writeQueueFsTestState(state))
      return false;
   Serial.println("TEST: segmento com footer e 3 registros persistido; não removido.");
   Serial.println("TEST PRONTO PARA REBOOT FÍSICO. Envie 'r' e pressione RESET no ESP8266.");
   return true;
}

bool handleQueueFsTestBoot() {
   if (!queueFsTestStateValid)
      return false;
   if (queueFsTestState.phase == QUEUE_FS_TEST_IDLE)
      return true;
   if (queueFsTestState.phase == QUEUE_FS_TEST_EXPECT_SEGMENT) {
      if (segments.size() != 1 || segments[0].sequence != queueFsTestState.segmentSequence ||
          !verifyTestRecords(segments[0], queueFsTestState.firstRecordSequence))
         return false;
      Serial.println("TEST: reboot físico confirmado; recoverQueue encontrou segmento e sequências íntegros.");
      if (!removeCompletedSegment(segments[0]))
         return false;
      segments.clear();
      if (!queueIsEmptyForTest())
         return false;
      QueueFsTestState state = { QUEUE_FS_TEST_EXPECT_EMPTY, queueFsTestState.segmentSequence, queueFsTestState.firstRecordSequence };
      if (!writeQueueFsTestState(state))
         return false;
      Serial.println("TEST: segmento removido; fila vazia confirmada.");
      Serial.println("TEST PRONTO PARA SEGUNDO REBOOT FÍSICO. Envie 'r' e pressione RESET.");
      return true;
   }
   if (queueFsTestState.phase == QUEUE_FS_TEST_EXPECT_EMPTY) {
      uint32_t expectedSegment, expectedRecord;
      if (!queueIsEmptyForTest() ||
          !verifyRecoveredSequenceMetadata(queueFsTestState.segmentSequence, queueFsTestState.firstRecordSequence + 3, expectedSegment, expectedRecord))
         return false;
      Serial.printf("TEST: fila vazia; slot A/B selecionado=%c, geração=%lu, limites segmento=%lu registro=%lu; próximos recuperados=%lu/%lu.\n",
                    sequenceMetaSlot == 0 ? 'B' : 'A',
                    static_cast<unsigned long>(queueFsTestMetaBeforeRecovery.generation[1 - sequenceMetaSlot]),
                    static_cast<unsigned long>(expectedSegment),
                    static_cast<unsigned long>(expectedRecord),
                    static_cast<unsigned long>(nextSegmentSequence),
                    static_cast<unsigned long>(nextRecordSequence));
      WeatherData sample{};
      sample.collectedAt = 1700000010000ULL;
      sample.temperature_out = 42.0f;
      if (!appendWeather(sample) || segments.size() != 1 || segments[0].sequence != expectedSegment || segments[0].firstRecordSequence != expectedRecord ||
          !closeSegment(segments[0]))
         return false;
      const uint32_t previousSegment = queueFsTestState.segmentSequence;
      const uint32_t previousRecord = queueFsTestState.firstRecordSequence;
      uint64_t timestamp;
      telemetry_queue::Values values;
      if (!readQueuedRecord(segments[0], 0, timestamp, values) || timestamp != sample.collectedAt || values.value[0] != sample.temperature_out)
         return false;
      const uint32_t newSegment = segments[0].sequence;
      const uint32_t newRecord = segments[0].firstRecordSequence;
      if (!removeCompletedSegment(segments[0]))
         return false;
      segments.clear();
      if (!queueIsEmptyForTest() || !LittleFS.remove(QUEUE_FS_TEST_STATE))
         return false;
      queueFsTestState.phase = QUEUE_FS_TEST_IDLE;
      Serial.printf("RESULTADO: PASS; segmento %lu -> %lu, registro %lu -> %lu\n",
                    static_cast<unsigned long>(previousSegment),
                    static_cast<unsigned long>(newSegment),
                    static_cast<unsigned long>(previousRecord),
                    static_cast<unsigned long>(newRecord));
   }
   return true;
}
#endif

bool processLegacyBatch(size_t &budget) {
   if (!LittleFS.exists(PENDING_TELEMETRY_FILE))
      return true;
   File file = LittleFS.open(PENDING_TELEMETRY_FILE, "r");
   if (!file)
      return false;
   if (legacyPosition > file.size()) {
      // The legacy file may have grown while new samples were being appended.
      file.close();
      legacyPosition = 0;
      return false;
   }
   if (!file.seek(legacyPosition)) {
      file.close();
      return false;
   }
   const unsigned long started = millis();
   bool reachedEnd = true;
   while (budget && file.available() && millis() - started < REPLAY_BUDGET_MS) {
      const size_t recordStart = file.position();
      String record = file.readStringUntil('\n');
      const size_t recordEnd = file.position();
      record.trim();
      if (!record.length()) {
         legacyPosition = recordEnd;
         continue;
      }
      JsonDocument doc;
      if (deserializeJson(doc, record) || !doc["ts"].is<uint64_t>() || !doc["values"].is<JsonObject>()) {
         Serial.println("Linha JSONL inválida; arquivo original preservado e replay bloqueado.");
         file.close();
         return false;
      }
      uint64_t timestamp = doc["ts"].as<uint64_t>();
      if (!publishPayload(record, timestamp)) {
         file.seek(recordStart);
         legacyPosition = recordStart;
         reachedEnd = false;
         break;
      }
      // Registro legado publicado; a referência passa a refletir seus valores
      // para que o replay binário seguinte compare com o estado correto.
      updatePublishedStateFromJson(doc["values"]);
      legacyPosition = recordEnd;
      --budget;
   }
   bool drained = reachedEnd && !file.available() && legacyPosition == file.size() && budget > 0;
   file.close();
   if (drained) {
      if (LittleFS.remove(PENDING_TELEMETRY_FILE)) {
         legacyPosition = 0;
      } else {
         Serial.println("Falha ao remover fila JSONL legada drenada.");
         return false;
      }
   }
   return true;
}

void publishPendingTelemetry() {
   if (!queueReady || !mqtt.connected())
      return;
   // JSONL has absolute replay priority. Any invalid or failed line blocks
   // binary replay, but does not prevent appendWeather() from queuing samples.
   if (LittleFS.exists(PENDING_TELEMETRY_FILE)) {
      size_t budget = REPLAY_MAX_RECORDS;
      processLegacyBatch(budget);
      return;
   }
   const unsigned long started = millis();
   size_t budget = REPLAY_MAX_RECORDS;

   while (budget && replaySegment < static_cast<int>(segments.size()) && millis() - started < REPLAY_BUDGET_MS) {
      SegmentInfo &segment = segments[replaySegment];
      if (!segment.valid)
         return;
      if (replayRecord >= segment.count) {
         if (segment.closed) {
            if (!removeCompletedSegment(segment))
               return;
            segments.erase(segments.begin() + replaySegment);
            replayRecord = 0;
            continue;
         }
         if (!closeSegment(segment))
            return;
         segment.recoverableTail = false;
         continue;
      }
      uint64_t timestamp;
      telemetry_queue::Values values;
      if (!readQueuedRecord(segment, replayRecord, timestamp, values)) {
         Serial.println("Falha de integridade durante replay; segmento preservado.");
         return;
      }
      // Publica apenas as diferenças em relação ao último estado publicado. O
      // last_alive e o sensor_faults nunca entram na reprodução histórica.
      const uint32_t changed = telemetry_diff::changedFieldMask(values.value, publishedState.value, haveBaseline);
      if (changed != 0) {
         String payload;
         buildIncrementalPayload(values, timestamp, changed, false, false, payload);
         if (!publishPayload(payload, timestamp))
            return;
         publishedState = values;
         haveBaseline = true;
      }
      ++replayRecord;
      --budget;
   }

   if (replaySegment < static_cast<int>(segments.size())) {
      SegmentInfo &segment = segments[replaySegment];
      if (replayRecord == segment.count && segment.closed && removeCompletedSegment(segment)) {
         segments.erase(segments.begin() + replaySegment);
         replayRecord = 0;
      }
   }
}

} // namespace

bool publishPayload(const String &payload, uint64_t collectedAt) {
   if (!mqtt.connected())
      return false;

   Serial.print("MQTT -> ");
   Serial.println(payload);

   bool result = mqtt.publish(TB_TOPIC, payload.c_str(), payload.length());

   if (result) {
      Serial.print("Telemetria coletada às ");
      Serial.print(formatTimestamp(collectedAt));
      Serial.print(" publicada às ");
      Serial.println(formatTimestamp(currentTimestampMs()));
   } else {
      Serial.print("Falha ao publicar. MQTT state = ");
      Serial.println(mqtt.state());
   }

   return result;
}

// Atualiza a referência a partir de um objeto "values" já publicado (usado no
// JSONL legado). Chaves ausentes passam a valer NAN.
void updatePublishedStateFromJson(JsonVariantConst values) {
   for (uint8_t i = 0; i < telemetry_diff::FIELD_COUNT; ++i) {
      JsonVariantConst field = values[FIELD_KEYS[i]];
      if (field.is<const char *>())
         publishedState.value[i] = telemetry_diff::parseNumeric(field.as<const char *>());
      else if (field.is<float>() || field.is<double>() || field.is<int>())
         publishedState.value[i] = telemetry_diff::finiteFloat(field.as<double>());
      else
         publishedState.value[i] = NAN;
   }
   haveBaseline = true;
}

// Publica os indicadores de estado atual (last_alive e, se pendente,
// sensor_faults). Nunca é enfileirado nem reproduzido a partir do histórico.
bool publishStateTelemetry(uint64_t collectedAt) {
   JsonDocument doc;
   JsonObject out = doc["values"].to<JsonObject>();
   doc["ts"] = collectedAt;
   out["last_alive"] = collectedAt;
   if (sensorFaultsDirty)
      out["sensor_faults"] = sensorFaults;

   String payload;
   serializeJson(doc, payload);

   if (!publishPayload(payload, collectedAt))
      return false;

   if (sensorFaultsDirty)
      sensorFaultsDirty = false;
   return true;
}

// Monta o payload de estado atual do sensor de raios: apenas os campos do
// `fieldMask` alterados. Não inclui last_alive/sensor_faults (comportamento
// deles inalterado) nem entra na fila meteorológica.
void makeLightningStatePayload(const lightning::Observation &obs, uint32_t fieldMask, uint64_t collectedAt,
                               String &payload) {
   JsonDocument doc;
   JsonObject out = doc["values"].to<JsonObject>();
   doc["ts"] = collectedAt;

   if ((fieldMask & lightning::FIELD_DISTANCE) != 0 && obs.hasDistance)
      out["lightning_distance_km"] = obs.distanceKm;
   if ((fieldMask & lightning::FIELD_LAST_STRIKE) != 0 && obs.hasDate)
      out["lightning_last_strike"] = obs.date;
   if ((fieldMask & lightning::FIELD_COUNT) != 0 && obs.hasCount)
      out["lightning_count_today"] = obs.count;
   if ((fieldMask & lightning::FIELD_BATTERY) != 0 && obs.hasBattery)
      out["lightning_battery"] = obs.battery;

   payload = "";
   serializeJson(doc, payload);
}

// Monta o payload de um evento histórico de descarga. O `ts` é o horário de
// detecção pelo ESP (nunca derivado da data ISO sem fuso); o horário da
// descarga vai verbatim em lightning_last_strike.
void makeLightningEventPayload(const lightning::EventRecord &event, String &payload) {
   JsonDocument doc;
   JsonObject out = doc["values"].to<JsonObject>();
   doc["ts"] = event.detectedAtMs != 0 ? event.detectedAtMs : currentTimestampMs();

   out["lightning_last_strike"] = event.date;
   if (event.hasDistance)
      out["lightning_distance_km"] = event.distanceKm;
   if (event.hasCount)
      out["lightning_count_today"] = event.count;

   payload = "";
   serializeJson(doc, payload);
}

// Processa uma observação de raios da coleta atual:
//   1. marca (claim) uma nova descarga, se a data mudou -- o evento fica
//      persistido antes de qualquer tentativa de publicação;
//   2. publica somente os campos alterados do estado atual; a referência
//      em RAM só avança quando mqtt.publish() aceita, e o snapshot
//      persistido só é avançado junto com o claim (durável);
//   3. se o MQTT estiver indisponível, eventos pendentes são replayados
//      depois da publicação do estado, em ordem cronológica, e removidos
//      somente após publish() aceitar (ackPending).
// Replay histórico e publicação do estado atual são fluxos separados:
// o replay nunca ecoa estado antigo como se fosse atual.
void processLightning(const LightningData &lightningData, uint64_t collectedAt) {
   if (!lightningReady || !lightningData.observation.present)
      return;

   const lightning::Observation &obs = lightningData.observation;

   // 1) Nova ocorrência (identidade = mudança de `date`).
   if (obs.hasDate && lightningStore.isNewStrike(obs.date)) {
      lightning::EventRecord event;
      strncpy(event.date, obs.date, lightning::MAX_DATE_LEN - 1);
      event.date[lightning::MAX_DATE_LEN - 1] = '\0';
      event.hasDistance = obs.hasDistance;
      event.distanceKm = obs.distanceKm;
      event.hasCount = obs.hasCount;
      event.count = obs.count;
      event.detectedAtMs = collectedAt;

      if (!lightningStore.claimStrike(event, collectedAt)) {
         Serial.println("Raios: falha ao persistir evento de descarga; mantido pendente em RAM/log.");
      } else {
         Serial.print("Raios: nova descarga detectada em ");
         Serial.println(event.date);
      }
   }

   // 2) Publicação incremental do estado atual (somente campos alterados).
   //    A referência em RAM só avança após publish() aceitar; o snapshot
   //    persistido (incl. lastClaimedDate) só é avançado junto, de forma
   //    durável, para que um reboot não re-publique nem re-registre o estado.
   const uint32_t changed = lightning::changedFieldMask(obs, lightningPublishedState, haveLightningBaseline);
   if (changed != 0) {
      String payload;
      makeLightningStatePayload(obs, changed, collectedAt, payload);
      if (publishPayload(payload, collectedAt)) {
         lightning::SnapshotRecord merged = lightningPublishedState;
         lightning::mergeIntoSnapshot(obs, merged);
         lightningPublishedState = merged;
         haveLightningBaseline = true;
         if (!lightningStore.commitSnapshot(merged, collectedAt)) {
            // Publicado mas não persistido: após reboot a fotografia
            // inicial republica o estado (sem duplicar eventos).
            Serial.println("Raios: estado publicado; falha ao persistir snapshot (republicação inicial após reboot).");
         }
      } else {
         Serial.println("Raios: publicação do estado falhou; payload será reconstruído na próxima coleta.");
      }
   }

   // 3) Replay cronológico dos pendentes já existentes (o evento recém-
   //    criado, se saiu no payload de estado acima, é reconhecido sem
   //    republicação histórica; ver publishPendingLightning).
   publishPendingLightning();
}

void publishPendingLightning() {
   if (!lightningReady)
      return;

   while (lightningStore.pendingCount() > 0) {
      const lightning::EventRecord event = lightningStore.pending(0);

      // Flash guard: um evento cuja descarga já foi publicada como estado
      // atual (lightning_last_strike == date da última observação aceita)
      // não é republicado como histórico -- o mesmo payload com `ts` de
      // detecção original. Isso só vale para a descarga mais nova.
      const bool isCurrentStrike =
          haveLightningBaseline && lightningPublishedState.hasDate &&
          strcmp(lightningPublishedState.date, event.date) == 0;
      if (isCurrentStrike) {
         if (!lightningStore.ackPending(currentTimestampMs())) {
            Serial.println("Raios: ACK do evento atual falhou; pendência mantida.");
            return;
         }
         continue;
      }

      String payload;
      makeLightningEventPayload(event, payload);
      if (!publishPayload(payload, event.detectedAtMs))
         return;
      if (!lightningStore.ackPending(currentTimestampMs())) {
         Serial.println("Raios: evento publicado mas ACK persistido falhou; replay pode repetir após reboot.");
         return;
      }
   }
}

// Atualiza os contadores de falha com a amostra coletada. Só deve ser chamado
// quando a resposta do GW3000 trouxe dados para análise (coleta válida).
void refreshSensorFaults(const telemetry_queue::Values &values) {
   const uint32_t mask = telemetry_diff::updateSensorFaults(sensorConsecutiveInvalid, sensorFault, values.value,
                                                            SENSOR_MONITOR_MASK, SENSOR_FAULT_CONSECUTIVE_COLLECTIONS);
   if (mask != sensorFaults) {
      sensorFaults = mask;
      sensorFaultsDirty = true;
      Serial.print("sensor_faults = ");
      Serial.println(sensorFaults);
   }
}

bool savePendingPayload(const String &payload) {
   JsonDocument doc;
   if (deserializeJson(doc, payload) || !doc["ts"].is<uint64_t>() || !doc["values"].is<JsonObject>()) {
      Serial.println("Payload não pode ser codificado na fila binária.");
      return false;
   }
   WeatherData data{};
   JsonObject values = doc["values"].as<JsonObject>();
   float decoded[telemetry_diff::FIELD_COUNT];
   for (uint8_t i = 0; i < telemetry_diff::FIELD_COUNT; ++i) {
      JsonVariantConst field = values[FIELD_KEYS[i]];
      // Ausente ou invalidado: campo inexistente e JSON null são ambos nulos
      // (ArduinoJson serializa NaN como null).
      if (field.isNull())
         decoded[i] = NAN;
      else if (field.is<float>() || field.is<double>() || field.is<int>())
         decoded[i] = telemetry_diff::finiteFloat(field.as<double>());
      else
         return false;
   }
   telemetry_queue::Values fields;
   memcpy(fields.value, decoded, sizeof(decoded));
   data = valuesWeather(fields, doc["ts"].as<uint64_t>());
   bool saved = appendWeather(data);
   if (!saved)
      Serial.println("Falha ao persistir telemetria; amostra não foi enfileirada.");
   return saved;
}

bool publishWeather(const WeatherData &d, const telemetry_queue::Values &current) {
   if (d.collectedAt == 0) {
      Serial.println("Sem timestamp do GW3000 ou NTP; telemetria não será enviada.");
      return false;
   }

   const uint32_t changed = telemetry_diff::changedFieldMask(current.value, publishedState.value, haveBaseline);

   // Com histórico pendente a amostra completa é enfileirada para preservar a
   // ordem; apenas os indicadores de estado atual são publicados agora.
   if (LittleFS.exists(PENDING_TELEMETRY_FILE) || !segments.empty()) {
      publishStateTelemetry(d.collectedAt);
      String payload;
      makeTelemetryPayload(d, d.collectedAt, payload);
      return savePendingPayload(payload);
   }

   // Sem alterações meteorológicas: publica apenas o estado atual.
   if (changed == 0)
      return publishStateTelemetry(d.collectedAt);

   String payload;
   buildIncrementalPayload(current, d.collectedAt, changed, true, sensorFaultsDirty, payload);
   if (publishPayload(payload, d.collectedAt)) {
      publishedState = current;
      haveBaseline = true;
      if (sensorFaultsDirty)
         sensorFaultsDirty = false;
      return true;
   }

   // Falha de publicação: preserva a amostra completa na fila offline.
   String pending;
   makeTelemetryPayload(d, d.collectedAt, pending);
   return savePendingPayload(pending);
}

// ============================================================
// SETUP
// ============================================================

void setup() {
   Serial.begin(115200);
   delay(1000);

   Serial.println();
   Serial.println("================================");
   Serial.println("        Ecowitt2TB V2");
   Serial.println("================================");

   // Estado de publicação incremental e diagnóstico reconstruídos no boot.
   haveBaseline = false;
   telemetry_diff::resetSensorFaults(sensorConsecutiveInvalid, sensorFault);
   sensorFaults = 0;
   sensorFaultsDirty = true;

   LittleFSConfig fsConfig(false);
   LittleFS.setConfig(fsConfig);
   if (!LittleFS.begin()) {
      Serial.println("Falha ao montar LittleFS.");
   }
#if ECOWITT_QUEUE_FS_TEST
   else {
      queueReady = false;
      queueFsTestStateValid = loadQueueFsTestState();
      if (!queueFsTestStateValid) {
         Serial.println("TEST: marcador de fase inválido; não alterando arquivos da fila.");
      } else if (queueFsTestState.phase == QUEUE_FS_TEST_EXPECT_EMPTY && !captureSequenceMetadataBeforeRecovery()) {
         Serial.println("TEST: A/B inválidos antes da recuperação da fila vazia.");
      } else if (!recoverQueue()) {
         Serial.println("TEST: recoverQueue falhou; dados preservados.");
      } else if (!handleQueueFsTestBoot()) {
         Serial.println("RESULTADO: FAIL na verificação deste boot; dados preservados.");
      } else if (queueFsTestState.phase == QUEUE_FS_TEST_IDLE) {
         Serial.println("Fila recuperada pelo fluxo normal; inicie com 't' em LittleFS de teste vazio.");
      }
   }
#else
   else if (!recoverQueue()) {
      Serial.println("Fila não recuperada; arquivos preservados e novos appends desativados.");
   }
#endif

   // Recuperação do log do sensor de raios (independente da fila
   // meteorológica). No modo de teste de FS da fila, o log de raios não é
   // tocado: esse firmware retorna antes do loop normal.
   lightningReady = false;
   haveLightningBaseline = false;
   if (LittleFS.begin() == false) {
      Serial.println("Raios: LittleFS indisponível; módulo desativado neste boot.");
   } else if (lightningStore.load()) {
      lightningReady = true;
      Serial.printf("Raios: log recuperado; pendentes=%lu snapshot=%s\n",
                    static_cast<unsigned long>(lightningStore.pendingCount()),
                    lightningStore.haveSnapshot() ? "sim" : "não");
   } else {
      Serial.println("Raios: log não recuperado; arquivo preservado e módulo desativado neste boot.");
   }

#if ECOWITT_QUEUE_FS_TEST
   Serial.println("Modo de teste LittleFS ativo, sem Wi-Fi/MQTT.");
   Serial.println("Envie 't' para iniciar (somente LittleFS vazio); 'r' confirma que vai pressionar RESET.");
   return;
#endif

   // --------------------------------------------------------
   // Wi-Fi
   // --------------------------------------------------------

   connectWiFi();

   // O modem-sleep do ESP8266 causa recusas/timeouts intermitentes em conexões
   // HTTP locais; desativado porque o dispositivo é alimentado pela rede.
   WiFi.setSleepMode(WIFI_NONE_SLEEP);

   configTime(UTC_OFFSET_SECONDS, 0, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
   Serial.println("Sincronização NTP iniciada.");

   // --------------------------------------------------------
   // MQTT
   // --------------------------------------------------------

   secureClient.setInsecure();

   // O padrão do BearSSL pede um buffer RX de 16 KB contíguos no heap
   // (setBufferSizes(16384, 512)). Com o módulo de raios consumindo DRAM
   // permanente, o maior bloco livre pode ficar abaixo disso e o handshake
   // TLS falha antes do TCP (PubSubClient estado -2). 1024 B via MFLN são
   // mais que suficientes para MQTT (maior payload atual ~600 B) e reduzem
   // a exigência de bloco contíguo para ~1 KB + contexto.
   secureClient.setBufferSizes(1024, 512);

   mqtt.setServer(TB_HOST, TB_PORT);

   // Payload V2 ultrapassa o buffer padrão do PubSubClient
   mqtt.setBufferSize(1024);

   connectMQTT();
}

// ============================================================
// LOOP
// ============================================================

void loop() {
#if ECOWITT_QUEUE_FS_TEST
   if (Serial.available()) {
      const int command = Serial.read();
      if (command == 't' || command == 'T') {
         const bool passed = startQueueFsRebootTest();
         if (!passed)
            Serial.println("RESULTADO: FAIL ao preparar segmento.");
      } else if (command == 'r' || command == 'R') {
         if (queueFsTestState.phase == QUEUE_FS_TEST_IDLE) {
            Serial.println("Nenhum reboot está pendente.");
         } else if (queueFsTestState.phase == QUEUE_FS_TEST_EXPECT_SEGMENT && segments.size() == 1 && segments[0].closed) {
            Serial.println("AÇÃO EXPLÍCITA CONFIRMADA: pressione agora o botão RESET do ESP8266.");
         } else if (queueFsTestState.phase == QUEUE_FS_TEST_EXPECT_EMPTY && queueIsEmptyForTest()) {
            Serial.println("AÇÃO EXPLÍCITA CONFIRMADA: pressione agora o botão RESET do ESP8266.");
         } else {
            Serial.println("Reboot ainda não liberado: conclua/verifique a fase atual primeiro.");
         }
      }
   }
   delay(10);
   return;
#endif

   if (WiFi.status() != WL_CONNECTED) {
      connectWiFi();
   }

   if (!mqtt.connected()) {
      connectMQTT();
   }

   mqtt.loop();

   static bool clockReported = false;
   if (isClockSynchronized() && !clockReported) {
      clockReported = true;
      Serial.print("Relógio NTP sincronizado: ");
      Serial.println(formatTimestamp(currentTimestampMs()));
   }

   // Envia primeiro as amostras antigas, preservando a ordem da fila.
   publishPendingTelemetry();
   // Eventos de raios pendentes (descobertos após indisponibilidade MQTT):
   // replay cronológico independente -- nunca entram na fila meteorológica.
   publishPendingLightning();

   static unsigned long lastUpload = 0;

   if (millis() - lastUpload >= UPLOAD_INTERVAL || lastUpload == 0) {
      lastUpload = millis();

      WeatherData data;
      LightningData lightningData;

      if (readEcowitt(data, lightningData)) {
         printWeatherData(data);
         printLightningData(lightningData);

         const telemetry_queue::Values current = weatherValues(data);
         const bool validCollection = data.collectedAt != 0 && telemetry_diff::hasValidCore(current.value, LAST_ALIVE_CORE_MASK);

         if (validCollection) {
            refreshSensorFaults(current);
            publishWeather(data, current);
         } else {
            // Falha HTTP/JSON ou coleta sem campos centrais: não atualiza o
            // last_alive nem os contadores individuais de sensores.
            Serial.println("Coleta sem dados válidos; last_alive não será atualizado.");
         }

         // Sensor de raios independente: processado apenas com coleta válida
         // e timestamp utilizável; publicação/estado próprios, sem tocar na
         // telemetria meteorológica, em last_alive ou em sensor_faults.
         if (data.collectedAt != 0) {
            processLightning(lightningData, data.collectedAt);
         }
      } else {
         Serial.println("Falha na leitura do GW3000.");
      }
   }

   delay(100);
}
