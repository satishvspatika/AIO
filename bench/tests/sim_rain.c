// AIO9 v7.02 rain simulation (TRG, SYSTEM 0): many MET days of a unit, minute by minute, with the
// real-world faults seen or possible in the field. Checks the rule (26/11/2026): a slot may be lost,
// but rain is never counted twice and the day's total never goes down.
//
// Real firmware code used: keep_state.h (restart-safe words, rf_capture_slot, day_cum_floor/store),
// last_record.h (pick_last_record). Modelled after the firmware: setup() boot order (keep_state_init with
// the NVS load, ULP_COUNTING's power-on wipe, the anchor block), the scheduler's rain path (duplicate,
// day file / empty / missing, in-day gap fill, rollover incl. the first-rollover-after-boot skip, previous
// day fill), day_cum_nvs_save, keep_state_invalidate on an image install.
// "-DOLD701=1" runs the same faults with the 7.01 logic, to show the simulation finds the field fault.
//
//   cc -O2 -DSYSTEM=0 -I../.. sim_rain.c -o sim && ./sim [seed] [days]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#ifndef OLD701
#define OLD701 0
#endif

static uint32_t slow_mem[2048];
#define RTC_SLOW_MEM slow_mem
#include "keep_state.h"
#include "last_record.h"

#define rf_count_val (*(volatile uint16_t *)&slow_mem[512])
#define RES 0.5f
#define RECORD_LENGTH 46
#define POWERON 1
#define SW_CPU 12
#define DEEPSLEEP 5
#define BROWNOUT 15

static uint32_t rng = 1;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static int chance(int per_million) { return (int)(rnd() % 1000000u) < per_million; }

// ---------------------------------------------------------------- flash: day files + NVS
#define MAXDAYS 400
static char *files[MAXDAYS];      // day d -> file content (NULL = no file)
static size_t flen[MAXDAYS];
static float nvs_v = 0; static uint32_t nvs_k = 0; static int nvs_ok = 0;
static float dc_saved_v = -1; static uint32_t dc_saved_k = 0xFFFFFFFFu;   // RAM, lost on every boot

