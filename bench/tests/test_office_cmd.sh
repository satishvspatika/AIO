#!/bin/bash
# v7.06: office commands end to end: the unit's code (test_office_cmd.cpp) against the real lpc_ota.py on this Mac.
# From bench/tests:  ./test_office_cmd.sh [scratch folder]
set -u
T=${1:-$(mktemp -d)}; D=$(mktemp -d "$T/srv.XXXX"); O=../../../AIO_LPC/ota_server; P=5079; U=http://127.0.0.1:$P
sed -n '/^#define OFFICE_CMD_MAX/,/^void ota_slot_step/p' ../../ota_esp.ino | sed '$d' > "$T/cmd.inc"
c++ -std=c++17 -Wall -I"$T" test_office_cmd.cpp -o "$T/oc" || exit 1
export LPCOTA_DATA=$D LPCOTA_PORT=$P LPCOTA_BIND=127.0.0.1 LPCOTA_PASSWORD=testonly PYTHONDONTWRITEBYTECODE=1
export LPCOTA_CMD_KEY=${KEY:-0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef}
python3 $O/lpc_ota.py > "$D/log" 2>&1 & SP=$!; trap 'kill $SP' EXIT; sleep 2
bad=0
want() { if grep -qE -- "$2" <<< "$3"; then echo "ok    $1"; else echo "FAIL  $1: wanted '$2' in:"; echo "$3" | tail -12; bad=1; fi; }
not() { if grep -qE -- "$2" <<< "$3"; then echo "FAIL  $1: found '$2'"; bad=1; else echo "ok    $1"; fi; }
db() { sqlite3 -cmd '.timeout 3000' "$D/ota.db" "$1"; }
J="$D/jar"
# v7.07: every office form carries the login's form token (csrf): read it from a page first
tok() { curl -s -b "$J" "$U/?tab=commands" | grep -o "name='csrf' value='[0-9a-f]*'" | head -1 | cut -d"'" -f4; }
post() { curl -s -b "$J" -c "$J" -o /dev/null -w '%{redirect_url}' "$U$1" -d "csrf=$(tok)" "${@:2}" | python3 -c 'import sys,urllib.parse as u;print(u.unquote(sys.stdin.read()))'; }
ch() { post /cmd -d "stn=$K" -d "cmd=$1" --data-urlencode "back=/s?k=$K" "${@:2}"; }
curl -s "$U/lpc/check?id=E001982&p=11&cc=00000000&v=7.06&c=AAAA1111&s=0&t=00000000&w=0" > /dev/null
K=$(db 'select key from stations')
want "no login, no command" '/login$' "$(ch STOP -d sure=1)"; want "nothing queued" '^0$' "$(db 'select count(*) from commands')"
post /login -d user=admin -d password=testonly > /dev/null
want "not before the unit asked with z" 'not asked for signed' "$(ch STOP -d sure=1)"
out=$("$T/oc" $P 20 21 22 19 23); want "once an hour: slots 19 and 23 only" 'SLOT 22 requests=0.*' "$out"; want "asks at 19" 'SLOT 19 requests=1' "$out"
asks() { grep -oE 'requests=[1-9]' <<< "$1" | wc -l | tr -d ' '; }
want "24 times a day" '^24$' "$(asks "$("$T/oc" $P $(seq 0 95))")"; want "low battery: 6 times a day, not never" '^6$' "$(asks "$("$T/oc" $P lowbat $(seq 0 95))")"
want "stop queued" 'Stop sending: waiting' "$(ch STOP -d sure=1)"
# v7.07: the unit signed its questions above: a question without its signature gets no signed command and uses up no offer
n0=$(db "select sends from commands where state='wait'")
not "unsigned question: no signed command" ' SET ' "$(curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.07&z=0123456789abcdef")"
not "wrong signature: no signed command" ' SET ' "$(curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.07&z=0123456789abcdef&h=0000000000000000")"
want "no offer used up" "^$n0\$" "$(db "select sends from commands where state='wait'")"
ci=$(db "select id from commands where state='wait'"); curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.07&a=$ci&r=BADSIG" > /dev/null
want "unsigned BADSIG cancels nothing" '^wait$' "$(db "select state from commands where id=$ci")"
want "stop twice" 'already waiting' "$(ch STOP -d sure=1)"
want "bad mode" 'Choose which' "$(ch SET_SERVER_MODE -d mode=7 -d sure=1)"
want "bad path" 'path starts' "$(ch SET_SERVER_2 -d host=a.b.in -d path=x -d sure=1)"
want "field split refused" 'path starts|key has|host name' "$(ch SET_SERVER_2 -d host=a.b.in --data-urlencode 'path=/x;key=evil' -d sure=1)"
want "erase needs the tick" 'tick the box to confirm Erase all data' "$(ch ERASE_DATA)"
want "new ID needs the tick" 'tick the box' "$(ch SET_STN_ID -d id=1990)"; want "stop needs the tick" 'tick the box to confirm' "$(post /cmd -d stn=$K -d cmd=STOP)"
want "ID 0" 'not all 0' "$(ch SET_STN_ID -d id=0 -d sure=1)"
for c in "SET_SERVER_2 -d host=rtdas.example.net -d port=8085 -d path=/a/b -d key=abc -d sure=1" "SET_SERVER_MODE -d mode=2 -d sure=1" "ADD_NUM -d num=9000000001" "DEL_NUM -d num=9000000002 -d sure=1"; do ch $c > /dev/null; done
out=$("$T/oc" $P follow 1 2)
want "stop runs" '^RUN STOP$' "$out"; want "server 2 runs" '^RUN SET_SERVER_2 host=rtdas.example.net;port=8085;path=/a/b;key=abc$' "$out"
want "each ran once (5)" 'SLOT 2 .*runs=5' "$out"
want "done, with its text" "STOP\|done\|\{\"m\": \"STN 001982 DID STOP & 100% \+/ok\"\}" "$(db "select cmd,state,reply from commands where cmd='STOP'")"
want "a failed one is Not done" 'DEL_NUM\|failed' "$(db "select cmd,state from commands where cmd='DEL_NUM'")"
pg=$(curl -s -b "$J" "$U/s?k=$K"); want "page shows Done" 'Done</span>' "$pg"; not "server key not shown" 'key=abc<' "$(grep -o "class='sub'>host=[^<]*<" <<< "$pg")"
# a lost answer: given again, not run again
ch SET_TIME > /dev/null; out=$("$T/oc" $P follow loseans 1 getans 2)
want "lost answer: run once" 'SLOT 2 .*runs=1' "$out"; want "lost answer: answered again" 'done already' "$out"; want "lost answer: done" 'done' "$(db "select state from commands where cmd='SET_TIME'")"
# altered on the way, given again later, another station, wrong key
ch SET_SERVER_MODE -d mode=1 -d sure=1 > /dev/null; out=$("$T/oc" $P follow forge 1)
want "altered: refused" 'Signature wrong' "$out"; not "altered: not run" '^RUN' "$out"; want "altered: shown" 'badsig' "$(db "select state from commands where arg='SET_SERVER_MODE 1'")"
ch RESUME > /dev/null; out=$("$T/oc" $P follow 1 replay 2); want "recorded one: refused" 'Signature wrong' "$out"; want "recorded one: run once only" 'SLOT 2 .*runs=1' "$out"
ch GET_NUM > /dev/null; n=$(db "select max(id) from commands")
curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.06" > /dev/null; want "old firmware is not given it" '^0$' "$(db "select sends from commands where id=$n")"
curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.06&z=0123456789abcdef" > /dev/null
curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.06&z=0123456789abcdef&a=$n&r=OK" > /dev/null; curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.06&z=0123456789abcdef&a=$n&r=OK&g=00000000000000000000000000000000&m=x" > /dev/null
want "a made-up answer is not taken" 'wait' "$(db "select state from commands where id=$n")"
# new station ID: the answer arrives under the old number, or (lost) the new one
out=$("$T/oc" $P follow 1); ch SET_STN_ID -d id=1990 -d sure=1 > /dev/null; out=$("$T/oc" $P follow 1); want "station ID" '^RUN SET_STN_ID 1990$' "$out"
want "erase with the tick" 'Erase all data: waiting' "$(ch ERASE_DATA -d sure=1)"; out=$("$T/oc" $P follow 1); want "erase" '^RUN ERASE_DATA 1982$' "$out"
post /cmd -d cmd=STATUS -d stn=$K > /dev/null; out=$("$T/oc" $P follow 1); want "status still works" 'STATUS\|done' "$(db "select cmd,state from commands order by id desc limit 1")"
ch SET_OTA_SERVER -d host=new.example.net -d port=80 -d sure=1 > /dev/null; out=$("$T/oc" $P follow 1 2)
want "new office server: answered to the old one" '^ANSWER to devctl' "$out"; want "new office server: used next" '^ASK to new.example.net' "$out"; want "new office server: done" 'done' "$(db "select state from commands where cmd='SET_OTA_SERVER'")"
# 17 Dec 2026: send again, restart, rain resolution
D1=$(TZ=Asia/Kolkata date -v-1d +%Y-%m-%d); D2=$(TZ=Asia/Kolkata date +%Y-%m-%d); X=$(TZ=Asia/Kolkata date -v+2d +%Y-%m-%d)
want "resend: no date" 'Give the date' "$(ch RESEND -d from=22:30)"; want "resend: not a record time" '00, 15, 30 and 45' "$(ch RESEND -d date=$D1 -d from=22:31)"
want "resend: to come" 'still to come' "$(ch RESEND -d date=$X -d from=22:30)"; want "rain: 0.3 refused" 'Choose the rain' "$(ch SET_RF_RES -d res=0.3 -d sure=1)"
want "rain: needs the tick" 'tick the box' "$(ch SET_RF_RES -d res=0.5)"
ch RESEND -d date=$D1 -d from=22:45 > /dev/null; ch RESEND -d date=$D1 -d from=22:30 -d to=00:15 > /dev/null; ch SET_RF_RES -d res=0.25 -d sure=1 > /dev/null; ch RESTART -d sure=1 > /dev/null
out=$("$T/oc" $P follow 1 2); want "resend: one" "^RUN RESEND ${D1//-/}2245\$" "$out"; want "resend: over midnight" "^RUN RESEND ${D1//-/}2230 ${D2//-/}0015\$" "$out"
want "rain resolution" '^RUN SET_RF_RES 0.25$' "$out"; want "restart" '^RUN RESTART$' "$out"
# 17 Dec 2026: server 1
want "server 1: no host" 'Server 1: give a host' "$(ch SET_SERVER_1 -d port=80 -d sure=1)"; want "server 1: field split refused" 'Server 1: the path' "$(ch SET_SERVER_1 -d host=a.b.in --data-urlencode 'path=/x;key=evil' -d sure=1)"
want "server 1: needs the tick" 'tick the box' "$(ch SET_SERVER_1 -d host=new.example.net)"
ch SET_SERVER_1 -d host=new.example.net -d port=8085 -d sure=1 > /dev/null; ch SET_SERVER_1 -d host=new.example.net -d path=/a/b -d key=topsecret -d sure=1 > /dev/null; ch SERVER_1_DEFAULT -d sure=1 > /dev/null; ch CONFIG > /dev/null
out=$("$T/oc" $P follow 1 2); want "server 1: host and port" '^RUN SET_SERVER_1 host=new.example.net;port=8085$' "$out"; want "server 1: all" '^RUN SET_SERVER_1 host=new.example.net;port=80;path=/a/b;key=topsecret$' "$out"; want "server 1: built-in" '^RUN SET_SERVER_1 OFF$' "$out"
pg=$(curl -s -b "$J" "$U/s?k=$K"); not "server 1: key not shown" "class='sub'>[^<]*topsecret" "$pg"; want "settings show server 1 on trial" 'Server 1</span> rec.example.net:8085 .new, on trial' "$pg"
want "commands page opens" "id='cform'" "$(curl -s -b "$J" "$U/?tab=commands")"
# several stations at once
for n in 2001 2002 2003; do curl -s "$U/lpc/check?id=E00$n&p=11&cc=00000000&v=7.06&c=AAAA1111&s=0&t=00000000&w=0" > /dev/null; curl -s "$U/lpc/cmd?id=E00$n&p=11&v=7.06&z=0123456789abcdef" > /dev/null; done
curl -s "$U/lpc/check?id=E002004&p=11&cc=00000000&v=7.04&c=AAAA1111&s=0&t=00000000&w=0" > /dev/null
many=$(db "select '-d stn='||key from stations where shown_id like 'E00200%'" | tr '\n' ' ')
want "erase to several refused" 'one station at a time' "$(post /cmd $many -d cmd=ERASE_DATA -d sure=4)"; want "new ID to several refused" 'one station at a time' "$(post /cmd $many -d cmd=SET_STN_ID -d id=2009 -d sure=4)"
want "confirmed for another number" 'tick the box to confirm Stop sending for 4 stations' "$(post /cmd $many -d cmd=STOP -d sure=1)"
want "wrong field: nothing queued" '0$' "$(post /cmd $many -d cmd=SET_SERVER_MODE -d mode=9 -d sure=4 > /dev/null; db "select count(*) from commands where key in (select key from stations where shown_id like 'E00200%')")"
m=$(post /cmd $many -d cmd=SET_SERVER_MODE -d mode=0 -d sure=4); want "three of four" 'waiting for .*2001.*2003.*Skipped .*2004.*7.06' "$m"
want "one batch" '^3\|1$' "$(db "select count(*),count(distinct batch) from commands where key in (select key from stations where shown_id like 'E00200%')")"
want "history: one line" '3 stations' "$(curl -s -b "$J" "$U/cmd/live?f=waiting")"; b=$(db 'select max(batch) from commands')
want "live list: Cancel carries the form token" "cmd/cancel.*name='csrf'" "$(curl -s -b "$J" "$U/cmd/live?f=waiting")"
want "history: opened" 's\?k=E002002' "$(curl -s -b "$J" "$U/cmd/live?o=$b")"; want "history: one station found" '002003' "$(curl -s -b "$J" "$U/cmd/live?q=2003")"; not "history: others not shown" '002001' "$(curl -s -b "$J" "$U/cmd/live?q=2003" | sed 's/"seen".*//')"
want "cancel all waiting" 'Cancelled for 3 stations' "$(post /cmd/cancel -d batch=$b)"; want "cancel 0 refused" 'no such command' "$(post /cmd/cancel -d batch=0)"
# 18 Dec 2026: SIM number and test SMS
want "sim: bad USSD code refused" 'USSD code: starts' "$(ch SIM_NUMBER -d num=9980945474 --data-urlencode 'ussd=*1#;ATD')"
want "sim: bad office number refused" 'Office number for the test SMS' "$(ch SIM_NUMBER -d num=12345)"
ch SIM_NUMBER -d num=+91-9980945474 --data-urlencode 'ussd=*1#' > /dev/null
want "sim: sent as text" '^SIM_NUMBER 9980945474 \*1#$' "$(db "select arg from commands where cmd='SIM_NUMBER'")"
out=$("$T/oc" $P follow 1); want "sim: runs signed" '^RUN SIM_NUMBER 9980945474 \*1#$' "$out"; want "sim: socket closed first" '^SOCK CLOSED$' "$out"
want "sim: number stored" '^9480012345\|USSD\|89917190324928135642$' "$(db "select mobile,mobile_src,iccid from stations where key='$K'")"
pg=$(curl -s -b "$J" "$U/s?k=$K"); want "sim: shown on the station page" '9480012345</b> <span class=.mute.>asked of the network' "$pg"
want "sim: found by number" "s\?k=$K" "$(curl -s -b "$J" -o /dev/null -w '%{redirect_url}' "$U/find?q=94800123")"
want "sim: found by ICCID" "s\?k=$K" "$(curl -s -b "$J" -o /dev/null -w '%{redirect_url}' "$U/find?q=8991719032492813")"
want "sim: typed number refused" 'Not saved' "$(post /station/mobile -d key=$K -d mobile=12345)"
want "sim: typed number saved" 'mobile number saved' "$(post /station/mobile -d key=$K --data-urlencode 'mobile=+91 70123 45678')"
want "sim: typed" '^7012345678\|typed$' "$(db "select mobile,mobile_src from stations where key='$K'")"
curl -s "$U/lpc/check?id=$K&p=11&cc=00000000&v=7.07&c=AAAA1111&s=0&t=00000000&w=0&bv=4.0&sim=89911111111111111111" > /dev/null
want "sim: new SIM clears the old number" '^\|89911111111111111111$' "$(db "select mobile,iccid from stations where key='$K'")"
want "sim: SIM change in the events" 'SIM changed' "$(db "select text from events order by id desc limit 3")"
curl -s "$U/lpc/check?id=$K&p=11&cc=00000000&v=7.07&c=AAAA1111&s=0&t=00000000&w=0&bv=4.0&sim=89911111111111111111&mob=5754100012345" > /dev/null
want "sim: M2M number from the report" '^5754100012345\|unit$' "$(db "select mobile,mobile_src from stations where key='$K'")"
# 19 Dec 2026: battery, slots sent today and records waiting with the hourly question
MET=$(python3 -c 'import time;print(time.strftime("%Y%m%d",time.gmtime(time.time()+19800+86400-31500)))')
hour() { HOURLY=$1 "$T/oc" $P 19 > /dev/null; curl -s -b "$J" "$U/live?k=$K"; }
want "hourly: count against the slots due" '"hourly": "1 of [0-9]+ slots sent today, 3 waiting, battery 4\.05 V"' "$(hour "4.05,$MET,1,3")"
want "hourly: 96 sent is never over the slots due" '"96 of 96 slots sent today' "$(hour "4.05,$MET,96,0")"
want "hourly: wrong unit date, no count" '"hourly": "0 waiting, battery 3\.90 V"' "$(hour "3.90,20200101,5,0")"
want "hourly: on the station page" 'At its last hourly contact' "$(curl -s -b "$J" "$U/s?k=$K")"
want "hourly: in the station list" "js-hourly'>0 waiting" "$(curl -s -b "$J" "$U/?tab=stations&type=11")"
hour "x<b>,1,2,3" > /dev/null; curl -s "$U/lpc/cmd?id=E001982&p=11&v=7.07&z=0123456789abcdef&u=1.11,$MET,1,1" > /dev/null
want "hourly: damaged or unsigned not taken" '^3.90,20200101,5,0$' "$(db "select hourly from stations where key='$K'")"
# 18 Dec 2026 office page safety
code() { curl -s -o /dev/null -w '%{http_code}' "$@"; }
want "post without the form token refused" '^403$' "$(code -b "$J" "$U/cmd" -d "stn=$K" -d cmd=STATUS)"
want "post from another site refused" '^403$' "$(code -b "$J" -H 'Origin: http://evil.example' "$U/cmd" -d "csrf=$(tok)" -d "stn=$K" -d cmd=STATUS)"
want "HEAD on a unit address refused" '^405$' "$(code -I "$U/lpc/check?id=E009999&p=11&cc=00000000&v=7.06&c=AAAA1111&s=0&t=00000000&w=0")"
want "HEAD made no station" '^0$' "$(db "select count(*) from stations where key='E009999'")"
curl -s -b "$J" "$U/logout" > /dev/null; want "a GET to /logout does not log out" "id='cform'" "$(curl -s -b "$J" "$U/?tab=commands")"
want "find: one station opens it" 's\?k=E002002' "$(curl -s -b "$J" -o /dev/null -w '%{redirect_url}' "$U/find?q=2002")"
want "find: several listed" 'matching.*200.*>4<' "$(curl -s -b "$J" "$U/find?q=200")"
want "new ID already used refused" 'already has the ID 2002' "$(post /cmd -d stn=E002001 -d cmd=SET_STN_ID -d id=2002 -d sure=1)"
curl -s "$U/lpc/check?id=E003001&p=12&cc=00000000&v=7.06&c=AAAA1111&s=0&t=00000000&w=0" > /dev/null
want "server address across networks refused" 'one network at a time' "$(post /cmd -d stn=E002001 -d stn=E003001 -d cmd=SET_SERVER_2 -d host=a.b.in -d path=/x -d sure=2)"
want "add an AIO9 station by number: E form" '^1$' "$(post /station/add -d id=1985 -d profile=11 > /dev/null; db "select count(*) from stations where key='E001985'")"
post /logout > /dev/null; want "logout by the button" '/login' "$(curl -s -b "$J" -o /dev/null -w '%{redirect_url}' "$U/?tab=commands")"
[ -s "$D/log" ] && grep -q Traceback "$D/log" && { echo "FAIL server error"; tail -20 "$D/log"; bad=1; }
[ $bad = 0 ] && echo "office_cmd: all OK" || echo "office_cmd: FAILED"; exit $bad
