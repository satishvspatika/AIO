// Bench test for keep_state.h (v7.02): the rain anchors over restarts, deep sleep, power-on and image
// changes. cc -I../.. test_keep_state.c && ./a.out
// Uses the firmware's own helpers and slot capture (rf_capture_slot); boot() follows setup() in
// AIO9_5.0.ino (keep_state_init -> ULP_COUNTING -> the anchor block). Reset reasons as in the ROM.
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

static uint32_t slow_mem[2048];
#define RTC_SLOW_MEM slow_mem
#include "keep_state.h"

#define POWERON 1
#define SW_CPU 12
#define DEEPSLEEP 5
#define BROWNOUT 15
#define rf_count_val (*(volatile uint16_t *)&slow_mem[512])   // U_RF_COUNT, low half (ulp_var_t .val)

static int fails = 0;
static uint32_t day_tips = 0;          // what the day file's cumulative would hold, in tips
static int phantom_model = 0;          // 1 = model the 7.01 behaviour (anchors back to 0 on restart)

static void check(const char *what, uint32_t got, uint32_t want) {
  int ok = got == want;
  if (!ok) fails++;
  printf("%s %-58s got %4u want %4u\n", ok ? "PASS" : "FAIL", what, (unsigned)got, (unsigned)want);
}

static void boot(int rr) {
  if (phantom_model) {                       // 7.01: RTC_DATA_ATTR anchors reloaded as 0 unless deep sleep
    if (rr != DEEPSLEEP) { last_raw_rf_count = 0; total_rf_pulses_32 = 0; last_sched_rf_pulses_32 = 0; }
    if (rr == POWERON) { rf_count_val = 0; last_raw_rf_count = 0; }
    return;
  }
  int ok = keep_words_valid(rr == POWERON);  // keep_state_init
  if (!ok) keep_words_reset();
  if (rr == POWERON) rf_count_val = 0;       // ULP_COUNTING wipes the counters on a power-on only
  int anchor_now = !ok;                      // setup(): the anchor block
  if (!anchor_now && keep_rf_pending(rf_count_val) > 5000) anchor_now = 1;
  if (anchor_now) {
    total_rf_pulses_32 = 0; last_sched_rf_pulses_32 = 0; last_raw_rf_count = rf_count_val;
  }
}
static void tips(int n) { rf_count_val = (uint16_t)(rf_count_val + n); }
static uint32_t slot(void) {
  uint16_t d; int e;
  uint32_t c = rf_capture_slot(rf_count_val, &d, &e);
  day_tips += c;
  return c;
}

