// v7.02: restart-safe state kept next to the ULP counters (pure C: also built by the bench test
// bench/tests/test_keep_state.c, which supplies its own RTC_SLOW_MEM).
#ifndef KEEP_STATE_H
#define KEEP_STATE_H

#include <stdint.h>
#include <string.h>

// ULP Memory Map (Manual offsets to ensure hardware reachability): the words the ULP program
// (ulp_rain_program.h) reads and writes. Moved here from globals.h in v7.02.
#define U_RF_COUNT 512
#define U_CUR_STATE 513
#define U_PREV_STATE 514
#define U_DEBOUNCED_STATE 515
#define U_DEBOUNCE_CNT 516
#define U_WIND_COUNT 517
#define U_WIND_PREV_STATE 518
#define U_CALIB_COUNT 519
#define U_CALIB_MODE 520
#define U_WIND_DEBOUNCED_STATE 521
#define U_WIND_DEBOUNCE_CNT 522
#define U_RF_HOLDOFF 541        // v7.02: ULP runs left in the rain hold-off (after the restart-safe words)
// v7.02: after a counted tip, falling edges for this long are the same tip's bucket rebounding. Real tips
// are at least ~1.5 s apart (0.25 mm bucket at 600 mm/h).
#define RF_HOLDOFF_MS 500
#define RF_HOLDOFF_TICKS (RF_HOLDOFF_MS * 1000 / WIND_SAMPLING_US)

// v7.02 RESTART-SAFE STATE. The bootloader reloads every RTC_DATA_ATTR variable from the firmware image
// on any reset except a wake from deep sleep (ESP.restart, crash, watchdog, brownout, OTA/SD install).
// The ULP counters above are outside that area and keep their counts, so the old RTC_DATA_ATTR anchors
// came back as 0 against a full counter: after every restart the next slot added all the rain since
// power-on again (seen 25/11/2026 on 001992 and 001982: +6 / +5.5 mm every 3 h with the SIM out).
// What must survive a restart is kept here, next to the counters, written only by the CPU.
// U_KEEP_MAGIC says the words were written by this layout; it is set at boot and cleared before a
// restart into another firmware image (which may not keep them up to date). Raise the layout number
// when the words below change. All of RTC_DATA/NOINIT/force_slow must end below word 512 (0x50000800):
// build_all_configs.py checks it on every build.
#define U_KEEP_MAGIC 523
#define U_KEEP_TOTAL_WIND 524
#define U_KEEP_SCHED_WIND 525
#define U_KEEP_RAW_WIND 526
#define U_KEEP_TOTAL_RF 527
#define U_KEEP_SCHED_RF 528
#define U_KEEP_RAW_RF 529
#define U_KEEP_TEMP 530
#define U_KEEP_HUM 531
#define U_KEEP_WD 532
#define U_KEEP_HEALER 533
#define U_KEEP_CRASH_COUNT 534
#define U_KEEP_CRASH_TASK 535 // 4 words: 16 chars
#define U_KEEP_DAYCUM 539     // the day's rain total last written (mm, float)
#define U_KEEP_DAYKEY 540     // ... and its MET day (closing date YYYYMMDD)
#define U_KEEP_CAP_TIME 542       // unix time of the slot whose rain/wind was last read
#define U_KEEP_LAST 542           // incl. U_RF_HOLDOFF
#define KEEP_MAGIC 0x4B505F31UL  // "KP_1": layout 1
#define HEALER_SET 0x48454C52UL  // "HELR": a set flag; anything else (garbage after power-on) is clear