static void fappend(int d, const char *s, size_t n) {
  files[d] = realloc(files[d], flen[d] + n + 1);
  memcpy(files[d] + flen[d], s, n); flen[d] += n; files[d][flen[d]] = 0;
}
static uint32_t daykey(int d) {      // MET day d closes on 26/11/2026 + d
  static const int ml[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  int y = 2026, m = 11, dd = 26 + d;
  while (dd > ml[m - 1] + ((m == 2 && y % 4 == 0) ? 1 : 0)) { dd -= ml[m - 1] + ((m == 2 && y % 4 == 0) ? 1 : 0); if (++m > 12) { m = 1; y++; } }
  return met_day_key(y, m, dd);
}
static void day_cum_nvs_save_model(void) {   // AIO9_5.0.ino day_cum_nvs_save
  const float v = rtc_daily_cum_rf; const uint32_t k = rtc_daily_cum_day;
  if (v == dc_saved_v && k == dc_saved_k) return;
  nvs_v = v; nvs_k = k; nvs_ok = 1; dc_saved_v = v; dc_saved_k = k;
}

// ---------------------------------------------------------------- truth + checks
static uint64_t real_tips = 0;          // tips the gauge gave
static double recorded_mm = 0;          // sum over days of the day's final total
static float day_max[MAXDAYS];          // highest total recorded per day
static float day_last[MAXDAYS];
static int day_has[MAXDAYS];
static long over_field = 0;
static long dips = 0, records = 0, dup_slots = 0, lost_events = 0;
static long ev_restart = 0, ev_brown = 0, ev_power = 0, ev_cut = 0, ev_del = 0, ev_empty = 0, ev_ota = 0, ev_miss = 0;
static char first_dip[200] = "";

static void emit(int d, int sn, float inst, float cum) {   // a record written (and sent) for day d
  records++;
  if (getenv("TRACE_DAY") && atoi(getenv("TRACE_DAY")) == d && sn < 4) printf("  emit day %d slot %d inst %.2f cum %.2f\n", d, sn, inst, cum);
  if (day_last[d] > RF_DAY_MAX) over_field++;               // past the record field (999.99): not judged
  else if (day_has[d] && cum + 0.004f < day_last[d]) {
    dips++;
    if (!first_dip[0]) snprintf(first_dip, sizeof first_dip, "day %d slot %d: %.2f after %.2f", d, sn, cum, day_last[d]);
  }
  day_has[d] = 1; day_last[d] = cum;
  if (cum > day_max[d]) day_max[d] = cum;
  (void)inst;
}

// ---------------------------------------------------------------- firmware state that is RTC_DATA_ATTR (lost on non-sleep resets)
static int last_processed = -1;          // last_processed_sample_idx (global slot number)
static int last_rollover_day = -1;       // diag_last_rollover_day
static float g_new_current_cumRF = 0;    // global new_current_cumRF (RAM)
static float old_rtc_daily = 0;          // 7.01: rtc_daily_cum_rf as RTC_DATA_ATTR
static int fresh_boot = 1;

static void boot(int rr) {
  g_new_current_cumRF = 0; dc_saved_v = -1; dc_saved_k = 0xFFFFFFFFu;
  if (rr != DEEPSLEEP) { last_processed = -1; last_rollover_day = -1; old_rtc_daily = 0; fresh_boot = 1; }
  if (rr == POWERON) for (int i = 523; i < 600; i++) slow_mem[i] = rnd();   // power cut: RTC memory lost
#if OLD701
  if (rr != DEEPSLEEP) { total_rf_pulses_32 = 0; last_sched_rf_pulses_32 = 0; last_raw_rf_count = 0; }
  if (rr == POWERON) { rf_count_val = 0; last_raw_rf_count = 0; }
#else
  int ok = keep_words_valid(rr == POWERON);     // keep_state_init
  if (!ok) {
    keep_words_reset();
    if (nvs_ok && nvs_k != 0 && nvs_v >= 0 && nvs_v <= RF_DAY_MAX) { day_cum_store(nvs_k, nvs_v); dc_saved_v = nvs_v; dc_saved_k = nvs_k; }
  }
  if (rr == POWERON) rf_count_val = 0;          // ULP_COUNTING
  int anchor_now = !ok;
  if (!anchor_now && keep_rf_pending(rf_count_val) > 5000) anchor_now = 1;
  if (anchor_now) { total_rf_pulses_32 = 0; last_sched_rf_pulses_32 = 0; last_raw_rf_count = rf_count_val; }
#endif
}

// 7.01 last-line extraction (v5.85 P11)
static void old_pick(char *buf) {
  char *last_nl = strrchr(buf, '\n');
  if (last_nl) {
    if (last_nl[1] == '\0') { *last_nl = '\0'; char *pen = strrchr(buf, '\n'); if (pen) memmove(buf, pen + 1, strlen(pen + 1) + 1); }
    else memmove(buf, last_nl + 1, strlen(last_nl + 1) + 1);
  }
}

static int read_last(int d, char *buf) {      // the scheduler's tail read of a day file
  size_t s = flen[d], ra = 3 * RECORD_LENGTH, off = s > ra ? s - ra : 0;
  size_t n = s - off; if (n > 255) n = 255;
  memcpy(buf, files[d] + off, n); buf[n] = 0;
#if OLD701
  { size_t ra2 = 2 * RECORD_LENGTH, off2 = s > ra2 ? s - ra2 : 0, n2 = s - off2; if (n2 > 255) n2 = 255;
    memcpy(buf, files[d] + off2, n2); buf[n2] = 0; old_pick(buf); }
  return 1;
#else
  return pick_last_record(buf, s <= ra, RECORD_COMMAS);
#endif
}

static void fmt(char *o, int sn, uint32_t key, int minute, float inst, float cum) {
  int t = 8 * 60 + 45 + sn * 15; int hh = (t / 60) % 24, mm = t % 60;
  snprintf(o, 64, "%02d,%04u-%02u-%02u,%02d:%02d,%06.2f,%06.2f,%04d,%05.2f\r\n", sn, key / 10000, (key / 100) % 100,
           key % 100, hh, mm, inst, cum, -111, 4.0);
  (void)minute;
}

// a write that the power may cut (the rest of the record never reaches the file)
static int pending_cut = 0;
static int write_rec(int d, const char *rec) {
  size_t n = strlen(rec);
  if (pending_cut) { pending_cut = 0; size_t k = 1 + rnd() % (n - 2); fappend(d, rec, k); ev_cut++; return 0; }
  fappend(d, rec, n); return 1;
}

// ---------------------------------------------------------------- one slot of the scheduler (rain path)
// interrupt: 0 none, 1 restart after the capture, 2 after the total is stored, 3 power cut in the record write
static int process_slot(int gslot, int minute_into, int interrupt) {
  const int d = gslot / 96, sn = gslot % 96;
  const uint32_t key = daykey(d);
  const int tr = getenv("TRACE_DAY") && (atoi(getenv("TRACE_DAY")) == d || atoi(getenv("TRACE_DAY")) == d + 1) && (sn < 4 || sn > 93);
  if (tr) printf("slot d%d s%d into %d intr %d file=%d kept %.2f key %u (today %u) rollday %d\n", d, sn, minute_into, interrupt, files[d] != NULL, rtc_daily_cum_rf, rtc_daily_cum_day, key, last_rollover_day);
  uint16_t dl; int ev;
  uint32_t captured = rf_capture_slot(rf_count_val, &dl, &ev);
  float rf_value = captured * RES; if (rf_value > 50.0f) rf_value = 0;
  if (interrupt == 1) { lost_events++; return 1; }
  // rollover
  if (d != last_rollover_day) {
    int first = (last_rollover_day <= 0);
    last_rollover_day = d;
    if (!first) { g_new_current_cumRF = 0; total_rf_pulses_32 = 0; last_sched_rf_pulses_32 = 0; rtc_daily_cum_rf = 0; old_rtc_daily = 0; }
  }
  char buf[256], rec[64];
  int have_file = files[d] != NULL;
  if (have_file && flen[d] == 0) { free(files[d]); files[d] = NULL; flen[d] = 0; have_file = 0; }   // empty: deleted
  if (have_file) {
    read_last(d, buf);
    int last_sn = atoi(buf);
    if (last_sn == sn) {                                     // duplicate
      dup_slots++;
#if !OLD701
      last_sched_rf_pulses_32 -= captured;
#endif
      return 0;
    }
    char *p = buf; float last_cum = 0;
    for (int i = 0; i < 3 && p; i++) p = strchr(p + 1, ',');
    if (p) { p = strchr(p + 1, ','); if (p) last_cum = atof(p + 1); }
    if (last_cum < 0) last_cum = 0;
#if OLD701
    if (last_cum < 0.001f && old_rtc_daily > 0.001f && last_sn > 0) last_cum = old_rtc_daily;
#else
    last_cum = day_cum_floor(key, last_cum);
#endif
    float newc = last_cum + rf_value;
    g_new_current_cumRF = newc;
#if OLD701
    old_rtc_daily = newc;
#else
    day_cum_store(key, newc); day_cum_nvs_save_model();
#endif
    if (interrupt == 2) { lost_events++; return 1; }
    for (int q = last_sn + 1; q < sn; q++) {                 // in-day gap fill (flat)
      fmt(rec, q, key, 0, 0, last_cum); if (!write_rec(d, rec)) return 2; emit(d, q, 0, last_cum);
    }
    fmt(rec, sn, key, 0, rf_value, newc);
    if (interrupt == 3) pending_cut = 1;
    if (!write_rec(d, rec)) return 2;
    emit(d, sn, rf_value, newc);
    return 0;
  }
  // no day file
  if (minute_into > 12) {                                    // outside the valid window
#if !OLD701
    last_sched_rf_pulses_32 -= captured;
#endif
    return 0;
  }
#if OLD701
  float nofile = (sn == 0) ? rf_value : ((g_new_current_cumRF == 0 && rf_value > 0) ? rf_value : g_new_current_cumRF);
  old_rtc_daily = nofile;
#else
  float nofile = day_cum_floor(key, 0.0f) + rf_value;
  day_cum_store(key, nofile); day_cum_nvs_save_model();
#endif
  if (interrupt == 2) { lost_events++; return 1; }
  files[d] = calloc(1, 1); flen[d] = 0;
  if (sn > 0 && !fresh_boot) {                               // morning placeholders (not on a fresh boot)
    for (int q = 0; q < sn; q++) { fmt(rec, q, key, 0, 0, 0); write_rec(d, rec); }
  }
  fmt(rec, sn, key, 0, rf_value, nofile);
  if (interrupt == 3) pending_cut = 1;
  if (!write_rec(d, rec)) return 2;
  emit(d, sn, rf_value, nofile);
  // previous day fill (FILLGAP): its missed slots up to 08:30, flat at its last total
  if (d > 0 && files[d - 1]) {
    int whole = read_last(d - 1, buf);
    if (getenv("TRACE_DAY") && atoi(getenv("TRACE_DAY")) == d - 1) {
      size_t L = flen[d - 1]; printf("  prev-day tail: [%s]\n  picked: [%s]\n", files[d - 1] + (L > 160 ? L - 160 : 0), buf);
    }
    if (!whole) return 0;        // v7.02: no whole record: that day is not filled
    int last_sn = atoi(buf);
    char *p = buf; float yc = 0;
    for (int i = 0; i < 4 && p; i++) p = strchr(p + 1, ',');
    if (p) yc = atof(p + 1);
    for (int q = last_sn + 1; q <= 95; q++) {
#if OLD701
      float fc = yc + rf_value * (float)(q - last_sn) / (float)(95 - last_sn);   // interpolated to + rf_value
#else
      float fc = yc;
#endif
      fmt(rec, q, daykey(d - 1), 0, 0, fc); fappend(d - 1, rec, strlen(rec)); emit(d - 1, q, 0, fc);
    }
  }
  return 0;
}

int main(int argc, char **argv) {
  rng = argc > 1 ? (uint32_t)atoi(argv[1]) * 2654435761u + 1 : 1992;
  int days = argc > 2 ? atoi(argv[2]) : 60;
  if (days > MAXDAYS) days = MAXDAYS;
  for (int i = 0; i < 2048; i++) slow_mem[i] = rnd();
  boot(POWERON);
  int raining = 0;
  int sim_minutes = days * 1440;
  int sim_restart = 0;
  for (int m = 0; m < sim_minutes; m++) {
    // weather: rain spells, up to heavy rain (a tip every few seconds)
    // light (~6 mm/h), moderate (~30 mm/h), rarely very heavy (~90 mm/h); a spell lasts ~1.5 h
    if (raining) { if (chance(11000)) raining = 0; }
    else if (chance(1500)) { int r = rnd() % 10; raining = r < 6 ? 1 : (r < 9 ? 2 : 3); }
    if (raining) {
      int t = raining == 1 ? (chance(200000) ? 1 : 0) : raining == 2 ? (int)(rnd() % 3) : (int)(rnd() % 7);
      rf_count_val = (uint16_t)(rf_count_val + t); real_tips += t;
    }
    // faults between slots
    if (chance(1500)) { boot(SW_CPU); ev_restart++; }              // SIM ERROR / reg fail / healer / crash
    if (chance(150)) { boot(BROWNOUT); ev_brown++; }
    if (chance(120)) { boot(POWERON); ev_power++; }                // power cut (tips since the slot lost by hardware)
    if (chance(60)) { int d = m / 1440; if (files[d]) { free(files[d]); files[d] = NULL; flen[d] = 0; ev_del++; } }
    if (chance(40)) { int d = m / 1440; if (files[d]) { flen[d] = 0; files[d][0] = 0; ev_empty++; } }
    if (chance(80)) { slow_mem[U_KEEP_MAGIC] = 0; boot(SW_CPU); ev_ota++; }   // OTA/SD install (keep_state_invalidate)
    // the slot: the unit wakes at minute 0..2 of the slot (deep sleep wake), the scheduler runs if not done
    const int into = m % 15, gslot = m / 15;
    if (into == 0 && !sim_restart) boot(DEEPSLEEP);
    sim_restart = 0;
    if (into <= 12 && gslot != last_processed) {
      if (chance(20000) || (gslot % 96 == 95 && chance(60000))) { ev_miss++; last_processed = gslot; continue; }   // missed slot (stuck modem, long backlog; 08:30 too)
      int intr = 0, r = rnd() % 1000;
      if (r < 6) intr = 1; else if (r < 12) intr = 2; else if (r < 18) intr = 3;
      int res = process_slot(gslot, into, intr);
      last_processed = gslot;
      fresh_boot = 0;
      if (res == 1) { boot(SW_CPU); ev_restart++; sim_restart = 1; }
      if (res == 2) { boot(POWERON); ev_power++; sim_restart = 1; }
    }
  }
  for (int d = 0; d < days; d++) recorded_mm += day_max[d];
  const double real_mm = real_tips * RES;
  printf("%s  seed %s, %d days: %ld records, real rain %.1f mm, recorded %.1f mm (%s %.1f mm)\n",
         OLD701 ? "7.01" : "7.02", argc > 1 ? argv[1] : "1992", days, records, real_mm, recorded_mm,
         recorded_mm > real_mm + 0.01 ? "OVER BY" : "lost", fabs(real_mm - recorded_mm));
  printf("      faults: %ld restarts, %ld brownouts, %ld power cuts, %ld cut records, %ld files deleted, %ld emptied, %ld image installs, %ld missed slots, %ld duplicate slots\n",
         ev_restart, ev_brown, ev_power, ev_cut, ev_del, ev_empty, ev_ota, ev_miss, dup_slots);
  printf("      dips in a day's total: %ld%s%s%s\n", dips, dips ? "  first: " : "", first_dip,
         over_field ? "  (a day passed 999.99 mm, the record field: not judged)" : "");
  const int bad = dips > 0 || recorded_mm > real_mm + 0.01;
  printf("      %s\n", bad ? "RULE BROKEN" : "RULE KEPT (no rain added, no dip)");
  return bad;
}
