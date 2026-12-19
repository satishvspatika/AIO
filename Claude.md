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

---

## ✅ AIO9 7.04 AUDIT (2026-12-14) — FIXED IN 7.04

20. **Backlog stuck behind one record the server answers without accepting**: an HTTP 400/500 or an unknown reply counted as a network failure; the backlog stopped at that record in every slot, for good. **[✅ FIXED: `send_at_cmd_data` returns 4 (answered, not accepted), both methods; the backlog loop gives it a strike once a slot (only when something reached the server that slot) and after `BACKLOG_STRIKES_MAX` (3) moves it to `/rejected.txt` (`backlog_set_aside`, kept, 2 x 16 KB). Outright rejections (3) go there at once. `bk_answer_action`, gprs_http.ino; test bench/tests/test_v704.cpp]**
21. **Slot record lost when the send never started**: modem lock timeout, bearer recovery failure, and the early returns of `prepare_data_and_send` left the record in the day file only. **[✅ FIXED: `queue_slot_record` / `live_record_not_delivered` (gprs_http.ino); `success_count` set on every return; the SIM is still read when the bearer fails]**
22. **SMS inbox over 2 KB stopped VARSHA commands for good**. **[✅ FIXED: a list not read to its end is split safely (`sms_split_inbox(.., complete=false)`: only messages followed by the next header), up to 4 a slot handled and deleted; the rest drained off the UART (`sms_drain_list`); `waitForResponseNoFlush` returns when its buffer is full]**
23. **Crash-loop guard could switch the scheduler or GPRS task off until a power cycle**. **[✅ FIXED: essential tasks are never skipped; after 3 overflows in a row the unit sleeps 15 min (`crash_loop_rest`) and tries again; the stack-overflow hook calls `esp_system_abort` (no `vTaskDelay`/`ESP.restart` in the context switch)]**
24. **BME fallback never read** (i2cMutex taken twice by the same task). **[✅ FIXED: tempHum.ino]**
25. **Records marked queued when the write failed** (all backlog writers). **[✅ FIXED: one writer, `backlog_append_locked` (whole line checked); `last_unsent_sampleNo` set only on success]**
26. **Cycle closed with the slot's send still pending** (race with the scheduler, or modem lock not taken). **[✅ FIXED: gprs_core.ino closes the cycle only when `sync_mode` is not `eHttpBegin`]**

27. **A floating battery pin could keep a unit in Survival Mode for good** (some units have nothing on GPIO33; a steady floating reading could mark the unit "divider fitted", and a marked unit never tried a send). **[✅ FIXED: every unit tries the first low slot and every 8th (`gprs_bat_slot_decide`); on a marked unit a delivered try sends the slot and backlog but Survival Mode carries on; test bench/tests/test_gprs_bat.cpp]**
28. **Battery checks on updates and SMS** (user: OTA and SD updates with no battery check). **[✅ FIXED: no battery check for SD card install, status/GPS SMS; a slot the OTA needs (`ota_wants_slot`: download, install, trial, check due) is never a Survival Mode slot; "GPRS BATTERY LOW" warning only on marked units]**
29. **A record sent twice could differ** (user: duplicates are acceptable in the worst case, different data is not). **[✅ FIXED: the live send uses the signal stored in the record (was the signal at send time); a failed live send queues the stored line itself, not one rebuilt from parsed values]**
30. **Method 2 result line read before it had arrived** (a 200 split in two was taken for a failure and posted again). **[✅ FIXED: reads until the +HTTPACTION line ends, 1 s at most]**

Also in 7.04: server answers (3/4) no longer trigger radio resets or the hourly modem power cycle; Method 2 reads the HTTP status from its own field; dual-server mode keeps the first server's result. Not yet run on a unit.

## ✅ AIO9 7.04 FULL REVIEW (2026-12-14, user: "check everything including all the loops ... remove stale code ... production worthy")

