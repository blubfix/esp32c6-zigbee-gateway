# ESP32-C6 Zigbee-Gateway für Home Assistant

Ein ESP32-C6 als Zigbee-Koordinator für Temperatur- und Feuchtesensoren. Er schickt die Werte per WLAN und MQTT an Home Assistant, die Sensoren erscheinen dort automatisch (MQTT Discovery). Zigbee2MQTT oder ZHA braucht es nicht.

```
Sensor  --Zigbee-->  ESP32-C6  --WLAN/MQTT-->  Mosquitto  -->  Home Assistant
                         └── JSON über USB (optional, Dashboard am Rechner)
```

**Grenzen:** Das Gateway ist kein allgemeiner Zigbee-Koordinator. Es ist für den Sonoff SNZB-02 gebaut: Geräte mit Temperatur-Cluster, Feuchte und Batterie auf demselben Endpoint. Lampen, Schalter usw. werden nicht unterstützt. Bis zu 16 Sensoren werden an Home Assistant gemeldet.

## Hardware

| Board | PlatformIO-Env | Antenne | Konsole |
|---|---|---|---|
| Seeed XIAO ESP32-C6 | `xiao_esp32c6` | extern (U.FL) | USB-C |
| ESP32-C6-DevKitC-1 | `esp32c6_devkitc` | onboard | UART (WCH-USB) |

Die Variante `xiao_esp32c6` schaltet fest auf die **externe Antenne** um. Ohne angeschlossene Antenne ist die Reichweite schlecht.

## 1. Home Assistant vorbereiten

1. Add-on **Mosquitto broker** installieren und starten.
2. Integration **MQTT** einrichten (Einstellungen › Geräte & Dienste). Discovery muss aktiv sein, das ist die Voreinstellung.
3. Eigenen Benutzer für das Gateway anlegen (Einstellungen › Personen › Benutzer), z. B. `zigbee`.

## 2. Firmware konfigurieren und flashen

Voraussetzung: [PlatformIO](https://platformio.org/).

```bash
git clone https://github.com/blubfix/esp32c6-zigbee-gateway.git
```

```bash
cd esp32c6-zigbee-gateway
```

```bash
cp components/mqtt_bridge/include/credentials.h.example components/mqtt_bridge/include/credentials.h
```

In `credentials.h` eintragen: WLAN (nur 2,4 GHz), IP des Brokers (`mqtt://<IP von Home Assistant>`), MQTT-Benutzer und Passwort. Die Datei steht in `.gitignore`.

```bash
pio run -e xiao_esp32c6 -t upload
```

Für das DevKit `-e esp32c6_devkitc` verwenden. Danach braucht das Gateway nur noch Strom über USB.

## 3. Sensoren anlernen

Am SNZB-02 den Knopf 5 s gedrückt halten. In Home Assistant erscheint unter **MQTT** ein Gerät „Zigbee-Sensor xxxx“ mit Temperatur, Luftfeuchte, Batterie, Batteriespannung, RSSI und Linkqualität.

> **Sicherheit:** Das Zigbee-Netz bleibt dauerhaft offen, jedes Zigbee-Gerät in Reichweite kann beitreten. Wer das nicht will, ändert das in `components/zigbee_gateway/src/zigbee_gateway.c` (`esp_zb_bdb_open_network`).

### Status-LED (nur XIAO)

| Blinken | Bedeutung |
|---|---|
| kurzer Blitz alle 10 s | läuft |
| 1× | Messwert empfangen |
| 3× | bekannter Sensor wieder da |
| 5 s schnell | neuer Sensor angelernt |

## Optional: Mittelwert über mehrere Räume

Einstellungen › Geräte & Dienste › Helfer › „Kombiniere den Zustand mehrerer Sensoren“, Typ *Mittelwert* oder *Bereich*.

## Optional: Dashboard am Mac

Nur Python 3, keine Pakete. Zeigt die per USB ausgegebenen Werte im Browser (http://127.0.0.1:8765) und schreibt ein CSV-Log. `pio device monitor` vorher beenden.

```bash
python3 dashboard/dashboard.py
```

## Mit Claude einrichten

[CLAUDE_PROMPT.md](CLAUDE_PROMPT.md) enthält einen Prompt, mit dem Claude Code durch Konfiguration, Flashen und Einbindung führt.

## Fehlersuche

| Problem | Prüfen |
|---|---|
| Keine Geräte in HA | `pio device monitor`: erscheint `MQTT connected`? Broker-IP und Benutzer prüfen. |
| `Wi-Fi disconnected, reason …` | 2,4-GHz-Netz, SSID und Passwort. |
| Sensor tritt nicht bei | Näher ans Gateway, Antenne angeschlossen, Knopf erneut 5 s halten. |
| Netz zurücksetzen | `pio run -e xiao_esp32c6 -t erase`, neu flashen, Sensoren neu anlernen. |

## MQTT-Themen

| Thema | Inhalt |
|---|---|
| `homeassistant/sensor/zb_<ieee>_<key>/config` | Discovery (retained) |
| `zbgw/<ieee>/<key>` | Rohwert |
| `zbgw/status` | `online` / `offline` |

## Serielles Protokoll (115200 Baud, eine JSON-Zeile je Ereignis)

| Zeile | Bedeutung |
|---|---|
| `{"ev":"boot"}` | gestartet |
| `{"ev":"net","ch":21,"pan":"d422"}` | Netz steht |
| `{"ev":"join","ieee":"…","addr":"1a2b","new":1}` | Gerät beigetreten |
| `{"ev":"attr","ieee":"…","cluster":1026,"attr":0,"value":2345,…}` | Rohwert: 0x0402 Temperatur (0,01 °C), 0x0405 Feuchte (0,01 %), 0x0001/0x0021 Batterie (0,5 %), 0x0001/0x0020 Spannung (100 mV) |
| `{"ev":"link","ieee":"…","lqi":200,"rssi":-60,"age":3,…}` | alle 30 s Funkqualität |

## Lizenz

[MIT](LICENSE): frei nutzbar, auch kommerziell. Der Copyright-Vermerk mit meinem Namen muss erhalten bleiben.
