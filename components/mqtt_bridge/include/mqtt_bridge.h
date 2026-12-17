#pragma once

#include <stdint.h>

// ============================================================
//  mqtt_bridge.h
//
//  Hält WLAN und die MQTT-Verbindung zum Broker (Mosquitto-Add-on
//  in Home Assistant) und veröffentlicht die Sensorwerte:
//    homeassistant/sensor/zb_<ieee>_<key>/config   Discovery (retained)
//    zbgw/<ieee>/<key>                             Rohwert (retained)
//    zbgw/status                                   online/offline (LWT)
//  Die Umrechnung (z. B. /100) steht im value_template der Discovery.
//
//  Zugangsdaten: include/credentials.h (git-ignored), Vorlage credentials.h.example
// ============================================================

// WLAN und MQTT starten. Aufruf nach nvs_flash_init(), vor zigbeeGatewayStart().
void mqttBridgeStart(void);

// Attributwert eines Sensors veröffentlichen; unbekannte Cluster/Attribute werden ignoriert.
// ieee: 16 Hex-Zeichen MSB zuerst. Nicht blockierend (landet in der MQTT-Outbox).
void mqttBridgeAttribute(const char *ieee, uint16_t cluster, uint16_t attr, long value);

// Funkqualität eines Sensors veröffentlichen.
void mqttBridgeLink(const char *ieee, uint8_t lqi, int8_t rssi);
