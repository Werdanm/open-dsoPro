#!/bin/sh
# Собирает и запускает все тесты параллельно, по четыре процесса. Запуск из корня: sh tools/run_tests.sh
# Код возврата: 0, только если прошло всё.
T=.pio/build/tests/program.exe
PIO=$(command -v pio || echo "$HOME/.platformio/penv/Scripts/pio.exe")
"$PIO" run -s -e tests -e sim || { echo "BUILD FAILED"; exit 1; }
D=$(mktemp -d) || exit 1
trap 'rm -rf "$D"' EXIT
python tools/check_scope.py > "$D/scope" 2>&1 &
SCOPE=$!
node --test web/test/scope.test.ts > "$D/web" 2>&1 &               # страница, нужен Node 24
WEB=$!
python tools/check_demo.py > "$D/demo" 2>&1 &                     # сигналы для видео, в симуляторе
DEMO=$!
"$PIO" run -d esp32 -e tests -t exec > "$D/esp32" 2>&1 &            # обмен отладчика в прошивке ESP32
ESP=$!
BAD=0
grep -oE '\{"[a-zA-Z0-9]+", [a-zA-Z0-9]+\}' src/tests/main.cpp | cut -d'"' -f2 |
    xargs -P 4 -I{} sh -c 'o=$(timeout 150 '$T' {} 2>&1); c=$?; [ $c -ne 0 ] && o="$o
CRASH-OR-FAIL {} (exit $c)"; echo "$o" | grep -vE "^[0-9]+ checks, 0 failures"; [ $c -eq 0 ]' > "$D/tests" || BAD=1
sort "$D/tests" | uniq -c | sort -k2
wait $SCOPE || BAD=1
wait $DEMO || { cat "$D/demo"; BAD=1; }
wait $ESP || { cat "$D/esp32"; BAD=1; }
wait $WEB || { cat "$D/web"; BAD=1; }
python tools/bench.py --sim > "$D/bench" 2>&1 || { cat "$D/bench"; BAD=1; }
sed "s/^AssertionError/FAIL scope.py/" "$D/scope"
exit $BAD
