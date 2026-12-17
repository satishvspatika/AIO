#ifndef SAFE_RTC_H
#define SAFE_RTC_H
// v7.06 (bench, 16 Dec 2026, station 1981 on 7.04): the clock driver must never be used before begin().
// RTC_DS1307 keeps a pointer that only begin() sets; now()/adjust() use it unchecked. On a key wake the
// LCD start-up holds i2cMutex for over 1 s, the boot code gave up on the clock after 0.8 s, and
// start_deep_sleep() then crashed in rtc.now() (LoadProhibited) and the unit restarted.
// Every use now sets the driver up first if that has not been done since the restart.
// Call with i2cMutex held, as for any use of the bus.
#include <RTClib.h>

class SafeRTC : public RTC_DS1307 {
public:
  // false: the chip does not answer. The driver is set up all the same: later calls cannot crash.
  bool begin() {
    const bool ok = RTC_DS1307::begin();
    ready = true;
    return ok;
  }
  DateTime now() { ensure(); return RTC_DS1307::now(); }
  void adjust(const DateTime &dt) { ensure(); RTC_DS1307::adjust(dt); }
  uint8_t isrunning() { ensure(); return RTC_DS1307::isrunning(); }

private:
  bool ready = false; // ordinary RAM: false again after every restart and every wake from sleep
  void ensure() { if (!ready) begin(); }
};

#endif
