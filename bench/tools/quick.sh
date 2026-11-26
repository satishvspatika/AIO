#!/bin/bash
# quick.sh [SYS UNIT NUV]  - one 8MB build of the project sources (DEBUG 1), into $S/quick
S=/Users/sriramsatish/Desktop/Design/Antigravity/AIO9_5.0/bench/work
P=/Users/sriramsatish/Desktop/Design/Antigravity/AIO9_5.0
SYS=${1:-0}; UNIT=${2:-KSNDMC_TRG}; NUV=${3:-1}
D=$S/quick/src/AIO9_5.0; rm -rf $S/quick; mkdir -p $D; cp $P/*.ino $P/*.h $P/*.c $P/partitions.csv $D/
sed -i '' -E "s/^#define SYSTEM [0-9]+/#define SYSTEM $SYS/; s/^#define UNIT_CFG \"[^\"]*\"/#define UNIT_CFG \"$UNIT\"/; s/^#define USE_NUVOTON_UI [01]/#define USE_NUVOTON_UI $NUV/; s/^#define DEBUG 0 /#define DEBUG 1 /" $D/user_config.h
/Users/sriramsatish/aio9_toolchain/acli/arduino-cli --config-file /Users/sriramsatish/aio9_toolchain/acli/cfg.yaml compile --fqbn "esp32:esp32:esp32:FlashSize=8M,FlashMode=dio" --build-property upload.maximum_size=1769472 --output-dir $S/quick/bin $D > $S/quick/build.log 2>&1
R=$?; grep -E "error|warning:" $S/quick/build.log | head -20; grep "Sketch uses" $S/quick/build.log; echo "exit=$R"
