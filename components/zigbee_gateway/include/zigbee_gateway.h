#pragma once

#include <stdbool.h>
#include <stdint.h>

// ============================================================
//  zigbee_gateway.h
//
//  Zigbee-Koordinator ohne eigene Anzeige: bildet ein Netz, hält
//  es dauerhaft offen, bindet Temperatur-, Feuchte- und Batterie-
//  Cluster beitretender Sensoren und gibt jeden empfangenen Wert
//  als eine JSON-Zeile auf der Konsole (UART0) aus.
//
//  Zeilen (Details im README):
//    {"ev":"boot"}
//    {"ev":"net","ch":..,"pan":".."}
//    {"ev":"join","ieee":"..","addr":"..","new":0|1}
//    {"ev":"attr","ieee":"..","addr":"..","cluster":..,"attr":..,"value":..}
//    {"ev":"link","ieee":"..","addr":"..","lqi":..,"rssi":..,"age":..}
//
//  Der ESP merkt sich das Zigbee-Netz (zb_storage) und die IEEE-Adressen
//  bekannter Geräte (NVS "zbgw"), um neue Sensoren zu erkennen.
//  Netz zurücksetzen: pio run -t erase
// ============================================================

// Zigbee-Plattform konfigurieren und Koordinator-Task starten.
void zigbeeGatewayStart(void);

// Anlernen erlauben (Netz dauerhaft offen) oder sperren. Thread-sicher, Standard: erlaubt.
void zigbeeGatewayPermitJoin(bool open);

// Board-Hook für eine Status-LED: count Blinks (1 = Messwert, 3 = bekanntes Gerät zurück).
// Schwach definiert als leere Funktion, ein Board mit LED überschreibt sie (siehe src/main.c).
void zigbeeGatewayBlink(int count);

// Board-Hook: ein bisher unbekannter Sensor ist beigetreten (Liste in NVS). Schwach definiert, leer.
void zigbeeGatewayNewDevice(void);

// Intern, öffentlich für die Tests in test/:

// Geräteliste in NVS: true, wenn die IEEE-Adresse (8 Byte, LSB zuerst) zum ersten Mal auftaucht. Hält 32 Geräte, das älteste fällt raus.
bool zigbeeGatewayRememberDevice(const uint8_t ieee[8]);

// Ganzzahligen ZCL-Attributwert (type: esp_zb_zcl_attr_type_t) nach *value lesen. false bei anderen Typen, NULL oder Überlauf.
bool zigbeeGatewayDecodeValue(uint8_t type, const void *data, long *value);
