#!/usr/bin/env bash
# MISRA C:2012 (Mandatory + Required) mit cppcheck und dessen misra.py (beides liegt bei PlatformIO bei).
# Aufruf aus dem Projektordner: misra/check.sh [env]
# Ergebnis: misra/report.txt, Exit 1 bei Befunden. Abweichungen: misra/DEVIATIONS.md
set -euo pipefail
cd "$(dirname "$0")/.."
ENV="${1:-xiao_esp32c6}"
TOOL="${CPPCHECK_DIR:-$HOME/.platformio/packages/tool-cppcheck}"
SOURCES="src/main.c components/mqtt_bridge/src/mqtt_bridge.c components/zigbee_gateway/src/zigbee_gateway.c"
# Advisory-Regeln, nicht Teil der Prüfung
ADVISORY="1.2,2.3,2.4,2.5,2.6,2.7,2.8,4.2,5.9,8.7,8.9,8.11,8.13,10.5,11.4,11.5,12.1,12.3,12.4,13.3,13.4,15.1,15.4,15.5,17.5,17.8,18.4,18.5,19.2,20.1,20.5,20.10,21.12"
# Regeltexte sind urheberrechtlich geschützt; wer die MISRA-Richtlinie hat, legt sie als misra/rules.txt ab (siehe misra.py --help)
RULE_TEXTS=()
[ -f misra/rules.txt ] && RULE_TEXTS=(--rule-texts=misra/rules.txt)

pio run -e "$ENV" -t compiledb >/dev/null
# Header der Toolchain (stdint.h, limits.h): nötig für die Essential-Type-Regeln (10.x)
GCC="$HOME/.platformio/packages/toolchain-riscv32-esp"
SYSINC=$(ls -d "$GCC"/lib/gcc/riscv32-esp-elf/*/include "$GCC"/riscv32-esp-elf/include | sed 's/^/-I/' | tr '\n' ' ')
WORK=$(mktemp -d)
trap '[ -n "${KEEP:-}" ] || rm -rf "$WORK"' EXIT
# Vordefinierte Makros des echten Compilers (__INTPTR_TYPE__, __SIZEOF_INT__ ...), sonst scheitern die libc-Header
"$GCC/bin/riscv32-esp-elf-gcc" -march=rv32imac_zicsr_zifencei -mabi=ilp32 -std=gnu17 -dM -E - < /dev/null > "$WORK/predef.h"
# stdbool.h ersetzt true/false durch 1/0; misra.py sähe dann int statt Boolean (MISRA 8.10.2: true/false sind Boolean)
printf '#define _STDBOOL_H\n#define __bool_true_false_are_defined 1\n#define bool _Bool\n' >> "$WORK/predef.h"
REPORT=misra/report.txt
: > "$REPORT"
for SRC in $SOURCES; do
    # -I/-D der echten Übersetzungseinheit aus compile_commands.json
    FLAGS=$(python3 - "$SRC" <<'PY'
import json, shlex, sys
for e in json.load(open("compile_commands.json")):
    if e["file"].endswith(sys.argv[1]):
        args = e.get("arguments") or shlex.split(e["command"])
        print(" ".join(shlex.quote(a) for a in args if a.startswith(("-I", "-D"))))
        break
PY
)
    cp "$SRC" "$WORK/"
    DUMP="$WORK/$(basename "$SRC")"
    # cppcheck-Fehler (z. B. nicht parsbarer Code) landen im Bericht und lassen die Prüfung scheitern
    eval "\"$TOOL/cppcheck\" $FLAGS -I\"$(dirname "$SRC")\" $SYSINC --include=\"$WORK/predef.h\" --max-configs=1 --platform=unix32 --std=c11 \
        --inline-suppr --dump --quiet --template='[{file}:{line}] ({severity}) {message} [{id}]' \"$DUMP\"" 2>&1 | grep '^\[' >> "$REPORT" || true
    python3 "$TOOL/addons/misra.py" --no-summary --suppress-rules "$ADVISORY" ${RULE_TEXTS[@]+"${RULE_TEXTS[@]}"} "$DUMP.dump" 2>&1 \
        | grep -F "[$DUMP:" >> "$REPORT" || true
    sed -i '' "s|$WORK/|$(dirname "$SRC")/|g" "$REPORT"
done
if [ -s "$REPORT" ]; then
    cat "$REPORT"
    echo "$(wc -l < "$REPORT" | tr -d ' ') MISRA-Befunde, siehe $REPORT"
    sed -E 's/.*\[misra-c2012-([0-9.]+)\]$/\1/' "$REPORT" | sort -V | uniq -c
    exit 1
fi
echo "MISRA C:2012 Mandatory/Required (cppcheck): keine Befunde"