31. **Fixed in the line-by-line review** (not yet run on a unit):
   - Flash-full cleanup never deleted anything (core 3.x `File::name()` has no leading "/"): scheduler.ino adds it.
   - Previous-day gap-fill records set the duplicate mark, so today's record of the same slot number was skipped: they no longer set it.
   - Keypad/SMS jobs could overwrite a slot's pending send (`eHttpBegin`): `manual_mode_set`, sms_remote.ino, gprs_core.ino never overwrite it; an SMS refused while the modem was busy no longer leaves `eSMSStart` (an unrequested status SMS later).
   - CLEAR BACKLOG / DELETE DATA / station-ID or resolution wipes: `backlog_wipe_locked` (pointer cut counted) and `spiffs_wipe_locked` (collect names, then delete: deleting while walking skipped files).
   - Method 2 delivered rule is now the same as Method 1 (2xx, no rejection); no backlog recount under the file lock after a send (5 s self-stall).
   - CLBS (GPS) answers only set the clock; they no longer rewrite last-record / signature files.
   - rf_res NVS and files written only when the value changes (was every wake).
   - Boot-time install of /firmware.bin from SPIFFS removed (would install old firmware); leftovers deleted.
   - Mutexes: no stray give after create; a mutex that cannot be created restarts the unit; scheduler/gprs/rtc task creation is checked.
   - Modem: after a radio refresh the SIM and registration waits now ask (`AT+CPIN?`, `AT+CREG?`; before, nothing was asked and the last activation never ran); APN profile CID 1 written only when it differs, CID 8/9 cleared only when set, the SIM forbidden-network list written once a day at most (all were every slot: modem/SIM flash wear); an empty CCID line in /apn_config.txt no longer matches every SIM.
   - Station-ID change on an idle unit shows ACQUIRING GPS and now really sends the GPS report (was `eHttpStop`).
   - SD card install holds the file lock across its restart (as the OTA install).
   - A key pressed while the unit shuts down for sleep (modem power-down ~10 s) cancels the sleep and resets the modem state so the next slot starts it (user saw INITIALIZING, then the unit slept).

