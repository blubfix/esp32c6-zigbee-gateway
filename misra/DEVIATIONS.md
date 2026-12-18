# MISRA C:2012

Geprüft wird der eigene Code (`src/main.c`, `components/*/src/*.c`) gegen MISRA C:2012 inkl. Amendment 1/2, Kategorien Mandatory und Required. ESP-IDF, esp-zigbee-lib und ZBOSS sind Fremdcode und nicht Teil der Prüfung.

```bash
misra/check.sh
```

Das Skript nimmt Include-Pfade und Defines aus `compile_commands.json`, also genau die Übersetzungseinheiten, die auch gebaut werden. Ergebnis in `misra/report.txt`, Exit-Code 1 bei Befunden. Die Regeltexte sind urheberrechtlich geschützt und liegen nicht im Repo. Wer die Richtlinie hat, legt sie als `misra/rules.txt` ab, dann stehen die Texte im Bericht.

## Grenzen der Prüfung

- cppcheck (misra.py) prüft nicht alle Regeln, die Direktiven (Dir 1.1 bis 4.14) gar nicht. Für eine Freigabe braucht es zusätzlich ein Review oder ein qualifiziertes Werkzeug.
- Advisory-Regeln sind ausgeblendet (Liste `ADVISORY` in `check.sh`).
- `stdbool.h` wird für die Analyse ersetzt, damit `true`/`false` als Boolean gelten (MISRA C:2012, Abschnitt 8.10.2). Sonst meldet cppcheck jede Zuweisung `b = true` als 10.3.

## Abweichungen

| ID | Regel | Kategorie | Stelle | Begründung |
|----|-------|-----------|--------|------------|
| D1 | 21.6 | Required | `#include <stdio.h>` in `mqtt_bridge.c`, `zigbee_gateway.c` | `snprintf` baut die MQTT-Payloads, `printf` schreibt das JSON-Zeilenprotokoll auf die Konsole (README). Beides ist Teil der Schnittstelle. Absicherung: nur Ausgabe, keine Eingabefunktionen; jedes `snprintf` hat die Puffergröße als Grenze, Discovery-Payloads werden auf Abschneiden geprüft (`fits()`), alle übrigen Formate haben feste Maximallängen. |
| D2 | 10.1 | Required | `WIFI_INIT_CONFIG_DEFAULT()` in `mqtt_bridge.c` | Makro aus ESP-IDF, verknüpft vorzeichenbehaftete Konstanten bitweise. Fremdcode, von Espressif so vorgesehen und nicht änderbar. |

Jede Abweichung steht im Code als `// cppcheck-suppress <regel> ; Abweichung <ID>` direkt über der Zeile. Eine neue Abweichung braucht einen Eintrag in dieser Tabelle.
