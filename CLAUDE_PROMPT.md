# Prompt für Claude

Repository klonen, Claude Code im Projektordner starten und diesen Prompt einfügen:

```text
Hilf mir, dieses ESP32-C6 Zigbee-Gateway in mein Home Assistant einzubinden.
Lies zuerst README.md, platformio.ini und components/.

Gehe Schritt für Schritt vor und warte nach jedem Schritt auf mein Ergebnis:
1. Frag mich, welches Board ich habe (XIAO ESP32-C6 oder DevKitC-1), ob eine externe
   Antenne angeschlossen ist und wie meine Home-Assistant-Installation aussieht.
2. Prüfe, ob PlatformIO installiert ist.
3. Führe mich durch Mosquitto-Add-on, MQTT-Integration und MQTT-Benutzer.
4. Lege components/mqtt_bridge/include/credentials.h aus der Beispieldatei an
   (MQTT) und führe mich zu wifi_credentials.h (WLAN).
   Die Zugangsdaten trage ich selbst ein. Frag nicht danach, lies die Datei nicht
   und committe sie nicht.
5. Baue und flashe mit dem passenden Env (pio run -e <env> -t upload).
6. Prüfe die serielle Ausgabe auf "MQTT connected" und eine "net"-Zeile.
7. Hilf mir beim Anlernen der Sensoren und kontrolliere, ob "join" und "attr"
   erscheinen und die Geräte in Home Assistant auftauchen.

Wenn mein Sensor kein Sonoff SNZB-02 ist, prüfe zuerst im Code, ob er unterstützt
wird, und sag mir, was angepasst werden müsste, bevor du etwas änderst.
```
