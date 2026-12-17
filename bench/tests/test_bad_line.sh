#!/bin/sh
# v7.06: a damaged backlog line must be skipped, not written over the stack (the parse of prepare_data_and_send,
# cut from gprs_http.ino, for each system; built with the address checker)
cd "$(dirname "$0")" && mkdir -p ../work || exit 1
SRC=../../gprs_http.ino; fail=0
for S in 0 1 2 3; do
  { cat <<'C'
#include <stdio.h>
#include <string.h>
#define debugln(x)
static int success_count, temp_sampleNo, temp_year, temp_month, temp_day, temp_hr, temp_min, temp_sig, temp_dir;
static float temp_bat, temp_instrf, temp_crf, temp_temp, temp_hum, temp_avg_ws, temp_press;
static void parse(const char *charArray) {
C
    awk '/^  const char \*charArray = gprs_payload;/{a=1} a&&/^#if SYSTEM == 0/{p=1} /v7.02: the current record must be THIS/{exit} p' $SRC
    cat <<'C'
}
int main() {
  char big[600]; memset(big, '7', 599); big[599] = 0;
  const char *bad[] = {"45,2026-11-25,20:146,2026-11-25,20:30,000.0,xx,garbled,garbled,garbled", big, "@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@@", ""};
  for (int i = 0; i < 4; i++) { success_count = 0; parse(bad[i]); if (success_count != 2) { printf("FAIL: bad line %d not skipped\n", i); return 1; } }
  // an old FTP-form record is still read
  success_count = 0;
  parse(OLD);
  if (success_count || temp_year != 2026 || temp_hr != 19 || temp_min != 45 || temp_sampleNo != 44) { printf("FAIL: old form not read\n"); return 1; }
  puts("OK"); return 0;
}
C
  } > ../work/bad_line_$S.cpp
  case $S in
    0) OLD='003655;2025-08-18,19:45;00.50;12.50;-079;13.13';;
    1) OLD='003655;2025-08-18,19:45;021.5;099.9;00.0;023;-079;13.13';;
    2) OLD='003655;2025-08-18,19:45;12.50;021.5;099.9;00.0;023;-079;13.13';;
    3) OLD='003655;2025-08-18,19:45;12.50;021.5;099.9;00.0;023;0911.00;-079;13.13';;
  esac
  OLD=$(echo "$OLD" | sed 's/2025/2026/')
  printf 'damaged line, SYSTEM %s: ' $S
  c++ -w -g -fsanitize=address,undefined -DSYSTEM=$S -DOLD="\"$OLD\"" -o ../work/bad_line_$S ../work/bad_line_$S.cpp && ../work/bad_line_$S 2>../work/bad_line_$S.err || { grep -m1 "ERROR: Addr" ../work/bad_line_$S.err; fail=1; }
done
exit $fail
