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

In `credentials.h` Broker-Adresse, Benutzer und Passwort eintragen, in `components/mqtt_bridge/include/wifi_credentials.h` SSID und Passwort des WLANs (nur 2,4 GHz). Die WLAN-Datei liegt mit Platzhaltern im Repo; damit echte Daten nicht versehentlich committet werden:

```bash
git update-index --skip-worktree components/mqtt_bridge/include/wifi_credentials.h
```

Dann:

```bash
pio run -e xiao_esp32c6 -t upload
```

Danach reicht ein USB-Netzteil. Spätere Updates gehen auch per WLAN, siehe [Firmware-Update](#firmware-update).

Umstieg von einer Version ohne OTA: Die Partitionstabelle hat sich geändert, deshalb einmal per USB flashen. Das Zigbee-Netz liegt weiter an derselben Stelle, die Sensoren müssen nicht neu angelernt werden.

## Sensoren anlernen

Den Knopf am SNZB-02 fünf Sekunden gedrückt halten. In Home Assistant erscheint unter MQTT ein „Zigbee-Sensor“ mit Temperatur, Luftfeuchte, Batterie und Empfangswerten.

Solange der Schalter „Anlernen“ am Gerät „Zigbee-Gateway“ in Home Assistant an ist (Standard), bleibt das Netz offen und jedes Gerät in Reichweite kann beitreten. Nach dem Anlernen ausschalten. Der Zustand bleibt auf dem Broker gespeichert und gilt auch nach einem Neustart.

Die LED am XIAO blitzt alle 10 s, solange alles läuft. Einmal Blinken heißt Messwert empfangen, dreimal heißt bekannter Sensor wieder da, fünf Sekunden schnelles Blinken heißt neuer Sensor.

## Gateway in Home Assistant

Das Gateway erscheint als eigenes Gerät „Zigbee-Gateway“ mit:

- Laufzeit, freiem Speicher, WLAN-RSSI und Grund des letzten Neustarts (z. B. „Absturz“, „Watchdog“, „Unterspannung“)
- Firmware-Version bzw. Update-Status
- Schalter „Anlernen“, Taste „Neustart“, Textfeld „Firmware-URL“

## Firmware-Update

1. Bauen: `pio run -e xiao_esp32c6`
2. `.pio/build/xiao_esp32c6/firmware.bin` in den Ordner `www` von Home Assistant kopieren (z. B. mit dem File-Editor- oder Samba-Add-on).
3. Im Feld „Firmware-URL“ eintragen: `http://<home-assistant>:8123/local/firmware.bin`

Dieselbe URL ein zweites Mal löst nichts aus, weil Home Assistant einen unveränderten Text nicht erneut sendet; dann z. B. `?v=2` anhängen. Während des Updates wird „Neustart“ ignoriert.

Der Sensor „Firmware“ zeigt „Update läuft“, danach startet das Gateway neu und zeigt die neue Version. Erreicht die neue Firmware den MQTT-Broker nicht, startet sie beim nächsten Reset wieder die alte. `https://`-URLs mit öffentlichem Zertifikat (z. B. GitHub-Releases) gehen auch.

## Wenn etwas nicht geht

- Mit `pio device monitor` prüfen, ob `MQTT connected` erscheint.
- Bei `Wi-Fi disconnected` SSID und Passwort prüfen.
- Bei `MQTT refused, code 5` stimmen MQTT-Benutzer oder Passwort nicht.
- Netz zurücksetzen: `pio run -e xiao_esp32c6 -t erase`, neu flashen und die Sensoren neu anlernen.

## MQTT-Themen

- `zbgw/<ieee>/<wert>`: Rohwerte
- `zbgw/status`: `online` oder `offline`
- `zbgw/gateway`: Diagnose als JSON, alle 60 s
- `zbgw/firmware`, `zbgw/permit_join`: Version/Update-Status, Anlernen `ON`/`OFF`
- `zbgw/cmd/restart`, `zbgw/cmd/permit_join`, `zbgw/cmd/ota`: Befehle (Neustart, `ON`/`OFF`, URL)
- `homeassistant/<typ>/zb_<ieee>_<wert>/config`, `homeassistant/<typ>/zbgw_<wert>/config`: Discovery

## Tests

Unity-Tests laufen auf dem angeschlossenen Board (Partitionstabelle, Geräteliste in NVS, Dekodierung der Zigbee-Werte, Discovery-Payloads):

```bash
pio test -e xiao_esp32c6
```

Danach läuft die Test-Firmware auf dem Board, für den Betrieb wieder mit `pio run -e xiao_esp32c6 -t upload` flashen.

## MISRA C:2012

Der eigene Code ist gegen MISRA C:2012 (Mandatory und Required) geprüft, mit cppcheck, das PlatformIO mitbringt:

```bash
misra/check.sh
```

Abweichungen und Grenzen der Prüfung: [misra/DEVIATIONS.md](misra/DEVIATIONS.md).

## Einrichtung mit Claude

Wer sich helfen lassen möchte: In [CLAUDE_PROMPT.md](CLAUDE_PROMPT.md) liegt ein passender Prompt.

## Verwendete Bibliotheken

PlatformIO lädt sie beim Bauen, sie liegen nicht in diesem Repo.

- [ESP-IDF](https://github.com/espressif/esp-idf) 5.4 mit FreeRTOS, Wi-Fi und MQTT-Client: überwiegend Apache 2.0, einzelne Teile eigene Lizenzen (FreeRTOS: MIT)
- [esp-zigbee-lib](https://github.com/espressif/esp-zigbee-sdk) 1.6: Apache 2.0
- [esp-zboss-lib](https://github.com/espressif/esp-zboss-lib) 1.6 (DSR Corporation, Espressif): BSD-ähnlich mit Zusatzbedingungen, siehe deren LICENSE

## Lizenz

[MIT](LICENSE), gilt für den Code in diesem Repo.