32. **Sleep and wake traced across tasks** (2026-12-14, user: "why didn't you catch this bug?": the first review went file by file and missed tasks acting at the same time). Fixed, not yet run on a unit:
   - Sleep sequence (`start_deep_sleep`, global_functions.ino): checks the modem/file locks and a real key press (`key_press_ms`, set only by the keypad task for a real key; Nuvoton: also a key byte waiting on Serial1) when it starts and again after the modem shuts down. Every cancel goes through `sleep_cancel` (status back to IDLE; screen redrawn by the keypad task via `lcd_reassert`, as the sequence may have blanked it).
   - `graceful_modem_shutdown` returns false and leaves the modem on when another task holds the modem lock (it used to skip AT+CPOWD and cut the power anyway, in the middle of that task's send); the sleep is then called off. The lock is held through the power cut.
   - Unit awake across slots (keypad or WiFi): a slot that ended store-only, or with the modem shut down for a sleep that was called off, kept that state, and every later slot only stored its record. The GPRS task now gives each slot's send (`eHttpBegin`) one fresh modem try, and a key SEND STATUS / GPS request too (gprs_core.ino). Pin 26 is a power enable, so starting an already powered modem is safe.
   - OTA trial on a unit stopped by SMS (VARSHA STOP, was the open item 10): it sends no records, so the trial never ended (neither kept nor given back) and the unit checked the office every slot. Now an answer from the office confirms the new image; no answer in 8 checks in a row and it goes back (ota_esp.ino `muted_trial_misses`).
   - Nuvoton screen blank at timeout with the light on: the board has no backlight command in this driver (`noBacklight()` sends 0x08 = display off). Hardware/Nuvoton behaviour, not changed.
   - Dead code removed (about 450 lines): `wired`, unused timers/ISRs, analyzeFileHealth, checkRainfallIntegrity, removeFilesFromSPIFFS, delete_multiple_files, markFileAsDelivered, drainUntilQuiet, parseHttpDate, send_at_cmd, skip_*_task, last_ftp_unsent_sampleNo, the OTA battery wait branch.

33. **Flash space and memory check** (2026-12-15, user: "make sure we dont have a memory overflow or space issue causing issues later"). In 7.04 (rebuilt; new sizes, CRCs and image IDs in RELEASE_NOTES_v7.04.md). Not yet run on a unit:
   - Day files were removed only below 4 KB free; a day's gap fill needs up to ~6 KB (4 MB boards fill in ~9-10 months, 8 MB in ~2.5 years). Now 10 % free (at least 64 KB) is kept; at most 2 removals a slot (10 under 16 KB free); with no old day file left the slot record is still written while there is room (was skipped). scheduler.ino "Filesystem Space Protection".
   - The boot-time file walk (crash leftovers, legacy names) runs only after a power-on or restart, not on every wake from sleep (`initialize_hw`, `rr != DEEPSLEEP_RESET`).
   - compile.sh checks each flash size's own app slot (was the 8 MB limit for all).
   - Checked, no change: worst-case task stacks from the compiler call graph (every task has spare); 73 KB of 320 KB RAM static; the heap starts fresh at each sleep (and the 20-min awake restart); 4 MB builds fit (TWS 92 %, TRG 91 %); an OTA image bigger than the slot is ignored before download.

## ✅ AIO9 7.06 (2026-12-16): commands from the office page

34. **Office commands** (user: the VARSHA GET_ commands from the office page, as SMS is unreliable). Not yet run on a unit:
   - `office_cmd_step` (ota_esp.ino, called in gprs_core.ino before `ota_slot_step`): once a slot after its record, `GET /lpc/cmd`; STATUS, GPS, CONFIG, UPDATE, up to 4 a slot. None changes a setting (plain HTTP): settings stay with SMS.
   - Battery: one connection try for the slot's question (two for an answer); after 4 unanswered questions in a row none until an update check or SEND STATUS gets through; none below 3.7 V on a unit known to have the divider.
   - Review before commit: a command whose answer never arrived (or that restarted the unit) was offered every slot for 48 h and held up the ones behind it; the office now offers one 8 times at most.
   - Office page: `lpc_ota.py` (AIO_LPC/ota_server) "Commands" page and station card. Test: bench/tests/test_office_cmd.cpp.

35. **Whole-project check for battery drain, stops, loops and unhandled faults** (2026-12-16, user: "check again ... the project as a whole"). In 7.06. Host-tested and built only; not yet run on a unit:
   - Restart loops had no pause unless the fault was a stack overflow: `fault_guard.h` counts restarts in a row without a normal sleep (RTC_NOINIT); at 4 the unit sleeps 15 min (`deep_rest`, key wake, rain still counted) and tries once per rest. Cleared by a normal sleep, an OTA/SD image change and restarts asked for by keypad or SMS. Test: bench/tests/test_fault_guard.c.
   - Clock chip dead or with no valid time: restarted for good without sleeping. Now rests (`clock_rest`, rtcRead.ino): 15 min, then 1 h; not while the unit is in use or a slot is open.
   - No SIM (13 slots) / no registration (10 slots) restarted the ESP32 in the middle of the slot and lost that slot's rain and wind: now `modem_cache_clear()`, no restart.
   - Flash: 3 mount tries before a format (one failed try erased all records); watchdog off this task during the format; one format per restart.
   - Backlog: a pointer that cannot be saved stops the backlog for the slot (was: same record again, or no end on a blank line); a failed pointer write keeps the old pointer.
   - SIM refused by the network: detach/attach at most 3 times a slot.
   - NOT changed: a day file that exists but cannot be opened is retried every 5 s until the 20-min restart (removing it could delete good records); no back-off in a long no-coverage outage (user to decide); a crash or watchdog in the middle of a slot can still lose that slot's rain.

36. **ESP32 and LPC checked together against the faults of earlier versions** (2026-12-16, user: "from all firmware development cycles ... fix all remaining issues"). Not yet run on a unit:
   - ESP32: no further change after item 35; all 11 builds OK with no warnings, all host tests pass.
   - LPC 7.06 (AIO_LPC, details in docs/SYSTEM_DESIGN.md section 9): a card read error deleted the backlog with unsent records in it; an SMS list over 2 KB stopped SMS commands for good (item 22 here, never carried over to the LPC); a flash record that could not be marked was sent up to 15 times a slot; two tasks could use flash at once. CTRL v1.18 unchanged.

37. **Audits by other models** (2026-12-16, user: "audit your design using different models for both the projects", then "fix all the real issues the audits found"). ESP32: both audits finished; every finding checked in the code and fixed in 7.06. Host-tested and built (11 builds, no warnings); not yet run on a unit:
   - **Record written but its send cut off** (brownout, crash, power cut during the send): after the restart the slot counted as a duplicate and the server never got it. Now a mark in NVS (`live_mark_*`, global_functions.ino) is set before the write and cleared when the record is delivered or queued; the next slot that runs queues a marked record.
   - **SYSTEM 3 previous-day fill** had no parsing block: whole days filled again with zero rain. Fixed (scheduler.ino). SYSTEM 3 was not in the 7.04/7.05 packages.
   - **Back exactly at 08:45**: the day before was never filled (its 08:30 record included). The previous-day fill now runs after both branches; the slot's own texts are put back after it.
   - **File lock busy at the day-file check** lost the slot's record and rain: now 15 s, then the counts go back and the slot is taken again. The keypad log view gives the lock back before its 5 s display (also: line buffer, month check).
   - **OTA image that hangs and restarts itself** was never given up: restarts nobody asked for now count as trial crashes (3). `fault_guard_asked()` marks the keypad/SMS ones.
   - **Fault guard**: cleared only just before the sleep itself (a fault in the shutdown steps counts); no second rest after the early one.
   - **Old backlog pointer** left by a power cut between two deletes: removed when a new backlog starts.
   - **A web page instead of the server's answer** (operator page, HTTP 200) counted as delivered: not any more, unless it contains Success. KSNDMC servers only (all 761 logged answers say Success); the Bihar and Spatika answers have not been seen, so a page from them still counts as delivered: look at one Bihar answer before widening the rule. Both methods; the same on the LPC.
   - Tests: bench/tests/test_live_mark.cpp, test_fault_guard.c.
   - **Second Sonnet audit** (the fixes above and the LPC parts not read before): no regression; real findings fixed: a slot taken again (file lock busy, day file not opening) counted "delivered nothing" at each try, 8 tries gave up a good image on trial (`closed_for_idx`, scheduler.ino), and its rain noise limit and wind average were for one slot even after missed slots (`cap_time_before`); a UCS2 SMS over about 41 characters was cut and could not be read (`sms_copy_body`); an advert with a '#' got an UNKNOWN COMMAND answer (now only office numbers, or with VARSHA in the text).
   - Not faults: SMS SET_TIME over a rain-day change (the CTRL starts the new day's total at the next slot); the CTRL loader screen waiting for JP1+JP2 to come off (the normal firmware must not start with them on).
   - LPC: see AIO_LPC/docs/SYSTEM_DESIGN.md section 9. The rain total given back to a restarted CTRL (`$T`) is checked on the LPC1768 since 2026-12-16 (no CTRL change). A TWS record goes out without temperature/humidity too (as 0.0; user, 2026-12-16).

38. **Final audit before the release for testing** (2026-12-17, user: "one final audit by going through entire project"). Every ESP32 source read once more. Host-tested (`bench/tests/run_all.sh`, 21 tests) and built (matrix v706c, 11 builds, no warnings); not yet run on a unit:
   - **A damaged backlog line wrote over the stack** (gprs_http.ino, the old FTP-form parse, all systems): `%[^;]` without a limit into 20 bytes. The pointer does not move past a line that crashes the unit, so it could crash at the same line every slot. Now `%19[^;]`: the line is skipped. Test: bench/tests/test_bad_line.sh (fails on the old code).
   - **Server 1 on trial**: in a slot with no new record the backlog went to the server that had not stored a record yet. Now to the old one (`server1_use_old`, send_http_data).
   - **Power-on with a later slot in the day file** (clock put back): the slot's record was never made (scheduler.ino, gap fill condition).
   - `signature.txt` and `calib.txt`: a damaged, longer file was copied past its buffer (AIO9_5.0.ino, lcdkeypad.ino).
   - **Two SET_RF_RES in one slot** (0.25, then 0.5): the second was answered "ALREADY 0.50" against the old value and the unit came back at 0.25 (sms_remote.ino; test bench/tests/test_rf_res.sh).
   - SET_RF_RES answers by the NVS write (what is read first at boot).
   - The unit's WiFi page: the file search listed nothing, the first file in flash was left out of the lists, and the sensor bus was held while the page was sent.
   - Left as is: OTA images go over plain HTTP with a CRC only.

39. **Settings the office can change and that could lock a unit out** (2026-12-17, user: "is there any other gaps like this? fix all the gaps"). Every value kept in NVS gone through. Host tests `test_office_srv.cpp`, `test_to_bihar.cpp`, `test_office_cmd.sh`:
   - **STOP** is kept through restarts, power cuts, updates and ERASE_DATA, and only a RESUME that reached the unit ended it. Keypad: OFFICE SETTINGS shows SENDING STOPPED; SET, SET resumes (`office_item_set`, lcdkeypad.ino). Also in the Nuvoton SYS STATUS.
   - The same item, when not stopped and something was changed: SET, SET puts server 1, server 2, server mode, office address and office numbers back to the built-in ones (`office_settings_reset`, with modemMutex held). CLEAR or leaving it changes nothing.
   - **Office address** (SET_OTA_SERVER): a wrong one cut the unit off from commands and updates. office_srv.h: an address that never answered is dropped once the built-in office answers (4 tries, then the built-in one); one that did answer before is kept, and the built-in one is asked too after 12 misses in a row.
   - **Other network** (KSNDMC, Bihar, Spatika; `changed_network`): STOP, server mode and server 2 are cleared at the first start, before firmware.doc is written. The old records, the backlog and the day's total are wiped on every such change (until then only on a change to Bihar); the rain resolution goes to the default only on a change to Bihar.
   - GPRS battery known to be below 3.7 V: office asked for commands every 4 hours, not never (`office_cmd_low_slot`).
   - Left as is: a command that restarts the unit (RESTART, ERASE_DATA, SET_RF_RES) ends the "asks in the next 4 slots"; the next question is the hourly one.
   - NOT on the LPC: STOP and RESUME are by SMS only there (no office commands), so a stopped LPC unit that gets no SMS stays stopped.

## AIO9 7.07 AUDIT (2026-12-18, user: "go through each and every function ... no bugs ... office page professional"; reviewers: other models, read-only; every finding checked in the code before a fix; user: "fix it as and when you find issues")

40. **Found and fixed** (not yet run on a unit):
   - **An SMS could pass as one from an office number** (sms_remote.ino): its text could hold a whole "+CMGL:" header line with an office number, and the list splitter took it as a second message from that number (any office command: ERASE_DATA, SET_OTA_SERVER ...). Needs a CR LF in the text (an SMS gateway, not a phone keyboard). Now the list gives the indexes only; each message is read with AT+CMGR=<index> and sender, time and text come from that answer (`sms_parse_cmgr`); an index seen twice is read once. Test: bench/tests/test_v704.cpp (fails on the old code).
   - **Keypad** (lcdkeypad.ino, both displays): an edit or an "ARE YOU SURE?" (DELETE DATA, CLEAR BACKLOG, RF RESOLUTION, OFFICE SETTINGS, SD FW) left open is forgotten when the field is left or the screen times out (`ui_forget_pending`): one SET later, or the key that wakes the screen, could save old typing as the station ID (wipe) or delete without the question. Station ID typed is checked with the boot rule (2-14 letters, digits, '_', not all zeros) before anything is wiped: INVALID ID. INVALID DATE / INVALID TIME are now drawn (the pause came before the drawing). Date/time set: the typed values go to the clock (not globals read again), the clock change is noted for the health report as by SMS, and the bus lock is no longer held while waiting for the file lock. CLEAR BACKLOG says BUSY: TRY AGAIN when the file lock was busy (was BACKLOG CLEARED). RF RESOLUTION: the wipe and restart no longer depend on the LCD lock; the same value wipes nothing. Matrix: TURN OFF LCD uses the locked, deferred cut with the I2C reset (was a direct cut).
   - **Long outages** (user's open item from 7.06, reviewer measured it): registered but nothing delivered for an hour: one quick try a slot, the full effort (3 sends, radio refresh, bearer recovery: 5-7 min) once an hour (`OUTAGE_FULL_EFFORT`, gprs_http.ino). Not registered for 4 slots: 6 registration tries, not 24; for 12 slots (3 h): the modem only in the hourly slot (`reg_fail_slots`, `no_network_rest`, decided in the scheduler as Survival Mode so the record is queued; a key or SMS request still starts it; not a slot the OTA needs). Records are stored every slot and go out with the backlog.
   - Modem small: after the hourly modem power-cycle the slot no longer runs SMS, office and update steps on an unregistered modem (`modem_reset_this_slot`); Spatika 62 s hold read the backlog's data mode left from the slot before (unit awake across slots); the zombie test matched "706" in the length field of the HTTP answer (now the status only); Method 2 also takes "REJECTED".
   - **TWS crash at a cut day-file line** (scheduler.ino, SYSTEM 1/2/3): the last-record field parse called strchr on NULL after a missing comma: a power cut while the day's first record was written crashed the unit every slot until 08:45 (no records). Every step guarded.
   - **A rain tip lost at a wake** (AIO9_5.0.ino): the counts were read before the ULP program load and written back after it, so a tip counted in between was lost. The load never touches them (words 512+); removed.
   - **Clock put back within a day**: a slot already in the day file got a second record with other values (sent too). Now taken as a duplicate (`last_sampleNo >= sampleNo`, all systems); its tips go to the next new slot. Reverses the 7.06 "later slot in the file" record (user rule: the same data twice is acceptable, different data is not).
   - Flash cleanup took any name with "_20" (lastrecorded_2012.txt of a station 2000-2099): now only _YYYYMMDD.txt day files.
   - **OTA trial**: a good image went back after 2 h without coverage (store-only slots counted) and was never taken again. Now only slots that reached the network count (`trial_missed_slots`, 8); a trial with nothing delivered at all ends after 20 h (`OTA_TRIAL_MAX_SLOTS`, before the 24 h healer restart).
   - **firmware.doc** is written after the type-change wipe (a power cut in the wipe wiped nothing at the next start); an empty or damaged firmware.doc is no longer taken for another type (it wiped all records).
   - Not changed: saving the OTA install phase before the boot switch (a power cut then would block a good image for good; today's case heals itself).
   - Small: SD copy works in batches (only the first 128 files, the oldest days, were copied and it said done); ERASE_DATA's wind reset under `windMux`; the clock resync never overwrites a slot's send request; the 3-minute idle limit is by the last key (it never fired, so a ghost key wake stayed awake to 5:15); ADD_NUM / DEL_NUM take one number only ("9980945474 2" added 8094547472); GET_CONFIG puts SENDING STOPPED first (it was cut at 160 characters); SET_SERVER_2 without a key keeps the old key in NVS too (RAM kept it, NVS got "").
   - **Office command question signed** (O2): anyone could ask /lpc/cmd for a station, read its signed command and use up its 8 offers, and an unsigned BADSIG cancelled any command. The unit now signs its question (`h=`, "AIO9Q1|<id>|<z>") and its BADSIG (`gb=`); the office (lpc_ota.py, `qsig`) answers CMD NONE, changing nothing, to an unsigned question for a station that has signed once. Works with the old page and with 7.06 units. Office page also (prepared, the user deploys): a whole-type send no longer turns stopped ('hold') stations back on; a check-in with an unknown type or odd version no longer rewrites the station. Test: bench/tests/test_office_cmd.sh.
   - **Rain tips lost at every update** (P1): the install restart re-anchors the counters, losing the tips since the last slot. They are now handed to the new image in NVS "keep-tip" (`keep_tips_handover` / `keep_tips_take`, ota_esp.ino), taken only by the image with that ID and cleared by any 7.07+ image (never added twice; an older image never reads them). Go-back and SD install unchanged.
   - Keypad task waits for the flash mount before reading calib.txt (`spiffs_ready`; it read during a format). Unit WiFi page: routes added once (they were added again at every WiFi start), server and mDNS closed when WiFi goes off, year/month/search values cleaned (they went into the page as typed), a wifi_pass.txt under 8 characters falls back to the built-in password (was an open network or none).
   - Dead code removed: 22 unused globals (chipSelect, rf_cls_ram_*, time_to_sleep, new_file, httpContent, startptr, ht_data, gprs_payload_len, reg_*/rssi_* parse leftovers, date_now/time_now, the FTP counters, gprs_2g_slots_count), `firmwareUpdated` (never set: its FW-UPD report never went), the closing-data send mode (never set), the raw-IP DNS fallback branch and its URL (never switched on since v5.75), a second copy of the ghost-key check in loop().
   - Second batch (items of the 18 Dec plan): a backlog record that never gets an answer, in slots where other records got through, gets a strike and is set aside after 8 (`BACKLOG_NOANSWER_MAX`; it stopped the backlog for good); the trial check and the update steps never use the update state at once (`ota_confirm_running`, spare_mux); the live mark set/clear under `liveMarkMutex`; NOT ALLOWED SMS replies once an hour per number; SET_TIME by SMS is aged by the unit's clock when the network time cannot be read (the check was skipped); WiFi page files sent in 1 KB pieces each under the file lock (`web_send_file`), the file walk and log search locked, TWS units show temperature, humidity and wind of the last record, the page reads the scheduler's current day file, the WiFi password is no longer printed; the keypad log view in edit no longer keeps the screen (and the unit) on without keys; a previous-day fill is queued only once it is in the day file; SYSTEM 3: 30 s without a valid pressure reports it missing (kept the last value for ever).
   - **Solar voltage** (user, 2026-12-18: "change all to 7.20"): one function, `solar_volts` (global_functions.ino): divider 620K/100K = 7.20 with the chip's ADC calibration, 0 V when nothing is on the pin. Was 7.80 at the start and 6.119 in the slot and the status SMS (7.20 x 3480/4095, left over from an old full scale: 15 % low). Not in the data packets. One meter reading on a Matrix unit still to confirm it.
   - **Wind on TWS units: 2 pulses a turn** (user, 2026-12-18: "keep it as 2 which has been there"): as user_config.h, the 7.01 and 7.06 releases and the LPC units. build_all_configs.py built TWS with 4 since v6.49 (half the wind); it now uses 2 too. Not counted on a sensor.
   - **Office page** (lpc_ota.py, AIO_LPC; prepared, the user deploys): every form that changes something carries a token made from the login (`form_token`) and a post from another site is refused (403); log out by the button only (a link could log you out); a HEAD to a unit address no longer writes a check-in; a fault shows a plain "Something went wrong" page; expired logins removed. Sending: a whole-type update needs a "Yes, every one: N stations" tick with the count shown (stopped ones left out), the firmware list starts on "Choose the firmware…", the answer says how many got it; RESTART, server mode, server 2, server defaults and DEL_NUM need the confirm tick; server and office address commands go to one network at a time; a new station ID already used on that network is refused; "Add a station" of an AIO9 type stores it as the unit checks in (E001982). New: "Find a station" box in the top bar (one match opens it). Test: bench/tests/test_office_cmd.sh (page safety checks added).

## AIO9 7.07 bench tests on 001981 (2026-12-18, by the office page)

41. **Run on 001981** (BIHAR TRG Matrix, DEBUG builds #77, #78): signed office commands; STOP, settings, RESTART, still stopped, RESUME; same-version OTA (download, install, trial); records sent each slot. Found and fixed:
   - **Trial confirm refused by its own lock** (7.07 regression): the update step's confirm (ota_confirm_step) refused while the step held `ota_step_running`; the scheduler confirmed next slot and, the trial over, no check went: the page showed "On trial" up to 12 h. Now `ota_confirm_locked` in the step and `ota_kept_to_report` (one more check after any confirm). Proven on 001981 with build #78: installed 14:11, "Updated" 14:17, in the slot of its first record.
   - **Daily report "98 of 96 sent"** (seen on 001981): a record sent twice (answer lost, or restarted during the send) counted twice, and could hide a slot that never went. Each slot of a day counts once now (`hd_first_delivery`, health_day.ino; own NVS key, so the day's figures go on over the update). Test: bench/tests/test_slots_once.cpp. 11 builds OK (v707n), not yet run on a unit. Office page: "not sent" is never below 0 (older firmware).
   - **SIM_NUMBER** (new, user): office/SMS command; own number by AT+CNUM, or a USSD code the office gives (not roaming, 3 a day, AT+CUSD=2 always); test SMS only to an office number; ICCID (`sim=`) and number (`mob=`) in status and daily report. sim_number.h, test_sim_number.c. On 001981: the SIM stores no number; ICCID reported; test SMS delivered.
   - Office page (AIO_LPC): SIM_NUMBER command, station Mobile number / ICCID, typed-in number, SIM change noted, search by number (0c7263b, deployed); Cancel in the live lists had no form token (e8c1d5f, not pushed yet).
   - Open: automatic mobile numbers need a receiver with a known number (user rejected manual lists/codes): a spare board with a SIM at the office, or an SMS gateway number (user to choose).

42. **Review of the changes made after the 7.07 audit** (2026-12-19, user: "review the changes made after the audit"; SIM_NUMBER, trial confirm, slots once, solar, wind, office page SIM part). Three small faults, no record or rain lost. Fixed, 24 host tests and 11 builds OK (v707rev), NOT in the production 7.07 on the six test units:
   - `ota_kept_to_report` had no limit: with the office down after an update, it was asked in every slot. Now 8 tries, then the twice-a-day check.
   - A stopped unit's update, confirmed by the office's answer, showed "On trial" up to 12 h: it now checks in once more too.
   - A USSD answer with a line break in its text was cut there and the number missed (`sim_cusd_complete`, sim_number.h; test_sim_number.c).

43. **Battery, slots sent today and records waiting with the hourly question** (2026-12-19, user). One field on the question the unit already asks (`u=<battery>,<MET day>,<slots sent>,<waiting>`, `health_append_hourly`, health_day.ino): no extra connection. Office page (AIO_LPC lpc_ota.py `hourly_text`): "21 of 21 slots sent today, 0 waiting, battery 4.05 V" on the station page and in the station list, against the slots due by then; taken from a signed question only. The hourly question itself stays hourly (user; measured 0-2 s each on 001981). Test: bench/tests/test_office_cmd.sh. Not yet run on a unit.

44. **New office signing key, and office commands on the LPC units** (2026-12-19, user: "i want all these 3 to be done"). The key (`SEC_OFFICE_CMD`, secrets.h) was shown once in a work log, so it is changed. ESP32 source not changed: the 7.07 files were built again (bench/work/matrix_v707key, 11 OK) and differ from those of 19 Dec 08:00 only in the key and the checksums. Order: office page deployed, `change_key.sh` on the server (it then takes both keys), firmware to the units, `change_key.sh done`. A unit with the wrong key still sends records and takes updates. LPC 7.07 takes the office commands too (AIO_LPC docs/SYSTEM_DESIGN.md); a stopped LPC unit asks once an hour, so item 39's "NOT on the LPC" no longer holds for 7.07. Not yet run on a unit.
