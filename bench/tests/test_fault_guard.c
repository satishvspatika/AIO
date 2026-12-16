// v7.06: rests between failed starts (fault_guard.h, the real code).
//   cc -Wall -I../.. test_fault_guard.c -o /tmp/t && /tmp/t
#include <stdio.h>
#include "fault_guard.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

int main(void) {
  fault_guard_t g = {0x12345678, 0xDEADBEEF};           // power-on: the memory holds anything
  CHECK(fg_boot(&g, 1, 0) == 0);
  g.magic = 1; g.n = 50;                                 // other firmware ran before
  CHECK(fg_boot(&g, 0, 0) == 0);

  // a fault now and then, with normal sleeps between: never a rest
  for (int i = 0; i < 1000; i++) {
    fg_boot(&g, 0, 0);
    CHECK(!fg_rest_due(&g, 1) && !fg_rest_due(&g, 0));
    fg_clear(&g);                                        // reached a normal sleep
    fg_boot(&g, 0, 1);
    CHECK(g.n == 0);
  }

  // fails after the rest point of setup() every time: 24 h, 20 s a start, 900 s a rest
  for (int early = 0; early < 2; early++) {
    fg_boot(&g, 1, 0);
    long t = 0, awake = 0; int rests = 0, starts = 1, slept = 0;
    while (t < 86400) {
      if (starts > 1) fg_boot(&g, 0, slept);
      slept = 0;
      starts++;
      if (fg_rest_due(&g, 1) || (!early && fg_rest_due(&g, 0))) { t += 900; rests++; slept = 1; continue; }
      t += 20; awake += 20;                              // crashed again
    }
    printf("%s crash loop, 24 h: %d rests, awake %ld s (before 7.06: 86400)\n", early ? "early" : "late ", rests, awake);
    CHECK(rests > 85 && awake < 2200);
  }
  // then a start works
  fg_clear(&g); fg_boot(&g, 0, 1);
  CHECK(!fg_rest_due(&g, 0));

  // 8 restarts, the early rest, then a start that works: no second rest at the late point
  fg_boot(&g, 1, 0);
  for (int i = 0; i < 8; i++) fg_boot(&g, 0, 0);
  CHECK(fg_rest_due(&g, 1));
  fg_boot(&g, 0, 1);
  CHECK(!fg_rest_due(&g, 1) && !fg_rest_due(&g, 0));
  fg_boot(&g, 0, 0);                                     // it failed after all: rests at once
  CHECK(fg_rest_due(&g, 1));

  // a restart asked for is told from a fault (ota_boot_init reads it before fg_boot)
  fg_ask(&g);
  CHECK(fg_asked(&g) && fg_boot(&g, 0, 0) == 1 && !fg_asked(&g));
  g.magic = 0; g.asked = 1;
  CHECK(!fg_asked(&g));

  // the clock
  CHECK(clock_rest_seconds(0, 1) == 5 && clock_rest_seconds(1, 1) == 5 && clock_rest_seconds(2, 1) == 900);
  CHECK(clock_rest_seconds(0, 0) == 900 && clock_rest_seconds(5, 0) == 900 && clock_rest_seconds(6, 0) == 3600);
  CHECK(clock_rest_seconds(1000, 1) == 3600);
  printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
  return fails != 0;
}