#define total_wind_pulses_32 (*(volatile uint32_t *)&RTC_SLOW_MEM[U_KEEP_TOTAL_WIND])
#define last_sched_wind_pulses_32 (*(volatile uint32_t *)&RTC_SLOW_MEM[U_KEEP_SCHED_WIND])
#define last_raw_wind_count (*(volatile uint16_t *)&RTC_SLOW_MEM[U_KEEP_RAW_WIND]) // raw 16-bit ULP snapshot
#define total_rf_pulses_32 (*(volatile uint32_t *)&RTC_SLOW_MEM[U_KEEP_TOTAL_RF])
#define last_sched_rf_pulses_32 (*(volatile uint32_t *)&RTC_SLOW_MEM[U_KEEP_SCHED_RF])
#define last_raw_rf_count (*(volatile uint16_t *)&RTC_SLOW_MEM[U_KEEP_RAW_RF]) // raw 16-bit ULP snapshot
#define last_valid_temp (*(volatile float *)&RTC_SLOW_MEM[U_KEEP_TEMP])
#define last_valid_hum (*(volatile float *)&RTC_SLOW_MEM[U_KEEP_HUM])
#define last_valid_wd (*(volatile int32_t *)&RTC_SLOW_MEM[U_KEEP_WD]) // v5.59: WD Rescue Anchor
#define diag_crash_count (*(volatile int32_t *)&RTC_SLOW_MEM[U_KEEP_CRASH_COUNT]) // v5.74
#define diag_crash_task_rtc ((char *)&RTC_SLOW_MEM[U_KEEP_CRASH_TASK])          // v5.74, 16 chars
#define healer_reboot_in_progress (RTC_SLOW_MEM[U_KEEP_HEALER] == HEALER_SET)
#define set_healer_reboot(on) (RTC_SLOW_MEM[U_KEEP_HEALER] = (on) ? HEALER_SET : 0UL)
#define rtc_daily_cum_rf (*(volatile float *)&RTC_SLOW_MEM[U_KEEP_DAYCUM]) // v5.59 RF anchor; v7.02 kept
#define rtc_daily_cum_day (RTC_SLOW_MEM[U_KEEP_DAYKEY])

// Words not valid (power-on, first start of this layout, back from another image): start them afresh.
// The anchors are set by the caller once the ULP program is loaded.
static inline int keep_words_valid(int is_poweron) {
  return !is_poweron && RTC_SLOW_MEM[U_KEEP_MAGIC] == KEEP_MAGIC;
}
static inline void keep_words_reset(void) {
  total_wind_pulses_32 = 0;
  last_sched_wind_pulses_32 = 0;
  total_rf_pulses_32 = 0;
  last_sched_rf_pulses_32 = 0;
  last_raw_wind_count = 0;
  last_raw_rf_count = 0;
  last_valid_wd = 0;
  set_healer_reboot(0);
  diag_crash_count = 0;
  memset(diag_crash_task_rtc, 0, 16);
  last_valid_temp = 1000.0f;  // out of range: seeded by the caller
  last_valid_hum = 0.0f;
  rtc_daily_cum_rf = 0.0f;
  rtc_daily_cum_day = 0;
  RTC_SLOW_MEM[U_RF_HOLDOFF] = 0;
  RTC_SLOW_MEM[U_KEEP_CAP_TIME] = 0;
  RTC_SLOW_MEM[U_KEEP_MAGIC] = KEEP_MAGIC;
}
static inline int keep_th_valid(void) {
  const float t = last_valid_temp, h = last_valid_hum;
  return (t > -39.99f && t <= 85.0f) && (h > 0.1f && h <= 100.0f);
}
// v7.02: the day's rain total must never go down within a MET day (user rule, 26/11/2026). The total
// written in the last record is kept here with its day. The next record's total starts from the larger
// of this and what the day file gives, so a day file that cannot be read back, is missing mid-day or
// holds a cut record no longer restarts the day from 0 (before 7.02 the copy was RTC_DATA_ATTR and was
// lost on every restart, and was only used when the file gave exactly 0). The day key keeps it to its own
// day. A rain total above RF_DAY_MAX is not a real reading (record field: 999.99).
#define RF_DAY_MAX 999.99f
static inline uint32_t met_day_key(int yy, int mm, int dd) {
  return (uint32_t)yy * 10000u + (uint32_t)mm * 100u + (uint32_t)dd;
}
static inline float day_cum_floor(uint32_t day, float file_cum) {
  const float k = rtc_daily_cum_rf;
  if (!(file_cum >= 0.0f && file_cum <= RF_DAY_MAX)) file_cum = 0.0f;   // also NaN
  // the file holds the total rounded to 2 decimals: only a real difference counts
  if (day != 0 && rtc_daily_cum_day == day && k >= 0.0f && k <= RF_DAY_MAX && k > file_cum + 0.005f) return k;
  return file_cum;
}
static inline void day_cum_store(uint32_t day, float cum) {
  if (!(cum >= 0.0f && cum <= RF_DAY_MAX)) return;
  rtc_daily_cum_rf = cum;
  rtc_daily_cum_day = day;
}
// A deliberate wipe of the day's records (DELETE DATA, resolution change, station type change)
static inline void day_cum_clear(void) {
  rtc_daily_cum_rf = 0.0f;
  rtc_daily_cum_day = 0;
}

