// v7.03 bench test: GPRS battery checks (global_functions.ino, gprs_bat_*), the real code cut out
// of the sources. From bench/tests, with T any scratch folder:
//   sed -n '/v7.03: GPRS battery checks/,/v6.56 H-4: one place/p' ../../global_functions.ino > $T/gb.inc
//   grep '^#define GPRS_BAT_' ../../globals.h > $T/gb_def.inc
//   c++ -std=c++17 -Wall -I$T test_gprs_bat.cpp -o $T/t && $T/t
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <map>
#include <string>

#define RTC_DATA_ATTR
static void debugln(const char *s) { (void)s; }
static void debugf(const char *f, ...) { (void)f; }

// NVS that survives a "restart"
static std::map<std::string, int> nvs;
struct Preferences {
  std::string ns;
  bool begin(const char *n, bool) { ns = n; return true; }
  void end() {}
  bool getBool(const char *k, bool d) { auto it = nvs.find(ns + k); return it == nvs.end() ? d : it->second; }
  int getInt(const char *k, int d) { auto it = nvs.find(ns + k); return it == nvs.end() ? d : it->second; }
  void putBool(const char *k, bool v) { nvs[ns + k] = v; }
  void putInt(const char *k, int v) { nvs[ns + k] = v; }
};

float li_bat_val = 0;
int current_year = 2026, current_month = 12, current_day = 8;

#include "gb_def.inc"
#include "gb.inc"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// a "restart": RTC_DATA_ATTR values here are plain statics, so reset them by hand like a reboot
static void restart() {
  gb_real_seen = false; gb_not_believed_day = 0; gb_real_run = 0; gb_low_slots = 0; gb_try_slot = false; gb_try_day = 0; gb_run_last_v = 0; li_bat_spread = 0;
  gprs_bat_load();
}
static void fresh_unit() { nvs.clear(); restart(); }

// one slot at reading v; delivered = what a normal (non-Survival) slot would achieve
static bool slot(float v, bool delivered_if_tried = true) {
  li_bat_val = v;
  bool survival = gprs_bat_slot_decide();
  gprs_bat_slot_close(survival ? false : delivered_if_tried); // closed at the next slot start
  return survival;
}

