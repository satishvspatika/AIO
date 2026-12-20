# ESP32 review, area by area

1. **Power and sleep.** Every path from wake to deep sleep, and everything that can hold it awake (locks, busy flags, keypad,
   WiFi). Modem shut down before its power is cut. Wake sources: timer, key, ULP. A key or a slot arriving during the
   shutdown. Current peaks: the modem draws up to 2 A, so brownout hits during a send: what was not yet saved then?
2. **Battery going and coming back.** Falling through 3.4 V in the middle of a send, an update, a flash write; hovering at the
   limit for a day; back after a week flat (clock lost, RTC memory lost, NVS and files kept). First slot after it: right
   time, right day total, stored records sent. Units with nothing on the battery pin.
3. **Restarts.** Each ESP.restart, abort and watchdog path: rain counts, the slot's record, backlog pointer, trial state.
   Is each wanted restart marked as asked for (`fault_guard_asked`)? Can it repeat for ever?
4. **Tasks and locks.** Every value two tasks, an interrupt or the ULP write. Order of locks; given back on every way out; what
   happens when it is not had in time (must not lose the record). Multi-byte values read in two halves. The two cores
   really do run at once.
5. **Modem (SIM7600, A7672S).** Boot, AT, SIM, registration, APN and bearer, socket and HTTP (both methods), answers split over
   reads, unasked lines in the middle of an answer, "+CME ERROR", an operator's web page instead of the server. SIM
   refused, out of balance, changed. 4G to 2G and back. Each retry has a limit and an end.
6. **Records.** Slot timing, duplicates, gap fill (same day, day before, after a clock change), power cut between two
   writes, flash full, file not opening, backlog pointer past the end, strikes, set aside.
7. **Clock.** DS1307 silent, stopped, invalid; time from network, GPS, SMS, keypad; put back or forward over a slot,
   over 08:30-08:45, midnight, month and year end, 29 February.
8. **Rain and sensors.** Counting through sleep, reset and update; debounce; resolution change; day total at 08:45; wind pulses
   (2 a turn); values out of range; a sensor that comes back.
9. **Updates.** Offer, pieces, check, type, install, trial, going back; power cut at each step; too big for the slot; same
   version again; change of network (KSNDMC, Bihar, Spatika).
10. **Remote control.** Who may send, age, damaged text, twice, two in one slot; signatures; a setting that could cut the unit
   off and its way back.
11. **Memory and wear.** Longest input against each buffer, stack on the worst path, `String` and malloc in loops, NVS and
   file writes per day.
12. **Display and keypad, WiFi page.** Left in the middle of an edit, time-out, both displays, values typed wrong.
13. **What the office sees.** Are faults visible there before a visit is needed?

## How to judge a finding

Report it only with: file and line; the exact order of events (task, slot, clock, battery, modem, card); what is lost or
stuck; what gets the unit out of it. "Could be cleaner" is not a finding. Say which configurations it is true for.
