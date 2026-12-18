#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ============================================================
//  mqtt_bridge.h
//
//  Hält WLAN und die MQTT-Verbindung zum Broker (Mosquitto-Add-on
//  in Home Assistant) und veröffentlicht die Sensorwerte:
//    homeassistant/sensor/zb_<ieee>_<key>/config   Discovery (retained)
//    zbgw/<ieee>/<key>                             Rohwert
//    zbgw/status                                   online/offline (LWT)
//  Die Umrechnung (z. B. /100) steht im value_template der Discovery.
//
//  Das Gateway selbst erscheint als eigenes Gerät "Zigbee-Gateway":
//    zbgw/gateway          Diagnose (JSON, alle 60 s)
//    zbgw/firmware         Version bzw. Update-Status (retained)
//    zbgw/permit_join      ON/OFF (retained)
//    zbgw/cmd/restart      Neustart
//    zbgw/cmd/permit_join  ON/OFF, Anlernen erlauben
//    zbgw/cmd/ota          URL einer firmware.bin, startet das Update
//
//  Zugangsdaten: include/credentials.h (git-ignored), Vorlage credentials.h.example
// ============================================================

// WLAN und MQTT starten. Aufruf nach nvs_flash_init(), vor zigbeeGatewayStart().
// onPermitJoin läuft im MQTT-Task, wenn Home Assistant den Schalter "Anlernen" umlegt.
void mqttBridgeStart(void (*onPermitJoin)(bool open));

// Attributwert eines Sensors veröffentlichen; unbekannte Cluster/Attribute werden ignoriert.
// ieee: 16 Hex-Zeichen MSB zuerst. Nicht blockierend (landet in der MQTT-Outbox).
void mqttBridgeAttribute(const char *ieee, uint16_t cluster, uint16_t attr, long value);

// Funkqualität eines Sensors veröffentlichen (nur für Sensoren, die schon einen Messwert geliefert haben).
void mqttBridgeLink(const char *ieee, uint8_t lqi, int8_t rssi);

// Zustand des Anlern-Schalters an Home Assistant melden.
void mqttBridgePermitJoin(bool open);

// Intern, öffentlich für die Tests in test/:

// Anzahl der Messwerte (= HA-Entitäten) je Sensor.
size_t mqttBridgeMeasurementCount(void);

// Discovery-Topic und -Payload für Messwert index eines Sensors erzeugen. false bei ungültigem index oder zu kleinem Puffer.
bool mqttBridgeFormatDiscovery(size_t index, const char *ieee, char *topic, size_t topicSize, char *payload, size_t payloadSize);
