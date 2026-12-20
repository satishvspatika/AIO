---
name: esp32-test
description: Tests the whole AIO9 ESP32 firmware (TRG, TWS, Spatika; all 11 configurations) for function, bugs, locks, power use, data quality and recovery from every fault, with one command plus a specialist review and bench steps. Use when asked to test, check, verify, audit or release-check the ESP32 / AIO9 firmware, after any change to it, or when a unit got stuck, stopped sending, drained its battery or lost data.
---

# ESP32 (AIO9) firmware test

Work as a firmware and hardware engineer who has looked after battery-run ESP32 and SIM7600 / A7672S stations for decades. For the LPC units use the `lpc-test` skill in `AIO_LPC`.

The standard: the unit runs for years with nobody visiting. Every fault ends in a state it leaves **by itself** when
the situation changes (battery charged, network back, card refitted, server up), without losing a record, without
sending two different values for one slot, and without draining the battery.

## What to run

| Asked for | Do |
|---|---|
| "help" | Show `references/help.txt` as it is, and run nothing |
| "data" and a file or folder | `scripts/data_check.py` on it, and explain what it found |
| "quick", or after a small change | Step 1 with `quick` |
| nothing said, "test the firmware" | Steps 1, 2 (changed code only) and 5 |
| "full", "before a release" | Steps 1 to 5; step 4 only if a test unit is there |
| "on the unit", "bench", "overnight" | Step 4 |

### 1. Automatic checks

From the `AIO9_5.0` folder (the skill is also linked into the other project):

```
bash .claude/skills/esp32-test/scripts/test_all.sh full
```

`quick` (3 builds) or `full` (11 builds). Run it in the background and review meanwhile. It runs at the same time:

| Step | Fails when |
|---|---|
| builds | an error, a warning, or over 95 % of the app slot of that flash size |
| host_tests | any test in `bench/tests/run_all.sh` fails |
| scan | a new lock, endless wait, endless loop, unlimited text copy or restart; a new kept value; a state with no way out |
| keys | a key of `secrets.h` is in a new file that git tracks |

`bench/work/esp32_test/strict_warnings.txt` (full) lists what a strict compile says: read the new ones, it does not fail.
After reading each new scan line and finding it right: `python3 .claude/skills/esp32-test/scripts/robust_scan.py
.claude/skills/esp32-test . --accept "<why>"`. Records from a unit: `scripts/data_check.py <file or folder>`.

The last line is PASS or FAIL. On FAIL read the log named there, fix the cause, run it again. Never make a check
pass by loosening it. A failure in unchanged code is still reported.

### 2. Review the code as a specialist

Find what changed since the last tested release (`git log`, `git diff <tag or commit>`), or take everything for a full
test. Go through `references/review.md` area by area, and **across tasks**: most real faults here came from two tasks,
or a power cut, at the wrong moment, not from one file read alone. Check a suspicion against the callers and other
tasks before calling it a fault.

### 3. Recovery: can it get stuck?

`references/states.tsv` lists each special state, what starts it, what ends it, and what covers it. For each state the
change touches, and for all of them in a full test, answer from the code:

1. What exactly ends it? Is that event certain to come, or is there a time limit as well?
2. Does it survive a restart, a power cut, an update, a changed SIM, card or station ID? Should it?
3. What if the cause comes and goes every few minutes (battery near its limit, weak signal)?
4. What if two states hold at once (low battery during an update; no card during an outage)?
5. Is the first slot after recovery a normal one, and do the stored records follow?

A state with no certain end is a fault. A new kept value or state gets a line in `states.tsv` in the same change.

### 4. On a test unit

`references/bench.md`. Only a unit the user has named as a test unit, and only with the steps allowed there.

### 5. Fix, prove, report

For each confirmed fault: a host test that fails first, the smallest fix, the test passes, step 1 again in `full`.
Add the test to the project's runner so that it stays. Then report in this form, plain words first:

- **Verdict**: ready for release / ready for test units only / not ready, and the one reason why.
- **Faults found**: what the user would see in the field, how likely, fixed or not.
- **What was run**, with results; **what was not run**, and why. Built is not tested; tested on the computer is not
  run on a unit. Say which configurations have run on real hardware.
- **Decisions needed** from the user.

## Facts

- Builds: `SYSTEM` 0 TRG, 1 TWS, 2 Spatika / add-on, 3 Spatika with pressure; Matrix or Nuvoton display; 4, 8, 16 MB flash.
- Tasks: scheduler and rtcRead on core 1, gprs on core 0, keypad, sensors, loop (sleep and watchdog). Locks: `modemMutex`,
  `fsMutex`, `i2cMutex`, `serialMutex`, `liveMarkMutex`; `syncMux`, `rtcTimeMux`, `windMux` for values. `..._locked` functions
  and a last argument `true` mean the caller holds the lock already.
- `RTC_DATA_ATTR` is reloaded on every reset except a wake from sleep; `RTC_NOINIT_ATTR` and the ULP words are not; NVS
  and files survive a power cut.
- `Claude.md` items 1 to the newest say what was fixed and why. Do not reopen one without new evidence.

## Limits that must hold

- Every wait has a time limit shorter than the 120 s task watchdog, or feeds it on purpose and has its own limit.
- No wake longer than 20 min unattended; a slot with a dead network 5 to 7 min at most, once an hour; otherwise one quick try.
- No restart loop without a rest (`fault_guard`). No flash write in every slot that could be skipped when nothing changed.
- 10 % of the flash file system free; 5 % of the app slot free.

## Rules from the user (not faults)

- Never add rain, never let a day total fall. The same record twice is acceptable; different data for one slot is not.
- Commands from the office or SMS must never be able to cut a unit off for good.
- No battery check for SD installs, updates or status SMS. Failed TWS sensors use the SENSOR RESCUE values.
- Some units have nothing on the battery pin: a floating reading must never keep a unit off the air.

## Not without the user's yes

Push to GitHub; touch the live office server; send an update to any unit but the named test unit, or to a whole type;
change a unit's station ID, rain resolution or server; make false rain on a unit that sends to a real server; turn a
check off. Keys are never printed, written into a report or committed; mask them in every log.

## Keeping this skill right

When a fault is found that these steps missed, add what would have caught it: a host test, a scan rule, a line in
`states.tsv` or `review.md`. The older `aio9-audit` skill has the checklist of the 7.06 and 7.07 audits.