// The ULP program's words on a power-on (ULP_COUNTING): counters zeroed, debounce state idle.
// v7.02: the debounce starts from the pins' real levels. Assuming "high" (as before) counted a phantom
// tip at power-on whenever the bucket rested with its magnet on the reed (and at every power-on with
// a normally-closed reed).
static inline void ulp_rain_state_poweron(int rain_level, int wind_level) {
  rain_level = rain_level ? 1 : 0;
  wind_level = wind_level ? 1 : 0;
  RTC_SLOW_MEM[U_RF_COUNT] = 0;
  RTC_SLOW_MEM[U_CUR_STATE] = rain_level;
  RTC_SLOW_MEM[U_PREV_STATE] = rain_level;
  RTC_SLOW_MEM[U_DEBOUNCED_STATE] = rain_level;
  RTC_SLOW_MEM[U_DEBOUNCE_CNT] = 0;
  RTC_SLOW_MEM[U_RF_HOLDOFF] = 0;
  RTC_SLOW_MEM[U_WIND_COUNT] = 0;
  RTC_SLOW_MEM[U_WIND_PREV_STATE] = wind_level;
  RTC_SLOW_MEM[U_WIND_DEBOUNCED_STATE] = wind_level;
  RTC_SLOW_MEM[U_WIND_DEBOUNCE_CNT] = 0;
  RTC_SLOW_MEM[U_CALIB_COUNT] = 0;
  RTC_SLOW_MEM[U_CALIB_MODE] = 0;
}

// v7.02: slots since the rain/wind was last read (1 normally; more after missed slots: a long
// backlog, a stuck modem, a restart). The wind average was always over 900 s, so after a missed slot
// it came out 2x or more; the 50 mm noise limit per reading dropped real heavy rain spread over
// several slots. Unknown, backwards or absurd (clock change, first start) counts as 1; at most 96.
static inline int slots_since_capture(uint32_t slot_unix) {
  const uint32_t last = RTC_SLOW_MEM[U_KEEP_CAP_TIME];
  if (last == 0 || slot_unix <= last) return 1;
  const uint32_t n = (slot_unix - last) / 900u;
  if (n < 1) return 1;
  return n > 96 ? 96 : (int)n;
}
static inline void note_capture(uint32_t slot_unix) { RTC_SLOW_MEM[U_KEEP_CAP_TIME] = slot_unix; }

// Tips counted but not yet given to a slot
static inline uint32_t keep_rf_pending(uint16_t rf_now) {
  return (uint16_t)(rf_now - last_raw_rf_count) + (total_rf_pulses_32 - last_sched_rf_pulses_32);
}

// The slot's rain tips from the ULP counter (scheduler.ino). event: 0, 1 = counter went back (taken as
// reset to 0), 2 = surge over 5000 dropped as noise. *delta_out: the raw delta before the noise cap.
#define RF_EVT_NONE 0
#define RF_EVT_RESET 1
#define RF_EVT_SURGE 2
static inline uint32_t rf_capture_slot(uint16_t curr_rf_raw, uint16_t *delta_out, int *event) {
  // 32-bit RF Accumulation (Handles 16-bit ULP wrap without reset)
  uint16_t rf_raw_delta = (curr_rf_raw >= last_raw_rf_count)
                              ? (uint16_t)(curr_rf_raw - last_raw_rf_count)
                              : (uint16_t)(65536 + curr_rf_raw - last_raw_rf_count);
  *event = RF_EVT_NONE;
  // v5.52 / v5.65: 65535 is the only delta a normal 16-bit rollover cannot give (the counter went back):
  // taken as a counter reset to 0, so the delta is the new count.
  if (rf_raw_delta >= 65535) {
    *event = RF_EVT_RESET;
    rf_raw_delta = curr_rf_raw;
  }
  *delta_out = rf_raw_delta;
  // v7.79 delta-cap: Ignore massive surges (electrical noise)
  if (rf_raw_delta > 5000) {
    *event = RF_EVT_SURGE;
    rf_raw_delta = 0;
  }
  total_rf_pulses_32 += rf_raw_delta;
  last_raw_rf_count = curr_rf_raw;
  const uint32_t captured = total_rf_pulses_32 - last_sched_rf_pulses_32;
  last_sched_rf_pulses_32 = total_rf_pulses_32;
  return captured;
}

#endif
