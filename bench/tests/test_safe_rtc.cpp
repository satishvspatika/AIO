// safe_rtc.h: the clock driver is never used before begin() (crash of 16 Dec 2026, station 1981).
// c++ -std=c++17 -Wall -Ibench/tests/rtcstub -I. bench/tests/test_safe_rtc.cpp -o /tmp/t && /tmp/t
#include "safe_rtc.h"
#include <cstdio>
int begins, null_uses, chip_value;
bool chip_answers;
static int bad;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)
static void fresh(bool answers) { begins = null_uses = 0; chip_value = 7; chip_answers = answers; }
int main() {
  fresh(true); { RTC_DS1307 r; r.now(); CHECK(null_uses == 1); }           // the old fault is reproduced
  fresh(true); { SafeRTC r; CHECK(r.now().v == 7); CHECK(begins == 1 && null_uses == 0); } // boot step skipped, then sleep
  fresh(true); { SafeRTC r; r.adjust(DateTime(9)); CHECK(chip_value == 9 && null_uses == 0); }
  fresh(true); { SafeRTC r; CHECK(r.isrunning()); CHECK(null_uses == 0); }
  fresh(true); { SafeRTC r; CHECK(r.begin()); r.now(); r.adjust(DateTime(1)); CHECK(begins == 1); } // set up once only
  fresh(false); { SafeRTC r; CHECK(!r.begin()); r.now(); CHECK(begins == 1 && null_uses == 0); }    // chip dead: no crash
  puts(bad ? "FAILED" : "safe_rtc: all OK");
  return bad != 0;
}