int main(void) {
  srand(1992);
  for (int i = 0; i < 2048; i++) slow_mem[i] = (uint32_t)rand() * 2654435761u;   // power-on garbage

  printf("-- 7.01 behaviour (the field fault), for comparison --\n");
  phantom_model = 1; day_tips = 0;
  boot(POWERON); slot(); tips(12); slot();
  for (int r = 0; r < 5; r++) { boot(SW_CPU); slot(); slot(); }
  printf("     7.01: 12 real tips -> day total %u tips (%.1f mm at 0.5)\n", (unsigned)day_tips, day_tips * 0.5);
  phantom_model = 0;

  printf("-- 7.02 --\n");
  for (int i = 0; i < 2048; i++) slow_mem[i] = (uint32_t)rand() * 2654435761u;
  day_tips = 0;
  boot(POWERON);
  check("power-on: nothing pending", keep_rf_pending(rf_count_val), 0);
  slot(); tips(10); check("slot after 10 tips", slot(), 10);
  tips(12); check("slot after 12 tips", slot(), 12);
  for (int r = 0; r < 5; r++) { boot(SW_CPU); slot(); slot(); }
  check("SIM-out night: 5 restarts, no tips -> day total unchanged", day_tips, 22);
  tips(3); boot(SW_CPU); check("tips just before a restart are kept", slot(), 3);
  tips(4); boot(BROWNOUT); check("brownout reset: tips kept", slot(), 4);
  for (int w = 0; w < 4; w++) { tips(1); boot(DEEPSLEEP); }
  check("4 deep-sleep wakes with a tip each", slot(), 4);
  tips(5); boot(POWERON); check("power-on: counter cleared by hardware, no phantom", slot(), 0);
  tips(2); slot(); tips(6);
  RTC_SLOW_MEM[U_KEEP_MAGIC] = 0;  /* keep_state_invalidate() before an OTA/SD install restart */
  boot(SW_CPU); check("new image (words invalidated): re-anchored, no phantom", slot(), 0);
  tips(7); boot(SW_CPU); check("then restarts keep tips again", slot(), 7);

  // 16-bit wrap of the never-zeroed counter
  rf_count_val = 65530; boot(SW_CPU);   // (counter moved behind the anchor's back: re-anchor by sanity)
  slot(); tips(10);
  check("16-bit wrap 65530 -> 4", slot(), 10);
  tips(3); boot(SW_CPU); check("restart across the wrap", slot(), 3);

  // anchor words corrupted while the magic survived: sanity check re-anchors
  tips(2); last_raw_rf_count = (uint16_t)(rf_count_val - 30000); boot(SW_CPU);
  check("corrupt anchor (30000 pending) re-anchored", slot(), 0);

  // flags and sensor anchors
  set_healer_reboot(1); boot(SW_CPU);
  check("healer flag kept over its restart", healer_reboot_in_progress, 1);
  set_healer_reboot(0);
  last_valid_temp = 23.5f; last_valid_hum = 81.0f; boot(SW_CPU);
  check("last good temperature kept (x10)", (uint32_t)(last_valid_temp * 10 + 0.5f), 235);
  check("last good humidity kept", (uint32_t)(last_valid_hum + 0.5f), 81);
  diag_crash_count = 2; boot(SW_CPU);
  check("crash count kept over a crash restart", (uint32_t)diag_crash_count, 2);
  for (int i = 0; i < 2048; i++) slow_mem[i] = 0xFFFFFFFFu;     // power-on with all-ones memory
  set_healer_reboot(1); boot(POWERON);
  check("power-on: healer flag cleared", healer_reboot_in_progress, 0);
  check("power-on: crash count cleared", (uint32_t)diag_crash_count, 0);
  check("power-on: temperature marked for seeding", keep_th_valid(), 0);
  check("power-on: magic written", RTC_SLOW_MEM[U_KEEP_MAGIC] == KEEP_MAGIC, 1);
  check("words end below the slow-memory reserve (bytes)", 4 * (U_KEEP_LAST + 1) <= 0x1FE8, 1);

  // restart inside an already-recorded slot: the slot is a duplicate, its tips go back (scheduler.ino)
  slot(); tips(5); boot(SW_CPU);
  { uint16_t d; int e; uint32_t c = rf_capture_slot(rf_count_val, &d, &e); last_sched_rf_pulses_32 -= c; }
  check("duplicate slot after a restart: tips handed to the next slot", slot(), 5);
  printf("-- day total never goes down (day_cum_floor) --\n");
  const uint32_t d1 = met_day_key(2026, 11, 26), d2 = met_day_key(2026, 11, 27);
#define CM(x) ((uint32_t)((x) * 100.0f + 0.5f))
  day_cum_store(d1, 11.0f);
  check("file unreadable (0) mid-day -> kept 11.00", CM(day_cum_floor(d1, 0.0f)), 1100);
  check("file 11.00, kept 11.00 -> 11.00 (not doubled)", CM(day_cum_floor(d1, 11.0f)), 1100);
  check("last record not written (file 10.50) -> kept 11.00", CM(day_cum_floor(d1, 10.5f)), 1100);
  check("file ahead of kept (12.00) -> file", CM(day_cum_floor(d1, 12.0f)), 1200);
  check("corrupt file total 4555.5 -> kept", CM(day_cum_floor(d1, 4555.5f)), 1100);
  check("NaN file total -> kept", CM(day_cum_floor(d1, 0.0f / 0.0f)), 1100);
  check("new MET day: yesterday's total not used", CM(day_cum_floor(d2, 0.0f)), 0);
  day_cum_store(d1, 0.0f / 0.0f);
  check("NaN never stored", CM(rtc_daily_cum_rf), 1100);
  day_cum_store(d1, 23.5f); boot(SW_CPU);
  check("kept total survives a restart", CM(day_cum_floor(d1, 0.0f)), 2350);
  day_cum_clear();
  check("deliberate wipe: day starts from 0", CM(day_cum_floor(d1, 0.0f)), 0);
  // a whole SIM-out night like 001992: per slot, cum = floor(file) + captured; file write fails at times
  {
    for (int i = 0; i < 2048; i++) slow_mem[i] = 0;
    boot(POWERON); day_cum_clear();
    float file_cum = 0, prev = 0; int dips = 0, extra = 0; uint32_t real = 0;
    for (int sl = 0; sl < 96; sl++) {
      int t = (sl % 7 == 3) ? 2 : 0; tips(t); real += t;
      if (sl % 12 == 11) boot(SW_CPU);              // SIM ERROR restart every 3 h
      if (sl == 40) boot(POWERON);                  // a power cut (tips since the slot lost by hardware)
      float base = day_cum_floor(d1, (sl % 17 == 5) ? 0.0f : file_cum);   // file unreadable now and then
      float cum = base + slot() * 0.5f;
      day_cum_store(d1, cum);
      if (sl % 13 != 6) file_cum = cum;             // the record write fails now and then
      if (cum < prev) dips++;
      prev = cum;
    }
    check("96 slots, restarts + bad reads: dips in the day total", dips, 0);
    extra = (int)(prev * 2.0f + 0.5f) - (int)real;
    check("96 slots: total never above the real tips (tips)", extra > 0, 0);
    printf("     real tips %u, day total %.1f mm (%d tips lost to the power cut)\n", (unsigned)real, prev, -extra);
  }
  printf("%s (%d failed)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails != 0;
}
