---
name: aio9-audit
description: Whole-project review of the AIO9 ESP32 rain/weather station firmware (and its office page) before a release. Use when asked to audit, review or "go through everything" in AIO9_5.0, or before packaging a new AIO9 version.
---

# AIO9 release audit

The goal is a unit that runs for years with nobody visiting: every fault must end in a state the unit recovers
from by itself, without losing a rain record and without draining the battery.

## Ground rules

- Report only what the code shows. Every finding: file:line, the exact sequence that goes wrong (which task, which
  slot, what the clock/battery/modem/flash is doing), what is lost or stuck, and how the unit gets out of it.
  "Could be cleaner" is not a finding; put it under stale code or leave it out.
- Check a suspected bug against the callers and the other tasks before reporting it: many guards live elsewhere
  (`modemMutex`, `fsMutex`, `i2cMutex`, `rtcTimeMux`, `sync_mode`, `live_post_muted`, keep_state, fault_guard).
- Builds: `SYSTEM` 0 (TRG) / 1 (TWS) / 2 (Spatika, add-on) / 3 (Spatika), `UNIT_CFG`, `USE_NUVOTON_UI`, flash
  4/8/16 MB. A finding true only for one config must say which. `bench/tools/matrix.sh` builds all 11.
- Rules from the user that are NOT bugs: never add rain / never dip a day total; duplicates are acceptable,
  different data for the same slot is not; failed TWS sensors are handled by the SENSOR RESCUE PROTOCOL (leave it);
  no battery check for SD card install, OTA or status SMS; office commands never change a setting that could
  cut the unit off (settings stay with SMS, plus the keypad OFFICE SETTINGS reset).
- Claude.md items 1-39 list what was already fixed and why: do not reopen one without new evidence.

## Checklist (each area, each config)

1. **Power and sleep**: every path from wake to deep sleep; what keeps the unit awake (flags, locks, keypad,
   WiFi) and what ends it (`AWAKE_MAX_MS`, 20-min restart); modem power-down before sleep; wake sources (timer,
   key, ULP); brownout while the modem transmits; Survival Mode; RTC memory vs NVS vs flash after each reset reason.
2. **Restarts and faults**: every `ESP.restart`/abort/watchdog path; `fault_guard` counting and rest; crash in the
   middle of a slot (rain, record, backlog pointer, OTA trial); loops that can run forever (timeouts on every wait).
3. **Memory**: stack per task (worst call path), heap use after boot (String, malloc in loops), buffer sizes vs
   the longest input (modem answers, SMS, files, HTTP bodies), sscanf/strcpy/sprintf bounds, NUL termination.
4. **Tasks and locks**: every shared variable written by more than one task or by an ISR/ULP; lock order (deadlock);
   a lock taken twice by one task; a lock not given back on an early return; timeouts and what is done when a lock
   is not had; `volatile`/critical sections for multi-byte values.
5. **Modem handshake**: power on, AT ready, SIM, registration, APN/PDP, socket and HTTP (both methods), answer
   parsing, URC noise, timeouts, recovery steps and their limits; SMS read/delete; GPS/CLBS; shutdown.
6. **Records and backlog**: slot timing, duplicate marks, gap fill (same day, previous day, after a clock change),
   day files, backlog append/pointer/strikes/rejected, flash full, SPIFFS errors, power cut between two writes.
7. **Clock**: RTC chip faults, invalid time, time from network/GPS/SMS/keypad, day change at 08:30, slot boundaries.
8. **Sensors and rain**: ULP counting and debounce, counters across reset reasons, rain resolution, wind speed/
   direction, temp/humidity (BME/HDC), I2C bus hangs, values out of range.
9. **Updates**: OTA (offer, download, CRC, type check, install, trial, give back), SD card install, firmware.doc,
   change of network, partition sizes.
10. **Remote control**: SMS commands (permissions, parsing, answers), office commands (signature, once only,
    follow-up slots), server 1/2 and office address changes and their fall-backs, STOP/RESUME.
11. **Keypad/LCD/web**: every menu field on both displays, input checks, sleep while a key is held, the WiFi page.
12. **Stale code**: unused functions, variables, defines, branches that can never run, comments that describe
    old behaviour.

## Office page (AIO_LPC/ota_server/lpc_ota.py)

Correctness of what it offers to which unit; login and session safety; destructive actions confirmed; and the
user's view: can someone new find a station, see what is wrong, send an update or command, and undo it, without
reading the code? Changes are PREPARED only: the user deploys to the live server.

## After the review

Fix each confirmed finding with the smallest change, a host test in `bench/tests` where the logic allows,
`bench/tests/run_all.sh` green, all 11 builds with no warnings, and a line in Claude.md. Then 001981 on a DEBUG
build, an OTA update to the new version, the test units, and only then the field.
