#!/bin/bash
# Every host test on the sources as they are now. From bench/tests:  ./run_all.sh    Last line: how many failed.
cd "$(dirname "$0")"; T=$(mktemp -d); R=../..; bad=0; n=0
H=~/aio9_toolchain/acli/data/packages/esp32/tools/esp32-libs/3.3.6/include
CC="cc -Wall -I$T -I$R"; CX="c++ -std=c++17 -Wall -I$T -I$R"
cut_() { sed -n "$1" "$R/$2" > "$T/$3"; [ -s "$T/$3" ] || { echo "FAIL  $3: nothing cut out of $2"; bad=$((bad+1)); }; }
run() { n=$((n+1)); local name=$1; shift
  if bash -c "$*" > "$T/out" 2>&1 && ! grep -qE '^ *FAIL|FAILED' "$T/out"; then printf 'OK    %-16s %s\n' "$name" "$(tail -1 "$T/out" | cut -c1-90)"
  else bad=$((bad+1)); echo "FAIL  $name"; tail -8 "$T/out"; fi; }
cut_ '/^static bool cipopen_ok/,/^}/p' gprs_http.ino cip.inc
cut_ '/v7.03: GPRS battery checks/,/v6.56 H-4: one place/p' global_functions.ino gb.inc
grep '^#define GPRS_BAT_' $R/globals.h > "$T/gb_def.inc"
cut_ '/^bool backlog_append_locked/,/---- end of v7.06 live mark/p' global_functions.ino lm.inc
cut_ '/^static bool body_is_foreign_page/,/^}/p' gprs_http.ino page.inc
cut_ '/^static int resend_range/,/^}/p' sms_remote.ino resend.inc
cut_ '/^static void unit_doc_name/,/^}/p;/^static bool changed_to_bihar/,/^}/p;/^static const char .unit_network/,/^}/p;/^static bool changed_network/,/^}/p' AIO9_5.0.ino bih.inc
cut_ '/---- v7.04 backlog answer handling/,/---- end of v7.04 backlog answer handling/p' gprs_http.ino bk.inc
grep -E '^#define BACKLOG_(STRIKES|NOANSWER)_MAX' $R/globals.h > "$T/bk_def.inc"
cut_ '/---- v7.07 slots delivered/,/---- end of v7.07 slots delivered/p' health_day.ino seen.inc
cut_ '/^struct hd_seen_t/,/^};/p' remote_health_types.h seen_t.inc
cut_ '/^static void sms_header_fields/,/^}/p;/^static int sms_split_inbox/,/^}/p;/^static bool sms_parse_cmgr/,/^}/p' sms_remote.ino sms.inc
cc -c -I$R $R/sms_cmd.c -o "$T/sms_cmd.o" || bad=$((bad+1))
run sim_rain      "$CC -O2 -DSYSTEM=0 sim_rain.c -o $T/a && $T/a"
run sms_cmd       "$CC sms_cmd_test.c $T/sms_cmd.o -o $T/b && $T/b"
run fault_guard   "$CC test_fault_guard.c -o $T/c && $T/c"
run keep_state    "$CC test_keep_state.c -o $T/d && $T/d"
for s in 0 1 2 3; do run last_record_S$s "$CC -DSYSTEM=$s test_last_record.c -o $T/e$s && $T/e$s"; done
run sd_search     "$CC test_sd_search.c -o $T/f && $T/f"
run sim_number    "$CC test_sim_number.c -o $T/p && $T/p"
run ulp_rain      "cc -Iulpstub -I$H/ulp/ulp_fsm/include -I$H/ulp/ulp_common/include -I$R test_ulp_rain.c -o $T/g && $T/g"
run cipopen       "$CX test_cipopen.cpp -o $T/h && $T/h"
run gprs_bat      "$CX test_gprs_bat.cpp -o $T/i && $T/i"
run live_mark     "$CX -DSYSTEM=0 test_live_mark.cpp -o $T/j && $T/j"
run resend        "$CX test_resend.cpp $T/sms_cmd.o -o $T/k && $T/k"
run safe_rtc      "c++ -std=c++17 -Wall -Irtcstub -I$R test_safe_rtc.cpp -o $T/l && $T/l"
run to_bihar      "$CX test_to_bihar.cpp -o $T/m && $T/m"
run office_srv    "$CX test_office_srv.cpp -o $T/o && $T/o"
run v704          "$CX test_v704.cpp $T/sms_cmd.o -o $T/n && $T/n"
run office_cmd    "bash test_office_cmd.sh"
run slots_once    "$CX test_slots_once.cpp -o $T/q && $T/q"
run server1       "bash test_server1.sh"
run bad_line      "bash test_bad_line.sh"
run rf_res        "bash test_rf_res.sh"
echo "$n tests, $bad failed"; exit $((bad != 0))
