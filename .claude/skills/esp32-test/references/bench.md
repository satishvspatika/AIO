# ESP32 on a test unit

Ask which unit, and whether it sends to a real server. Serial log: `bench/tools/nightlog.py <port> <seconds> <file>` (DEBUG build,
115200). Build one: `bench/tools/quick.sh`. Without a cable: the office page (last contact, slots sent, waiting, errors).

| # | Do | Right when |
|---|---|---|
| B1 | Run 24 h untouched, 08:45 included | 96 of 96 slots, none twice with other values, no restart; `data_check.py` clean |
| B2 | Cut the power during a send (after "stored", before the answer) | that slot arrives later, the same values |
| B3 | SIM out for 2 slots, back in | no restart loop; registers; stored records follow |
| B4 | Antenna off or no-coverage for 4 h, back | hourly full tries only; all records sent in order afterwards |
| B5 | Battery input (bench supply) down to 3.2 V for 3 slots, up to 4.0 V | stored only, modem off; the first slot after it is normal and the backlog goes |
| B6 | Supply hovering at 3.40 V for 2 h; supply off 10 min, on | no restart loop, right time, day total kept |
| B7 | Office update; cut the power half way; again | goes on from where it stopped; "Updated"; tips kept |
| B8 | TWS: unplug and refit the sensor | shown as missing, then normal by itself |
| B9 | Keys: start an edit, leave it; press a key as the unit goes to sleep | nothing saved; screen comes back; next slot normal |

Put back everything changed, and write which tests ran on which unit and build in `Claude.md`.
