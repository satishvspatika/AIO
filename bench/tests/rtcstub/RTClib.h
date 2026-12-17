// Stand-in for RTClib in test_safe_rtc.cpp: as RTC_DS1307, the device exists only after begin().
#pragma once
#include <cstdint>
struct DateTime { int v; explicit DateTime(int x = 0) : v(x) {} };
extern int begins, null_uses, chip_value;
extern bool chip_answers;
class RTC_I2C { protected: int *i2c_dev = nullptr; };
class RTC_DS1307 : RTC_I2C {
  bool dev() { if (!i2c_dev) { null_uses++; return false; } return true; } // the real one crashes here
public:
  bool begin() { static int d; begins++; i2c_dev = &d; return chip_answers; }
  DateTime now() { return DateTime(dev() ? chip_value : -1); }
  void adjust(const DateTime &t) { if (dev()) chip_value = t.v; }
  uint8_t isrunning() { return dev(); }
};
