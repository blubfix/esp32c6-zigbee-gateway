# Zigbee-Gateway mit dem ESP32-C6

![Gehäuse für den XIAO ESP32-C6](titelbild.jpg)

Meine Firmware, um Sonoff-SNZB-02-Temperatursensoren ohne Zigbee2MQTT oder ZHA in Home Assistant zu bekommen. Der ESP32-C6 ist Zigbee-Koordinator und schickt die Werte per WLAN an den MQTT-Broker. Die Sensoren tauchen dank MQTT Discovery von selbst auf.

Geschrieben in C mit ESP-IDF, gebaut mit PlatformIO.

Andere Geräte wie Lampen oder Schalter werden nicht unterstützt. Gemeldet werden bis zu 16 Sensoren.

## Hardware

Das Gehäuse zum Drucken gibt es auf [Printables](https://www.printables.com/model/1963539-xiao-esp32-c6-case-for-home-assistant-zigbee-gatew).

Ich nutze einen Seeed XIAO ESP32-C6 mit externer Antenne (`xiao_esp32c6`). Die Firmware schaltet dabei fest auf den Antennenanschluss um, also nicht ohne Antenne betreiben. Alternativ geht das ESP32-C6-DevKitC-1 (`esp32c6_devkitc`).

## Home Assistant vorbereiten

1. Add-on „Mosquitto broker“ installieren und starten.
2. Integration „MQTT“ einrichten.
3. Unter Einstellungen › Personen › Benutzer einen Benutzer für das Gateway anlegen, z. B. `zigbee`.

## Flashen

```bash
git clone https://github.com/blubfix/esp32c6-zigbee-gateway.git
cd esp32c6-zigbee-gateway
cp components/mqtt_bridge/include/credentials.h.example components/mqtt_bridge/include/credentials.h
```

In `credentials.h` WLAN (nur 2,4 GHz), Broker-Adresse, Benutzer und Passwort eintragen. Dann:

```bash
pio run -e xiao_esp32c6 -t upload
```

Danach reicht ein USB-Netzteil.

## Sensoren anlernen

Den Knopf am SNZB-02 fünf Sekunden gedrückt halten. In Home Assistant erscheint unter MQTT ein „Zigbee-Sensor“ mit Temperatur, Luftfeuchte, Batterie und Empfangswerten.

Achtung: Das Zigbee-Netz bleibt immer offen, jedes Gerät in Reichweite kann beitreten. Wer das nicht möchte, passt `esp_zb_bdb_open_network` in `zigbee_gateway.c` an.

Die LED am XIAO blitzt alle 10 s, solange alles läuft. Einmal Blinken heißt Messwert empfangen, dreimal heißt bekannter Sensor wieder da, fünf Sekunden schnelles Blinken heißt neuer Sensor.

## Wenn etwas nicht geht

- Mit `pio device monitor` prüfen, ob `MQTT connected` erscheint.
- Bei `Wi-Fi disconnected` SSID und Passwort prüfen.
- Netz zurücksetzen: `pio run -e xiao_esp32c6 -t erase`, neu flashen und die Sensoren neu anlernen.

## MQTT-Themen

- `zbgw/<ieee>/<wert>`: Rohwerte
- `zbgw/status`: `online` oder `offline`
- `homeassistant/sensor/zb_<ieee>_<wert>/config`: Discovery

## Einrichtung mit Claude

Wer sich helfen lassen möchte: In [CLAUDE_PROMPT.md](CLAUDE_PROMPT.md) liegt ein passender Prompt.

## Verwendete Bibliotheken

PlatformIO lädt sie beim Bauen, sie liegen nicht in diesem Repo.

- [ESP-IDF](https://github.com/espressif/esp-idf) 5.4 mit FreeRTOS, Wi-Fi und MQTT-Client: überwiegend Apache 2.0, einzelne Teile eigene Lizenzen (FreeRTOS: MIT)
- [esp-zigbee-lib](https://github.com/espressif/esp-zigbee-sdk) 1.6: Apache 2.0
- [esp-zboss-lib](https://github.com/espressif/esp-zboss-lib) 1.6 (DSR Corporation, Espressif): BSD-ähnlich mit Zusatzbedingungen, siehe deren LICENSE

## Lizenz

[MIT](LICENSE), gilt für den Code in diesem Repo.
