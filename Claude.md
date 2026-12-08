# 🦅 SPATIKA AIO 9.5.0 - Ultimate Master Roadmap (v5.68+)

This file consolidates all structural, security, and hardware stability flaws across the entire AIO9_5.0 project, reorganized by our execution phases (Firmware First, Server Second).

**Status (checked against the source in the AIO9 7.03 audit, 2026-12-08): every item below is fixed or closed.** Each item says where the fix is. Findings of that audit are in the last section.

---

## ✅ PHASE 1: FIRMWARE DATA LOSS & STABILITY — ALL FIXED
*These vulnerabilities cause total field node data loss or force hardware into infinite reboot loops, entirely independent of the Contabo server.*

1. **The Healer Reboot Death Loop**: `healer_reboot_in_progress` is wiped on line 1 of boot, rendering it totally useless. Coupled with the aggressive 2-hour offline limit (8 fails), rural BSNL units trapped in low-signal areas will endlessly hard-reboot themselves. 
   *(Fix: Remove flag reset block from top of setup; increase reboot threshold to 24 consecutive hours of offline failures `diag_consecutive_http_fails >= 96`).* **[✅ FIXED]**
2. **SPIFFS Silent Data Auto-Drop**: The SPIFFS 512-byte limit guard at the top of the GPRS task logs "Pruning..." but actually just aborts the write sequence completely, skipping the 15-minute slot permanently. 
   *(Fix: Implement true circular logging using `SPIFFS.remove(oldest file)` and increase guard to 4096 bytes).* **[✅ FIXED: scheduler.ino "Filesystem Space Protection": below 4096 bytes free the oldest day file (never the current one) is removed, up to 10 times]**
3. **SPIFFS Gap-Fill Silent Black-Hole**: During the `FILLGAP` data recovery loop, the `unsent.txt` file handler is opened but never checked for `NULL`. If the file fails to open, thousands of recovery records are blindly printed to nowhere and permanently lost.
   *(Fix: Add an explicit `if (!unsent)` abort check).* **[✅ FIXED: all 17 appends to the backlog files check the file opened before writing]**
4. **ULP Wind Speed Extreme Inflation**: The ULP Anemometer pin completely lacks software debounce logic. A 3ms physical magnetic-switch vibration registers as 3 wind rotations due to the 1ms execution loop. 
   *(Fix: Duplicate the `U_DEBOUNCE_CNT` assembly block from the Rainfall gauge into the Wind Speed block).* **[✅ FIXED: ulp_rain_program.h wind section, `U_WIND_DEBOUNCE_CNT` / `WIND_DEBOUNCE_CYCLES`]**
5. **UART Heap Fragmentation on Response**: `waitForResponse()` builds immense JSON strings byte-by-byte using `response += c`. This forces the ESP32 to rapidly reallocate dynamic memory up to 500 times per command, heavily fragmenting the heap until `malloc` fails and the SIM module suddenly returns phantom "ERRORs". 
   *(Fix: Use a fixed static `char buf[2048]`).* **[✅ FIXED: `waitForResponse()` returns bool and fills the fixed `modem_response_buf[2048]`; no `String`]**
6. **UART Multi-Threading Race Condition**: The `modemMutex` briefly unlocks during gap-fill transmissions. If the LCD is used to successfully trigger a manual SMS/GPS send in that microsecond-window, it crushes the active HTTP UART stream. 
   *(Fix: Implement an `eHttpBusy` state variable so the LCD queues commands until the modem is safely released).* **[✅ FIXED, another way: the keypad only sets a request (`sync_mode` eSMSStart/eGPSStart, `pending_manual_*`); the GPRS task carries it out itself, holding `modemMutex`, so it cannot cut into its own HTTP session]**
7. **Battery Brownout GPRS Guard**: GPRS modules draw 2+ Amp transmission bursts. Activating the SIM7600 when the LiPo is deep-discharged under 3.5V instantly causes a hardware power collapse (Reset 15). 
   *(Fix: Bypass GPRS completely and write purely to SPIFFS if `bat_val < 3.5V`).* **[✅ FIXED: Survival Mode below 3.4 V stores records with the modem off. Reworked in 7.03 (`gprs_bat_*`, global_functions.ino) for units without the battery voltage divider; readings are saved whatever the GPRS battery reads, as the ESP32 has its own LFP battery]**

---

