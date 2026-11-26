// Bench test for last_record.h (v7.02): cc -DSYSTEM=0 -I../.. test_last_record.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include "last_record.h"

static int fails = 0;
static void t(const char *name, const char *in, int from_start, int want_ok, const char *want) {
  char buf[256];
  snprintf(buf, sizeof(buf), "%s", in);
  int ok = pick_last_record(buf, from_start, RECORD_COMMAS);
  int pass = (ok == want_ok) && strcmp(buf, want) == 0;
  if (!pass) fails++;
  printf("%s %-34s -> ok=%d \"%s\"\n", pass ? "PASS" : "FAIL", name, ok, buf);
  if (!pass) printf("     expected ok=%d \"%s\"\n", want_ok, want);
}

int main(void) {
#if SYSTEM == 0
  const char *A = "44,2026-11-25,19:45,000.0,011.00,-111,03.9\r\n";
  const char *B = "45,2026-11-25,20:00,000.0,011.00,-111,03.9\r\n";
  char in[256];
  // normal tail read that starts mid-record
  snprintf(in, sizeof in, "1.00,-111,03.9\r\n%s%s", A, B);
  t("normal, tail starts mid-record", in, 0, 1, "45,2026-11-25,20:00,000.0,011.00,-111,03.9\r");
  // whole file of one record
  t("one record, from start", B, 1, 1, "45,2026-11-25,20:00,000.0,011.00,-111,03.9\r");
  // only a piece (mid-record start) and no whole line: old behaviour
  t("only a fragment", "0,-111,03.9\r\n", 0, 0, "0,-111,03.9\r");
  // cut last record (power loss during the write)
  snprintf(in, sizeof in, "%s%s46,2026-11-25,20:1", A, B);
  t("cut last record", in, 1, 1, "45,2026-11-25,20:00,000.0,011.00,-111,03.9\r");
  // cut record with the next one appended to it
  snprintf(in, sizeof in, "%s%s46,2026-11-25,20:147,2026-11-25,20:30,000.0,017.00,-111,03.9\r\n", A, B);
  t("cut + appended (merged)", in, 1, 1, "47,2026-11-25,20:30,000.0,017.00,-111,03.9\r");
  // merged where the cut stopped inside the date
  snprintf(in, sizeof in, "%s%s46,2026-1147,2026-11-25,20:30,000.0,017.00,-111,03.9\r\n", A, B);
  t("merged, cut inside the date", in, 1, 1, "47,2026-11-25,20:30,000.0,017.00,-111,03.9\r");
  // merged where the cut was after the sample number only
  snprintf(in, sizeof in, "%s%s4647,2026-11-25,20:30,000.0,017.00,-111,03.9\r\n", A, B);
  t("merged, cut after 2 digits", in, 1, 1, "47,2026-11-25,20:30,000.0,017.00,-111,03.9\r");
  // 0xFF junk line (erased flash) at the end
  snprintf(in, sizeof in, "%s%s\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\n", A, B);
  t("0xFF junk line", in, 1, 1, "45,2026-11-25,20:00,000.0,011.00,-111,03.9\r");
  // record with LF only (no CR)
  t("LF only", "45,2026-11-25,20:00,000.0,011.00,-111,03.9\n", 1, 1, "45,2026-11-25,20:00,000.0,011.00,-111,03.9");
  // a full 3-record tail exactly like the firmware reads it (138 bytes)
  snprintf(in, sizeof in, "%s%s%s", A, B, "46,2026-11-25,20:15,000.0,011.00,-111,03.9\r\n");
  t("3 whole records from start", in, 1, 1, "46,2026-11-25,20:15,000.0,011.00,-111,03.9\r");
  t("empty", "", 1, 0, "");
#endif
#if SYSTEM == 1
  t("TWS normal", "00,2026-11-25,08:45,23.4,078.0,01.20,123,-071,04.0\r\n01,2026-11-25,09:00,23.5,077.0,01.10,120,-071,04.0\r\n", 1, 1,
    "01,2026-11-25,09:00,23.5,077.0,01.10,120,-071,04.0\r");
  t("TWS cut", "00,2026-11-25,08:45,23.4,078.0,01.20,123,-071,04.0\r\n01,2026-11-25,09:00,23.5,0", 1, 1,
    "00,2026-11-25,08:45,23.4,078.0,01.20,123,-071,04.0\r");
  t("TWS (TRG-format line rejected)", "00,2026-11-25,08:45,23.4,078.0,01.20,123,-071,04.0\r\n01,2026-11-25,09:00,000.0,011.00,-111,03.9\r\n", 1, 1,
    "00,2026-11-25,08:45,23.4,078.0,01.20,123,-071,04.0\r");
#endif
#if SYSTEM == 2
  t("TWS-RF cut", "00,2026-11-25,08:45,000.00,23.4,078.0,01.20,123,-071,04.0\r\n01,2026-11-25,09:00,00", 1, 1,
    "00,2026-11-25,08:45,000.00,23.4,078.0,01.20,123,-071,04.0\r");
#endif
#if SYSTEM == 3
  t("TWSRP merged", "00,2026-11-25,08:45,000.00,23.4,078.0,01.20,123,0912.30,-071,04.0\r\n01,2026-1102,2026-11-25,09:15,001.50,23.6,076.0,01.00,118,0912.10,-071,04.0\r\n", 1, 1,
    "02,2026-11-25,09:15,001.50,23.6,076.0,01.00,118,0912.10,-071,04.0\r");
#endif
  printf("%s (%d failed)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails != 0;
}
