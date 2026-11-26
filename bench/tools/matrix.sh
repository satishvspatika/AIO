#!/bin/bash
# Usage: matrix.sh <tag>   builds every config from the project sources into $S/matrix_<tag>/
S=/Users/sriramsatish/Desktop/Design/Antigravity/AIO9_5.0/bench/work
P=/Users/sriramsatish/Desktop/Design/Antigravity/AIO9_5.0
TAG=${1:-run}; OUT=$S/matrix_$TAG; rm -rf $OUT; mkdir -p $OUT
CFGS="0:KSNDMC_TRG:0:8 0:KSNDMC_TRG:1:8 0:BIHAR_TRG:0:8 0:BIHAR_TRG:1:8 2:SPATIKA_GEN:0:8 3:SPATIKA_GEN:0:8 1:KSNDMC_TWS:0:8 1:KSNDMC_TWS:1:8 2:KSNDMC_ADDON:0:8 0:KSNDMC_TRG:1:16 1:KSNDMC_TWS:0:4"
for c in $CFGS; do
  IFS=: read SYS UNIT NUV FL <<< "$c"; NAME=S${SYS}_${UNIT}_$([ $NUV = 1 ] && echo NUV || echo MAT)_${FL}mb
  D=$OUT/src/$NAME/AIO9_5.0; mkdir -p $D; cp $P/*.ino $P/*.h $P/*.c $D/
  case $FL in 4) cp $P/partitions_4mb.csv $D/partitions.csv; FQ="FlashSize=4M";; 8) cp $P/partitions.csv $D/; FQ="FlashSize=8M";; 16) cp $P/partitions_16mb.csv $D/partitions.csv; FQ="FlashSize=16M,FlashFreq=80";; esac
  sed -i '' -E "s/^#define SYSTEM [0-9]+/#define SYSTEM $SYS/; s/^#define UNIT_CFG \"[^\"]*\"/#define UNIT_CFG \"$UNIT\"/; s/^#define USE_NUVOTON_UI [01]/#define USE_NUVOTON_UI $NUV/" $D/user_config.h
  [ $FL = 4 ] && sed -i '' 's/^#define ENABLE_WEBSERVER 1/#define ENABLE_WEBSERVER 0/' $D/user_config.h
  case $FL in 4) MAX=1310720;; 8) MAX=1769472;; 16) MAX=2097152;; esac
  /Users/sriramsatish/aio9_toolchain/acli/arduino-cli --config-file /Users/sriramsatish/aio9_toolchain/acli/cfg.yaml compile --fqbn "esp32:esp32:esp32:$FQ,FlashMode=dio" --build-property upload.maximum_size=$MAX --output-dir $OUT/bin/$NAME $D > $OUT/$NAME.log 2>&1
  R=$?; W=$(grep -c "warning:" $OUT/$NAME.log); SZ=$(grep -o "Sketch uses [0-9]* bytes ([0-9]*%)" $OUT/$NAME.log)
  printf "%-34s %s  warn=%-3s %s\n" $NAME $([ $R = 0 ] && echo OK || echo FAIL) $W "$SZ" | tee -a $OUT/summary.txt
done