## ✅ PHASE 2: SERVER API SECURITY (Python / FastAPI) — CLOSED (2026-12-08)
*Items 8, 9, 10, 12 and 14 were for the old Contabo health server (`server/`, 75.119.148.192), which the firmware no longer uses (since v6.57). Closed: not used. Item 11 (firmware keys): moved to `secrets.h`, kept out of git; they are still inside the compiled .bin (the unit must send them), which cannot be avoided.*

8. **CSRF "1-Click" Server Wipe**: `/cmd/{stn_id}/DELETE_DATA` and `/delete/{stn_id}` are unauthenticated `GET` routes. A malicious URL loaded dynamically on any site you visit while authenticated to the dashboard will instantly factory-reset a field node. 
   *(Fix: Convert all destructive endpoints to POST).*
9. **The "Empty Password" Admin Bypass**: `os.getenv("ADMIN_PASS", "")` in `auth.py` defaults to `""`. If the `.env` file is missing, typing `admin` with a blank password grants total root server access to anyone on the internet.
   *(Fix: Crash FastAPI on boot if ADMIN_PASS is not strictly set in the environment).*
10. **Firmware Path Traversal & OOM Crash**: The individual OTA upload route blindly trusts the `{stn_id}` parameter without regex sanitization, allowing `../../etc/passwd` overwriting. Furthermore, it buffers infinite file sizes into RAM, easily crashing the Contabo VPS host if someone uploads a 2GB file. 
    *(Fix: Regex sanitize `[^a-zA-Z0-9]`, loop-stream uploads, enforce 2.5MB size limit).*
11. **Hardcoded API Keys / FTP Credentials**: All Spatika and Government (`KSNDMC`, `BIHAR_TRG`) passwords and keys are written in plaintext inside the `.ino` payload builders. Anyone intercepting a plain-HTTP OTA binary (over unencrypted 2G) gets all the keys. 
    *(Fix: Move to `user_config.h` for compile-time stripping).*
12. **Raw SQL Exception Leaks**: Uncaught database crashes dump raw SQLAlchemy code structures and table names directly into the browser. 
    *(Fix: Implement generic HTTP 500 template wrappers).*

---

## ✅ TIER 3: RELIABILITY & CLEANUP — ALL FIXED / CLOSED

13. **JSON Array Truncation Recovery Trap**: The 1280-byte `jsonBody` on the ESP32 doesn't have enough headroom. Expand buffer securely to `1536` bytes. **[✅ FIXED / no longer applies: the payload is built in `http_data[350]`; the largest packet is about 220 bytes]**
14. **Python In-Memory Session Devourer**: User login session tokens are stored in `SESSIONS = {}` with zero expiry logic. **[✅ CLOSED: old Contabo server, not used (see Phase 2); it had moved to SQLite sessions with 7-day expiry]**
15. **Atomic RTC Time Synchronization**: `current_hr` and `current_min` are read from the RTC and written independently across threads. Needs a Mutex to prevent ghost 12:59 boundary timestamps. **[✅ FIXED: the time fields are written and read under `rtcTimeMux`]**
16. **Wind Spike Filter**: Lower the instantaneous logic filter from `100 m/s` (Category 5 Hurricane) to `35 m/s` to organically filter out long wire cable bounce on the TWS configurations. **[✅ FIXED: windSpeed.ino, `cur_wind_speed > 35.0`]**
17. **Stale Zombie TCP Disconnects**: Clear `diag_http_fail_reason` securely at the start of the `send_http_data` sequence so a stale error string left over from 15 minutes ago doesn't unnecessarily trigger the highly aggressive AT nuke sequence. **[✅ FIXED: gprs_http.ino clears `diag_http_fail_reason` at the start of each send]**

---

## ✅ AIO9 7.03 AUDIT (2026-12-08) — FIXED IN 7.03

18. **Stuck busy flag kept the unit awake (H-1)**: the 24 h restart and the 5-min safety valve both sat inside the sleep gate, so a busy flag left set without a lock held (`httpInitiated`, `schedulerBusy`, `health_in_progress`, a manual SMS/GPS request, `sync_mode`) kept the unit awake until its battery was flat. **[✅ FIXED: loop() restarts after 20 min awake with no lock held, no OTA/SD install, WiFi off and no key for 10 min (`AWAKE_MAX_MS`); a time check while awake only]**
19. **Keypad date/time not range-checked (M-1)**: a typo went to the RTC, which then read as invalid; a unit with no signal stopped logging. **[✅ FIXED: lcdkeypad.ino, INVALID DATE / INVALID TIME]**

The audit was targeted (locks, modem flags, sleep, restarts, packet sizes, SMS permissions, registration, sensors, clock setting); the data path was reviewed in full for 7.02. Not yet run on a unit.