int main() {
  // 1. no divider, pin reads 0.2 V: never Survival, nothing blocked
  fresh_unit();
  for (int i = 0; i < 200; i++) CHECK(!slot(0.2f), "0.2 V slot %d in Survival", i);
  li_bat_val = 0.2f;
  CHECK(!gprs_bat_below(GPRS_BAT_LOW_V), "0.2 V blocks SMS");
  CHECK(!gprs_bat_below(3.7f), "0.2 V blocks OTA");

  // 2. pin reads 3.0 V on a unit not known to have a divider (user 2026-12-08: 2.5-3.4 V is
  //    Survival Mode with tries): first slot tries; delivers -> normal for the day; fails -> Survival
  fresh_unit();
  CHECK(!slot(3.0f, true), "3.0 V unproven: first slot is not a try");
  for (int i = 0; i < 50; i++) CHECK(!slot(3.0f), "3.0 V after a delivered try, slot %d in Survival", i);
  fresh_unit();
  CHECK(!slot(3.0f, false), "3.0 V unproven: first slot is not a try");
  for (int i = 2; i <= 7; i++) CHECK(slot(3.0f, false), "3.0 V after a failed try, slot %d not in Survival", i);
  CHECK(!slot(3.0f, false), "3.0 V: 8th-slot try missing");
  //    2.49 V: not a Li-ion, ignored
  fresh_unit();
  for (int i = 0; i < 50; i++) CHECK(!slot(2.49f), "2.49 V slot %d in Survival", i);

  // 3. no divider, pin reads 3.3 V (e.g. just after an SD update): the first slot is a try; it
  //    delivers -> normal for the day
  fresh_unit();
  CHECK(!slot(3.3f, true), "first slot after a restart is not a try");
  for (int i = 0; i < 50; i++) CHECK(!slot(3.3f), "after a delivered try, slot %d still in Survival", i);
  li_bat_val = 3.3f;
  CHECK(!gprs_bat_below(GPRS_BAT_LOW_V), "after a delivered try SMS still blocked");
  // next day: the first slot is a try again, and it delivers -> no Survival at all
  current_day = 9;
  for (int i = 0; i < 20; i++) CHECK(!slot(3.3f), "next day slot %d in Survival", i);
  // the not-believed day survives a restart
  restart();
  CHECK(!slot(3.3f), "restart lost the not-believed day");
  current_day = 8;

  // 4. tries deliver nothing (a real low battery on a new unit): first slot tries, then every 8th
  fresh_unit();
  CHECK(!slot(3.3f, false), "first try missing");
  for (int i = 2; i <= 7; i++) CHECK(slot(3.3f, false), "after a failed try slot %d not in Survival", i);
  CHECK(!slot(3.3f, false), "8th-slot try missing");
  for (int i = 1; i <= 7; i++) CHECK(slot(3.3f, false), "after the 2nd failed try slot %d not in Survival", i);
  CHECK(!slot(3.3f, false), "16th-slot try missing");

  // 5. real battery (divider fitted): 3 real readings in a row -> real, kept over a restart
  fresh_unit();
  slot(3.9f); slot(3.9f);
  CHECK(!gb_real_seen, "real after 2 readings");
  slot(3.9f);
  CHECK(gb_real_seen, "not real after 3 readings");
  restart();
  CHECK(gb_real_seen, "real lost over a restart");
  // its battery really runs down: Survival at 3.3 and 3.0 V, every slot, no tries
  for (int i = 0; i < 100; i++) CHECK(slot(3.3f), "real 3.3 V slot %d not in Survival (no tries)", i);
  for (int i = 0; i < 100; i++) CHECK(slot(3.0f), "real 3.0 V slot %d not in Survival", i);
  li_bat_val = 3.0f;
  CHECK(gprs_bat_below(GPRS_BAT_LOW_V), "real 3.0 V does not block SMS");
  // below 2.5 V is not a Li-ion: not believed even here (a broken divider)
  CHECK(!slot(1.0f), "1.0 V on a real unit in Survival");
  // sun returns
  CHECK(!slot(3.8f), "3.8 V in Survival");

  // 6. readings interrupted: 2 real, 1 low, 2 real -> not yet real
  fresh_unit();
  slot(3.9f); slot(3.9f); slot(0.2f); slot(3.9f); slot(3.9f);
  CHECK(!gb_real_seen, "real from broken runs");

  // 7. above 4.5 V is not a Li-ion: never believed, never makes the unit real
  fresh_unit();
  for (int i = 0; i < 10; i++) slot(4.6f);
  CHECK(!gb_real_seen, "4.6 V made the unit real");

  // 8. limits used elsewhere: backlog 3.7 V and OTA 3.7 V on a normal battery
  fresh_unit();
  li_bat_val = 3.6f;
  CHECK(gprs_bat_below(3.7f), "3.6 V does not limit the backlog/OTA");
  li_bat_val = 3.8f;
  CHECK(!gprs_bat_below(3.7f), "3.8 V limits the backlog/OTA");

  // 9. SEND STATUS / SEND GPS: never refused on a unit that has not shown real readings
  fresh_unit();
  for (float v : {0.2f, 2.8f, 3.1f, 3.25f, 3.3f, 3.39f}) {
    li_bat_val = v;
    CHECK(!gprs_bat_low_for_sms(), "SMS refused at %.2f V on an unproven unit", v);
  }
  //    on a unit with a divider: refused below 3.4 V (and 2.5 V+), sent above
  slot(3.9f); slot(3.9f); slot(3.9f);
  li_bat_val = 3.3f;  CHECK(gprs_bat_low_for_sms(), "SMS sent at 3.3 V on a real unit");
  li_bat_val = 2.8f;  CHECK(gprs_bat_low_for_sms(), "SMS sent at 2.8 V on a real unit");
  li_bat_val = 1.0f;  CHECK(!gprs_bat_low_for_sms(), "SMS refused at 1.0 V (not a Li-ion)");
  li_bat_val = 3.5f;  CHECK(!gprs_bat_low_for_sms(), "SMS refused at 3.5 V");

  // 10. a try at 23:45 is judged at 00:00: the mark belongs to the try's day, not the next one
  fresh_unit();
  current_day = 8;
  li_bat_val = 3.3f;
  CHECK(!gprs_bat_slot_decide(), "23:45 slot is not a try");
  current_day = 9;                       // next slot is after midnight
  gprs_bat_slot_close(true);
  CHECK(gb_not_believed_day == 20261208, "mark on %d, not the try's day", gb_not_believed_day);
  CHECK(!slot(3.3f), "00:00: first slot of the new day is not a try");
  current_day = 8;

  // 11. steadiness: a reading in range but noisy within itself never marks the unit "real"
  fresh_unit();
  for (int i = 0; i < 20; i++) { li_bat_spread = 0.5f; slot(3.9f); }
  CHECK(!gb_real_seen, "noisy readings (0.5 V spread) marked the unit real");
  //     in range, steady within, but jumping slot to slot (3.5 / 4.1 / 3.5 ...) never marks it
  fresh_unit();
  li_bat_spread = 0.02f;
  for (int i = 0; i < 20; i++) slot(i % 2 ? 4.1f : 3.5f);
  CHECK(!gb_real_seen, "jumping readings marked the unit real");
  //     a real battery: small spread, slow change (charging 3.80 -> 3.90 -> 4.00) is marked
  fresh_unit();
  li_bat_spread = 0.03f;
  slot(3.80f); slot(3.90f); slot(4.00f);
  CHECK(gb_real_seen, "a steady charging battery was not marked real");
  //     one jump (charger switching on) only restarts the run
  fresh_unit();
  li_bat_spread = 0.03f;
  slot(3.70f); slot(3.72f); slot(4.10f);       // jump: run starts again at 4.10
  CHECK(!gb_real_seen, "marked real across a jump");
  slot(4.12f); slot(4.11f);
  CHECK(gb_real_seen, "not marked real after 3 steady slots following the jump");
  //     spread exactly at the limit counts as steady; just over does not
  fresh_unit();
  li_bat_spread = GPRS_BAT_STEADY_V; slot(3.9f); slot(3.9f); slot(3.9f);
  CHECK(gb_real_seen, "spread at the limit not steady");
  fresh_unit();
  li_bat_spread = GPRS_BAT_STEADY_V + 0.01f; slot(3.9f); slot(3.9f); slot(3.9f);
  CHECK(!gb_real_seen, "spread over the limit counted as steady");
  li_bat_spread = 0;

  // 12. SD FW install (3.5 V): never refused on a unit not known to have a divider; refused on one that is
  fresh_unit();
  li_bat_val = 3.0f; CHECK(!gprs_bat_low_known(3.5f), "SD install refused at 3.0 V on an unproven unit");
  slot(3.9f); slot(3.9f); slot(3.9f);
  li_bat_val = 3.3f; CHECK(gprs_bat_low_known(3.5f), "SD install allowed at 3.3 V on a real unit");
  li_bat_val = 3.6f; CHECK(!gprs_bat_low_known(3.5f), "SD install refused at 3.6 V on a real unit");

  printf(fails ? "%d FAILED\n" : "all passed\n", fails);
  return fails ? 1 : 0;
}
