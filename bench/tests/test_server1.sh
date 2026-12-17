#!/bin/bash
# v7.06: SET_SERVER_1 against dummy servers on this Mac. From bench/tests:  ./test_server1.sh [loud]
set -u
T=$(mktemp -d); P=5180; H=../../gprs_http.ino
cut_() { sed -n "$1" "$2" > "$T/$3"; [ -s "$T/$3" ] || { echo "FAIL: $3 is empty"; exit 1; }; }
cut_ '/^static bool body_is_foreign_page/,/^static bool srv1_tried/p' $H srv_a.inc
cut_ '/^srv1_t srv1;/,/^\/\/ Server 2 (SMS SET_SERVER_2)/p' ../../gprs_health.ino srv_b.inc
cut_ '/^static bool cipopen_ok/,/--- METHOD 2: FALLBACK/p' $H srv_c.inc
printf '  http_stack_prepare(); (void)robust; return 0;\n}\n' >> "$T/srv_c.inc"
cut_ '/^static void server1_first_try() {/,/^}/p' $H srv_d.inc
cut_ '/^  if (srv1_trial_slot \&\& !srv1_tried)/,/^  }/p' $H srv_e.inc
cc -c -I../.. ../../sms_cmd.c -o "$T/sms_cmd.o" && c++ -std=c++17 -Wall -I"$T" -I../.. test_server1.cpp "$T/sms_cmd.o" -o "$T/t" || exit 1
python3 dummy_servers.py "$T" $P & SP=$!; trap 'kill $SP' EXIT; sleep 1
"$T/t" "$T" $P ${1:-}
