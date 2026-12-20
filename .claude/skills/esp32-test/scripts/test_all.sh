#!/bin/bash
# ESP32 (AIO9): every check that needs no unit.   test_all.sh [quick|full]     Last line: PASS or FAIL.
#   quick  host tests, code scan, keys, the 3 main builds      full  all 11 builds and the strict compile too
# Nothing in the project is changed: builds go to bench/work/esp32_test (git-ignored, overwritten each run).
MODE=${1:-full}; HERE=$(cd "$(dirname "$0")" && pwd -P); SK=$(dirname "$HERE"); P=$(cd "$SK/../../.." && pwd)
case $MODE in quick|full) ;; *) cat "$SK/references/help.txt"; exit 0;; esac
O=$P/bench/work/esp32_test; mkdir -p "$O/log"; mkdir "$O/running" 2>/dev/null || { echo "another run is going (or was cut off: remove $O/running)"; exit 2; }
trap 'rmdir "$O/running"' EXIT; trap 'kill $(jobs -p) 2>/dev/null; exit 130' INT TERM
rm -f "$O"/log/*; T0=$(date +%s)
ACLI=${ACLI:-$HOME/aio9_toolchain/acli}; export P O ACLI
ALL="0:KSNDMC_TRG:0:8 1:KSNDMC_TWS:1:8 3:SPATIKA_GEN:0:8 0:KSNDMC_TRG:1:8 0:BIHAR_TRG:0:8 0:BIHAR_TRG:1:8 2:SPATIKA_GEN:0:8 1:KSNDMC_TWS:0:8 2:KSNDMC_ADDON:0:8 0:KSNDMC_TRG:1:16 1:KSNDMC_TWS:0:4"
[ "$MODE" = quick ] && ALL=$(echo $ALL | cut -d' ' -f1-3)
build() { # SYSTEM:UNIT:NUVOTON:FLASH[:strict]
  IFS=: read -r SYS UNIT NUV FL STRICT <<< "$1"; N=S${SYS}_${UNIT}_$([ $NUV = 1 ] && echo NUV || echo MAT)_${FL}mb$STRICT; D=$O/src/$N/AIO9_5.0; mkdir -p "$D"
  rsync -a --delete --include='*.ino' --include='*.h' --include='*.c' --exclude='*' "$P/" "$D/"
  case $FL in 4) PT=partitions_4mb.csv; FQ="FlashSize=4M";; 8) PT=partitions.csv; FQ="FlashSize=8M";; 16) PT=partitions_16mb.csv; FQ="FlashSize=16M,FlashFreq=80";; esac
  cp "$P/$PT" "$D/partitions.csv"; MAX=$(($(awk -F, '$1 ~ /^app0/ {gsub(/ /,"",$5); print $5}' "$P/$PT")))
  sed -i '' -E "s/^#define SYSTEM [0-9]+/#define SYSTEM $SYS/; s/^#define UNIT_CFG \"[^\"]*\"/#define UNIT_CFG \"$UNIT\"/; s/^#define USE_NUVOTON_UI [01]/#define USE_NUVOTON_UI $NUV/" "$D/user_config.h"
  [ $FL = 4 ] && sed -i '' 's/^#define ENABLE_WEBSERVER 1/#define ENABLE_WEBSERVER 0/' "$D/user_config.h"
  "$ACLI/arduino-cli" --config-file "$ACLI/cfg.yaml" compile --jobs 3 ${STRICT:+--warnings all} --fqbn "esp32:esp32:esp32:$FQ,FlashMode=dio" --build-property upload.maximum_size=$MAX --output-dir "$O/bin/$N" "$D" > "$O/log/$N.txt" 2>&1
  R=$?; W=$(grep -c "warning:" "$O/log/$N.txt"); SZ=$(sed -n 's/.*Sketch uses \([0-9]*\) bytes.*/\1/p' "$O/log/$N.txt"); RAM=$(sed -n 's/.*Global variables use \([0-9]*\) bytes.*/\1/p' "$O/log/$N.txt")
  if [ -n "$STRICT" ]; then [ $R = 0 ] && S=OK || S=FAIL; echo "$S strict $N: $W warnings" > "$O/log/res_$N"; return; fi
  S=OK; [ $R = 0 ] && [ "$W" = 0 ] || S=FAIL; [ -n "$SZ" ] && [ $((SZ*100/MAX)) -ge 96 ] && S=FAIL
  printf '%s build %-28s %s of %s bytes (%s%%), RAM %s, warnings %s\n' $S $N "${SZ:-?}" $MAX "$((${SZ:-0}*100/MAX))" "${RAM:-?}" "$W" > "$O/log/res_$N"; }
export -f build
step() { local n=$1; shift; "$@" > "$O/log/$n.txt" 2>&1; local r=$?; echo "$([ $r = 0 ] && echo OK || echo FAIL) $n: $(tail -1 "$O/log/$n.txt" | cut -c1-200)" > "$O/log/res_0_$n"; }
git -C "$P" status --porcelain | cksum > "$O/before"
[ "$MODE" = full ] && ALL="$ALL 0:KSNDMC_TRG:0:8:strict 1:KSNDMC_TWS:1:8:strict"
step host_tests bash "$P/bench/tests/run_all.sh" &
step scan python3 "$HERE/robust_scan.py" "$SK" "$P" &
[ -f "$P/secrets.h" ] && step keys python3 "$HERE/secrets_check.py" "$P/secrets.h" "$P" &
echo $ALL | tr ' ' '\n' | xargs -P 3 -I{} bash -c 'build {}' &
wait
git -C "$P" status --porcelain | cksum | cmp -s - "$O/before" || echo "FAIL the project's files changed during the run" > "$O/log/res_1_project"
for d in DEBUG ENABLE_CALIB_TEST; do grep -qE "^#define $d +0" "$P/user_config.h" || echo "NOTE $d is not 0 in user_config.h (the release script sets it to 0)" ; done > "$O/log/res_2_config"
grep -hE "warning:" "$O"/log/*strict.txt 2>/dev/null | grep "AIO9_5.0/" | sed -E 's/.*AIO9_5\.0\///; s/:[0-9]+:[0-9]+:/:/' | sort | uniq -c | sort -rn > "$O/strict_warnings.txt"
cat "$O"/log/res_*; B=$(cat "$O"/log/res_* | grep -c ^FAIL); X=$(echo $ALL | wc -w); G=$(ls "$O"/log/res_S* | wc -l)
[ "$X" -eq "$G" ] || { echo "FAIL $G of $X builds reported"; B=$((B+1)); }
[ $B = 0 ] && echo "PASS ($MODE, $(( $(date +%s)-T0 )) s)" || { echo "FAIL: $B step(s), logs in $O/log ($MODE, $(( $(date +%s)-T0 )) s)"; exit 1; }
