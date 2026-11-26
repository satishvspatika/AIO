# Bench files (v6.56 work, 18-19 Nov 2026)

Build tools (permanent): `~/aio9_toolchain`
- `acli/arduino-cli --config-file ~/aio9_toolchain/acli/cfg.yaml ...` (ESP32 core 3.3.6, libraries incl. HULP)
- `venv/bin/esptool.py` (flashing, reading flash)

`tools/`
- `quick.sh [SYSTEM UNIT NUV]` one 8 MB build of the project with DEBUG 1 (output in bench/work/quick/bin)
- `matrix.sh <tag>` all 11 configurations (Matrix/Nuvoton, 4/8/16 MB)
- `nightlog.py <port> <seconds> <file>` timestamped serial log (drops the macOS FTDI replay)
- `tslisten.py`, `listen.py` short serial captures with a reset

`builds/bench-C`, `builds/bench-D` the OTA bench images (.bin to flash/upload, .elf to decode crash backtraces):
- bench-C: 6.56, image 8717EC6D, checks OTA every slot (on the board)
- bench-D: 6.56a, image 211BC0C8 (built before the same-slot confirm change: rebuild from the current source for the 6.56a round). The board itself runs the earlier 6.56 bench-D, image 2EF13F5A, whose build files were not kept.

Flash only the app (keeps settings and records): `esptool.py --port /dev/cu.usbserial-A5069RR4 write_flash 0x10000 <file.bin>`
If the board boots the other app slot, also clear the OTA selector: `esptool.py ... erase_region 0xe000 0x2000`

- bench-E: 6.56a from the current source (same-slot confirm + counters kept), checks OTA every slot, 1,381,360 bytes, CRC32 A24BD123. Use this for the 6.56a round.

`logs/` overnight no-SIM run, OTA test log, M2M reach-test runs.
