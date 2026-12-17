#pragma once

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

// Board-Hook für eine Status-LED: count Blinks (1 = Messwert, 3 = bekanntes Gerät zurück).
// Schwach definiert als leere Funktion, ein Board mit LED überschreibt sie (siehe src/main.c).
void zigbeeGatewayBlink(int count);

// Board-Hook: ein bisher unbekannter Sensor ist beigetreten (Liste in NVS). Schwach definiert, leer.
void zigbeeGatewayNewDevice(void);
