#pragma once

#include "secrets.h"

// ---------- Wi-Fi ----------
#define WIFI_SSID       "DispIoT"

// ---------- Ecowitt GW3000 ----------
#define ECOWITT_HOST    "192.168.71.50"
#define ECOWITT_PORT    80

// ---------- ThingsBoard ----------
#define TB_HOST         "mqtt.datalog.top"
#define TB_PORT         8883

#define TB_CLIENT_ID    "GW3000-D4E9F4F53A47"
#define TB_USERNAME     "ecowitt-gw3000"

#define TB_TOPIC        "v1/devices/me/telemetry"

// ---------- Coleta ----------
#define UPLOAD_INTERVAL 60000UL

// ---------- Fila local ----------
// Intervalo entre tentativas MQTT; a leitura do gateway continua mesmo sem Internet.
#define MQTT_RETRY_INTERVAL 10000UL

// ---------- Relógio NTP ----------
#define NTP_SERVER_1 "time.cloudflare.com"
#define NTP_SERVER_2 "time.google.com"
#define NTP_SERVER_3 "pool.ntp.org"
#define UTC_OFFSET_SECONDS (-3 * 3600) // Horário de Brasília (UTC-3)

// ---------- Diagnóstico de sensores ----------
// Máscara dos campos monitorados quanto à validade (bit i = campo i na ordem
// de weatherValues() em src/main.cpp):
//   bit  0 temperature_out        common_list 0x02
//   bit  1 feels_like_out         common_list "3" (derivado)
//   bit  2 humidity_out           common_list 0x07
//   bit  3 dew_point_out          common_list 0x03 (derivado)
//   bit  4 pressure_relative      wh25[0].rel
//   bit  5 wind_speed             common_list 0x0B
//   bit  6 wind_gust              common_list 0x0C
//   bit  7 wind_direction         common_list 0x0A
//   bit  8 wind_direction_10min   common_list 0x6D
//   bit  9 solar_radiation        common_list 0x15
//   bit 10 temperature_in         wh25[0].intemp
//   bit 11 humidity_in            wh25[0].inhumi
//   bit 12 rain_rate              rain[] 0x0E
//   bit 13 rain_event             rain[] 0x0D
//   bit 14 rain_hour              rain[] 0x7D
//   bit 15 rain_day               rain[] 0x10
//   bit 16 rain_week              rain[] 0x11
//   bit 17 rain_month             rain[] 0x12
//   bit 18 rain_year              rain[] 0x13
//   bit 19 rain_total             rain[] 0x14
//   bit 20 wh40h_battery_voltage  rain[] item 0x13 .voltage
//   bit 21 ws90_battery_voltage   piezoRain[] item 0x13 .voltage
//
// Habilite um bit somente após confirmar, numa resposta real de
// /get_livedata_info, que o campo correspondente está presente quando o sensor
// funciona. Campos de sensores/recursos que podem legitimamente faltar na
// instalação (wh25 interno, radiação solar, tensões de bateria) permanecem
// desabilitados até confirmação, para não gerar alarmes permanentes.
#define SENSOR_MONITOR_MASK 0x0FF0EDUL

// Número de coletas consecutivas inválidas para declarar falha (5 ~ 5 min).
// Deve ser <= 255.
#define SENSOR_FAULT_CONSECUTIVE_COLLECTIONS 5

// Campos "centrais" que definem uma coleta válida para o last_alive:
// temperature_out, humidity_out, pressure_relative, wind_speed, rain_total.
#define LAST_ALIVE_CORE_MASK ((1UL << 0) | (1UL << 2) | (1UL << 4) | (1UL << 5) | (1UL << 19))

