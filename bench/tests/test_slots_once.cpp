// Each slot of a day counts once in the daily report (health_day.ino, hd_first_delivery)
#include <cstdio>
#include <cstdint>
#include <cstring>
#include "seen_t.inc"
#include "seen.inc"
static int bad = 0;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL %s\n", what); bad++; } } while (0)

int main() {
  hd_seen_t s; memset(&s, 0, sizeof(s)); s.magic = HD_SEEN_MAGIC;
  int sent = 0;
  auto send = [&](uint32_t day, int hh, int mi) { if (hd_first_delivery(&s, day, hh, mi, sent == 0)) sent++; };
  for (int i = 0; i < 96; i++) { int m = (8 * 60 + 45 + i * 15) % 1440; send(20261218, m / 60, m % 60); }
  CHECK(sent == 96, "a full day is 96");
  send(20261218, 8, 45); send(20261218, 8, 30); send(20261218, 0, 0);
  CHECK(sent == 96, "repeats are not counted");
  int today = sent; sent = 0;
  send(20261219, 8, 45); send(20261219, 9, 0);
  CHECK(sent == 2, "the new day starts at 0");
  CHECK(!hd_first_delivery(&s, 20261218, 10, 0, false), "the day before is still known");
  CHECK(hd_first_delivery(&s, 20261220, 8, 45, true) && s.day[0] + s.day[1] == 20261219u + 20261220u, "the oldest day goes");
  CHECK(hd_first_delivery(&s, 20261219, 9, 0, true), "count started again (clock put back): counts again");
  CHECK(!hd_first_delivery(&s, 20261219, 9, 0, false), "and once only");
  (void)today;
  printf("%s\n", bad ? "slots once: FAILED" : "slots once: all OK");
  return bad != 0;
}
