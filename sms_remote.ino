// =============================================================================================
// VARSHA SMS commands (v6.57): the LPC unit's command set and behaviour (AIO_LPC
// sim7600_driver.c sms_run / sim7600_check_incoming_sms, design section 7.4b), on the ESP32.
//
//   VARSHA <CMD> [value]   (any case, '=' optional), or the older #CMD[=value]
//
//   anyone : GET_STATUS, GET_GPS, GET_CONFIG
//   office : SET_TIME YYYYMMDDHHMMSS, SET_STN_ID <id>, SET_SERVER_1 (path, key may be left out) and SET_SERVER_2 host=..;port=..;path=/..;key=.. | OFF,
//            SET_SERVER_MODE 0|1|2, SET_OTA_SERVER <host> [port] | OFF, ADD_NUM / DEL_NUM <number>,
//            GET_NUM, STOP / RESUME, ERASE_DATA <this unit's ID>, RESTART, SET_RF_RES 0.25|0.5,
//            RESEND <from> [<to>] (YYYYMMDDHHMM: records up to 24 hours apart are sent once more)
//
// The text handling is the LPC's own sms_cmd.c (same file). Here: reading the SIM, who may do what,
// and what each command does on this unit. Every reply goes to the sender and starts "STN <id>".
//
// Each slot, after the send, the SIM is read once (AT+CMGL="ALL"): up to SMS_INBOX_MAX whole
// messages, each deleted by its index before it runs. More, or one cut off at the end of the copy,
// stay on the SIM for the next slot (a cut "SET_STN_ID 19" of 1903 must never run).
// =============================================================================================

#define SMS_INBOX_MAX 4
#define SMS_MAX_AGE_MIN (48 * 60)        // older commands are deleted unrun (field SIMs hold old ones)
#define SMS_SET_TIME_MAX_AGE_MIN 15      // SET_TIME only when fresh, by the network's clock
#define SMS_GET_REPEAT_MIN 10            // the same GET_ from the same sender: not answered again
#define SMS_OFFICE_MAX 5

static sms_in_t s_inbox[SMS_INBOX_MAX];
static char s_sms_list[2048];
static char s_sms_reply[200];

// GET_ commands answered lately: kept with the daily figures (health_day.ino, RTC_NOINIT memory)
#define s_answered (v657_rtc.answered)

// ---------------------------------------------------------------- small helpers
static void sms_now14(char out[16]) {
  portENTER_CRITICAL(&rtcTimeMux);
  snprintf(out, 16, "%04d%02d%02d%02d%02d%02d", current_year, current_month, current_day, current_hour,
           current_min, current_sec);
  portEXIT_CRITICAL(&rtcTimeMux);
}

static uint32_t sms_now_minutes() {
  int y, mo, d, h, mi;
  portENTER_CRITICAL(&rtcTimeMux);
  y = current_year; mo = current_month; d = current_day; h = current_hour; mi = current_min;
  portEXIT_CRITICAL(&rtcTimeMux);
  if (y < 2024 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  return DateTime(y, mo, d, h, mi, 0).unixtime() / 60;
}

// The station ID as the office knows it: numeric IDs padded to 6 digits
static const char *sms_stn() {
  static char shown[16];
  if (isDigitStr(station_name) && strlen(station_name) < 6) {
    snprintf(shown, sizeof(shown), "%06ld", atol(station_name));
  } else {
    snprintf(shown, sizeof(shown), "%s", station_name);
  }
  return shown;
}

static void sms_reply(const char *to, const char *text) {
  debugf("[SMS] Reply to %s: %s\n", to, text);
  sms_send_text(to, text, 60000);
}

// The network's time (AT+CCLK?, local time with the zone) as YYYYMMDDhhmmss, if it has one.
// REQUIRES: modemMutex held.
static bool sms_network_ts14(char out[16]) {
  SerialSIT.print("AT+CCLK?\r");
  if (!waitForResponse("OK", 2000)) return false;
  const char *p = strstr(modem_response_buf, "+CCLK: \"");
  int yy, mo, dd, hh, mi, ss;
  if (!p || sscanf(p + 8, "%2d/%2d/%2d,%2d:%2d:%2d", &yy, &mo, &dd, &hh, &mi, &ss) != 6) return false;
  if (yy < 24 || yy > 79 || mo < 1 || mo > 12 || dd < 1 || dd > 31) return false;   // no network time yet
  snprintf(out, 16, "20%02d%02d%02d%02d%02d%02d", yy, mo, dd, hh, mi, ss);
  return true;
}

// Sets the clock to a checked YYYYMMDDhhmmss (local time), as the server's correction does: the time
// only, the rain-day total is kept.
static bool sms_set_clock(const char ts[15]) {
  int y, mo, d, h, mi, s;
  if (sscanf(ts, "%4d%2d%2d%2d%2d%2d", &y, &mo, &d, &h, &mi, &s) != 6) return false;
  static const uint8_t mdays[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (d > mdays[mo - 1] || (mo == 2 && d == 29 && (y % 4) != 0)) return false;
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
  const DateTime before = rtc.now();
  rtc.adjust(DateTime(y, mo, d, h, mi, s));
  xSemaphoreGive(i2cMutex);
  health_note_clock_change((long)(DateTime(y, mo, d, h, mi, s).unixtime() - before.unixtime()));
  portENTER_CRITICAL(&rtcTimeMux);
  current_year = y; current_month = mo; current_day = d;
  current_hour = h; current_min = mi; current_sec = s;
  portEXIT_CRITICAL(&rtcTimeMux);
  debugf("[SMS] Clock set to %s\n", ts);
  return true;
}

// ---------------------------------------------------------------- office numbers (NVS "sms-cfg")
// Up to SMS_OFFICE_MAX, last 10 digits. Until changed by SMS the list is SMS_OFFICE_NUMBERS.
static void office_load(char nums[SMS_OFFICE_MAX][11]) {
  memset(nums, 0, SMS_OFFICE_MAX * 11);
  Preferences p;
  bool init = false;
  if (p.begin("sms-cfg", true)) {
    init = p.getBool("init", false);
    for (int i = 0; init && i < SMS_OFFICE_MAX; i++) {
      char key[4] = {'n', (char)('0' + i), 0, 0};
      p.getString(key, nums[i], 11);
    }
    p.end();
  }
  if (init) return;
  char list[96];
  snprintf(list, sizeof(list), "%s", SMS_OFFICE_NUMBERS);
  int n = 0;
  char *save = NULL;
  for (char *tok = strtok_r(list, ", ", &save); tok && n < SMS_OFFICE_MAX; tok = strtok_r(NULL, ", ", &save)) {
    if (sms_number_last10(tok, nums[n])) n++;
  }
}

static bool office_save(char nums[SMS_OFFICE_MAX][11]) {
  Preferences p;
  if (!p.begin("sms-cfg", false)) return false;
  bool ok = true;
  for (int i = 0; i < SMS_OFFICE_MAX; i++) {
    char key[4] = {'n', (char)('0' + i), 0, 0};
    ok &= p.putString(key, nums[i]) == strlen(nums[i]) || nums[i][0] == '\0';
  }
  ok &= p.putBool("init", true) > 0;
  p.end();
  return ok;
}

// v7.06 (user, 17 Dec 2026): STOP is kept for good (restart, power cut, update and ERASE_DATA leave it), and only a
// RESUME that reached the unit ended it. The keypad can too now (OFFICE SETTINGS, lcdkeypad.ino).
bool sending_set_stopped(bool stop) {
  live_post_muted = stop;
  Preferences p;
  if (!p.begin("sys-config", false)) return false;
  const bool ok = p.putBool("muted", stop) > 0;
  p.end();
  return ok;
}

static bool office_numbers_set() {
  Preferences p;
  if (!p.begin("sms-cfg", true)) return false;
  const bool set = p.getBool("init", false);
  p.end();
  return set;
}

// v7.06: anything the office changed for this unit (servers, office address, office numbers)
bool office_settings_changed() {
  return srv1.now.host[0] || server_mode != 0 || strcmp(secondaryServer.serverName, SERVER2_DOMAIN) != 0 ||
         ota_server_is_set() || office_numbers_set();
}

// All of it back to what is built into the firmware. Called with modemMutex held: not in the middle of a send.
bool office_settings_reset() {
  bool ok = server1_set("", 0, "", "") != -1;
  ok &= server_mode == 0 || server_mode_save(0);
  if (strcmp(secondaryServer.serverName, SERVER2_DOMAIN) != 0) {
    ok &= server2_save(SERVER2_DOMAIN, atoi(SERVER2_PORT), SERVER2_PATH, SERVER2_KEY);
  }
  if (ota_server_is_set()) ok &= ota_server_set(NULL, 0);
  if (office_numbers_set()) {
    Preferences p;
    if (p.begin("sms-cfg", false)) {
      ok &= p.putBool("init", false) > 0;   // the list built in is used again
      p.end();
    } else {
      ok = false;
    }
  }
  debugf("[CMD] Keypad: office settings back to the built-in ones: %s\n", ok ? "done" : "FAILED");
  return ok;
}

static int office_count(char nums[SMS_OFFICE_MAX][11]) {
  int c = 0;
  for (int i = 0; i < SMS_OFFICE_MAX; i++) c += (nums[i][0] != '\0');
  return c;
}

// v7.06: how many office numbers (GET CONFIG from the office page: the count only, not the numbers)
int sms_office_number_count() {
  char nums[SMS_OFFICE_MAX][11];
  office_load(nums);
  return office_count(nums);
}

static bool office_has(char nums[SMS_OFFICE_MAX][11], const char *from) {
  for (int i = 0; i < SMS_OFFICE_MAX; i++) {
    if (nums[i][0] && sms_number_same(from, nums[i])) return true;
  }
  return false;
}

// ---------------------------------------------------------------- repeats
// A message the network delivers twice (same sender, centre time stamp and text) runs once.
static bool sms_seen_before(const sms_in_t *m) {
  static sms_seen_t seen;
  static char text[SMS_SEEN_TEXT_LEN + 2];
  Preferences p;
  text[0] = '\0';
  if (p.begin("sms-cfg", true)) {
    p.getString("seen", text, sizeof(text));
    p.end();
  }
  sms_seen_parse(&seen, text);
  bool changed = false;
  if (sms_seen_repeat(&seen, m->from, m->ts, m->body, &changed)) return true;
  if (changed && sms_seen_format(&seen, text, sizeof(text)) > 0 && p.begin("sms-cfg", false)) {
    p.putString("seen", text);
    p.end();
  }
  return false;
}

// A GET_ answered to the same sender less than SMS_GET_REPEAT_MIN ago: the answer would be the same
static bool sms_answered_within(uint8_t key, const char *from10, uint32_t window_min);
static bool sms_get_answered_lately(sms_cmd_t cmd, const char *from10) {
  if (cmd != SMS_CMD_GET_STATUS && cmd != SMS_CMD_GET_GPS && cmd != SMS_CMD_GET_CONFIG && cmd != SMS_CMD_GET_NUM) {
    return false;
  }
  return sms_answered_within((uint8_t)cmd, from10, SMS_GET_REPEAT_MIN);
}
// v7.07: key 0xFE = a "NOT ALLOWED" reply: one an hour per number (a stranger's repeats each cost an SMS)
#define SMS_KEY_NOT_ALLOWED 0xFE
static bool sms_answered_within(uint8_t key, const char *from10, uint32_t window_min) {
  const uint32_t now = sms_now_minutes();
  int oldest = 0;
  const int n = sizeof(s_answered) / sizeof(s_answered[0]);
  for (int i = 0; i < n; i++) {
    sms_answered_t *a = &s_answered[i];
    if (now && a->num[0] && a->cmd == key && strcmp(a->num, from10) == 0 && now >= a->at_min &&
        now - a->at_min < window_min) {
      debugf("[SMS] Same request from %s %u min ago: not answered\n", from10, (unsigned)(now - a->at_min));
      return true;
    }
    if (!a->num[0] || a->at_min < s_answered[oldest].at_min) oldest = i;
  }
  memcpy(s_answered[oldest].num, from10, 11);
  s_answered[oldest].cmd = key;
  s_answered[oldest].at_min = now;
  return false;
}

// ---------------------------------------------------------------- the SIM's messages
// +CMGL: <i>,"REC UNREAD","<from>","","<yy/MM/dd,hh:mm:ss+zz>"\r\n<body>\r\n ... \r\nOK
// Only whole messages: one cut off by the end of the copy is not taken.
// v7.04: complete = false for a list cut by the buffer: a message must then be followed by the next
// one's header (its end may be missing, and an "OK" line inside it is not the list's end)
// Quoted fields of a +CMGL / +CMGR header line: status, sender, name, time stamp
static void sms_header_fields(const char *p, const char *line_end, sms_in_t *m) {
  const char *q[8];
  int nq = 0;
  m->from[0] = m->ts[0] = '\0';
  for (const char *c = p; c < line_end && nq < 8; c++) {
    if (*c == '"') q[nq++] = c;
  }
  if (nq >= 4 && (size_t)(q[3] - q[2] - 1) < sizeof(m->from)) {
    memcpy(m->from, q[2] + 1, q[3] - q[2] - 1);
    m->from[q[3] - q[2] - 1] = '\0';
  }
  if (nq >= 8 && (size_t)(q[7] - q[6] - 1) < sizeof(m->ts)) {
    memcpy(m->ts, q[6] + 1, q[7] - q[6] - 1);
    m->ts[q[7] - q[6] - 1] = '\0';
  }
}

// v7.07: the list gives the indexes only. The sender, time and text a command runs with come from
// AT+CMGR=<index> (sms_parse_cmgr): in the list a message's text can hold a whole "+CMGL: ..." line
// with an office number in it, which was read as another message from that number.
static int sms_split_inbox(const char *list, bool complete) {
  int n = 0;
  const char *p = strstr(list, "+CMGL: ");
  while (p && n < SMS_INBOX_MAX) {
    sms_in_t *m = &s_inbox[n];
    m->body[0] = '\0';
    m->index = atoi(p + 7);
    const char *line_end = strstr(p, "\r\n");
    if (!line_end) break;
    sms_header_fields(p, line_end, m);
    const char *body = line_end + 2;
    const char *next = strstr(body, "+CMGL: ");
    if (!complete && !next) break;   // the last message of a cut list: stays on the SIM
    const char *ok = strstr(body, "\r\nOK");
    const char *stop = next;
    if (ok && (!stop || ok < stop)) stop = ok;
    if (!stop) break;   // cut short: stays on the SIM
    size_t len = stop - body;
    sms_copy_body(m->body, sizeof(m->body), body, len); // v7.06: a long UCS2 one decoded, not cut
    n++;
    p = next;
  }
  return n;
}

// v7.07: one message as AT+CMGR=<i> gives it: +CMGR: "REC READ","<from>","","<ts>"\r\n<text>\r\n\r\nOK.
// Sender and time from the first line only (the modem's), the text up to the last OK. False when the
// answer holds no message (the index is empty, or the modem said ERROR).
static bool sms_parse_cmgr(const char *resp, int index, sms_in_t *m) {
  const char *p = strstr(resp, "+CMGR: ");
  if (!p) return false;
  const char *line_end = strstr(p, "\r\n");
  if (!line_end) return false;
  m->index = index;
  sms_header_fields(p, line_end, m);
  const char *body = line_end + 2;
  const char *stop = NULL;
  for (const char *k = strstr(body, "\r\nOK"); k; k = strstr(k + 1, "\r\nOK")) stop = k;
  if (!stop) stop = body + strlen(body);
  sms_copy_body(m->body, sizeof(m->body), body, stop - body);
  return m->from[0] != '\0';
}

// ---------------------------------------------------------------- the commands that change something
// v7.06: the stored records from one time to another go to the backlog, character for character as they were sent.
// The server may have them already (it then gets the same record twice). Slots filled in without a reading are left
// out: their zeros were never sent. Returns how many were queued, -1 = flash busy, -2 = no room in the backlog. Caller: GPRS task.
static int resend_range(uint64_t from, uint64_t to, int *skipped, int *failed) {
  *skipped = *failed = 0;
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) return -1;
  size_t waiting = 0;
  File u = SPIFFS.open("/unsent.txt", FILE_READ);
  if (u) {
    waiting = u.size();
    u.close();
  }
  if (waiting + 97u * record_length > (size_t)BACKLOG_MAX_RECORDS * record_length) {   // would push the oldest out
    xSemaphoreGive(fsMutex);
    return -2;
  }
  // The rain day's file holds 08:45 to 08:30 and has the closing date: from's own date, and the two days after
  int y = (int)(from / 100000000u), m = (int)(from / 1000000u % 100u), d = (int)(from / 10000u % 100u);
  int queued = 0;
  for (int day = 0; day < 3; day++, next_date(&d, &m, &y)) {
    char path[40], line[128];
    snprintf(path, sizeof(path), "/%s_%04d%02d%02d.txt", station_name, y, m, d);
    File f = SPIFFS.open(path, FILE_READ);
    if (!f) continue;
    while (f.available()) {
      esp_task_wdt_reset();
      const int l = f.readBytesUntil('\n', line, sizeof(line) - 3);
      line[l] = '\0';
      const uint64_t t = sms_record_time(line);
      if (t < from || t > to) continue;        // also one that can't be read (0)
      if (sms_record_is_filler(line)) {
        (*skipped)++;
        continue;
      }
      trim_whitespace(line);
      strcat(line, "\r\n");
      if (backlog_append_locked(line)) queued++;
      else (*failed)++;
      vTaskDelay(1);
    }
    f.close();
  }
  xSemaphoreGive(fsMutex);
  return queued;
}

// v7.06: one place for both ways in: an SMS from an office number (sms_run) and a signed command from the
// office page (ota_esp.ino, through remote_change_run). What happened goes to out ("STN <id> ..."). True: done, or it
// was so already.
// ---------------------------------------------------------------- v7.07 the unit's own number
// User, 18 Dec 2026: the office page did not know the units' mobile numbers, so SMS could not be tested or used.
// SIM_NUMBER [<office number>] [<USSD code>] (office numbers, or signed from the office page):
//   1. the number stored on the SIM (AT+CNUM, 3 s); many SIMs have none
//   2. if not, and a USSD code was given: asked of the network (AT+CUSD, 20 s), the session always closed after
//      (AT+CUSD=2). Not when roaming (may be charged); at most SIM_USSD_PER_DAY a day (NVS)
//   3. a test SMS to the office number, only if it is one of this unit's office numbers
// Answer: "STN <id> SIM <number> (SIM|USSD) ICCID <iccid> <operator>. TEST SMS SENT to <n>". A number found is kept in
// NVS ("sim-num") with the ICCID it belongs to and sent with the status and the daily report (health_day.ino).
// Nothing here can stop the slot: every wait has a limit, a failure only gives "NOT KNOWN".
// REQUIRES: modemMutex held (send_sms, office_cmd_step). Both modems (A7672S, SIM7600).
#include "sim_number.h"
#define SIM_USSD_PER_DAY 3

// The number kept for the SIM now in the unit, or false
bool sim_number_known(char out[14]) {
  out[0] = '\0';
  if (strlen(cached_iccid) < 10) return false;
  Preferences p;
  if (!p.begin("sim-num", true)) return false;
  char iccid[25] = "";
  p.getString("iccid", iccid, sizeof(iccid));
  p.getString("num", out, 14);
  p.end();
  if (strcmp(iccid, cached_iccid) != 0 || !out[0]) {
    out[0] = '\0';
    return false;
  }
  return true;
}

static void sim_number_keep(const char *num, char src) {
  Preferences p;
  if (!p.begin("sim-num", false)) return;
  char iccid[25] = "", old[14] = "";
  p.getString("iccid", iccid, sizeof(iccid));
  p.getString("num", old, sizeof(old));
  if (strcmp(iccid, cached_iccid) != 0 || strcmp(old, num) != 0) {   // written only when it changes
    p.putString("iccid", cached_iccid);
    p.putString("num", num);
    p.putChar("src", src);
  }
  p.end();
}

// One more USSD try today? (counts it)
static bool sim_ussd_allowed_today() {
  int y, mo, d;
  portENTER_CRITICAL(&rtcTimeMux);
  y = current_year; mo = current_month; d = current_day;
  portEXIT_CRITICAL(&rtcTimeMux);
  const uint32_t today = (uint32_t)y * 10000u + mo * 100u + d;
  Preferences p;
  if (!p.begin("sim-num", false)) return false;
  uint8_t n = p.getUInt("ud", 0) == today ? p.getUChar("un", 0) : 0;
  const bool ok = n < SIM_USSD_PER_DAY;
  if (ok) {
    p.putUInt("ud", today);
    p.putUChar("un", n + 1);
  }
  p.end();
  return ok;
}

// The rest of the line that starts at tag, read into modem_response_buf (ms at most)
static void sim_read_line_rest(const char *tag, unsigned long ms) {
  size_t len = strlen(modem_response_buf);
  const uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    const char *p = strstr(modem_response_buf, tag);
    if (p && strpbrk(p, "\r\n")) return;
    while (SerialSIT.available() && len < sizeof(modem_response_buf) - 1) {
      char c = SerialSIT.read();
      modem_response_buf[len++] = c ? c : ' ';
      modem_response_buf[len] = '\0';
    }
    esp_task_wdt_reset();
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}

// Roaming (registration 5) on 2G/3G or LTE
static bool sim_roaming() {
  const char *ask[2] = {"AT+CREG?\r", "AT+CEREG?\r"};
  const char *tag[2] = {"+CREG:", "+CEREG:"};
  for (int i = 0; i < 2; i++) {
    SerialSIT.print(ask[i]);
    if (!waitForResponse("OK", 2000)) continue;
    const char *p = strstr(modem_response_buf, tag[i]);
    int n = -1, stat = -1;
    if (p && sscanf(p + strlen(tag[i]), " %d,%d", &n, &stat) == 2 && stat == 5) return true;
  }
  return false;
}

static bool sim_number_find(const char *arg, char *out, size_t osz) {
  const char *stn = sms_stn();
  char office[11], ussd[21];
  if (!sim_arg_parse(arg, office, ussd)) {
    snprintf(out, osz, "STN %s NOT DONE: use SIM_NUMBER [office number] [USSD code like *1#]", stn);
    return false;
  }
  char nums[SMS_OFFICE_MAX][11];
  office_load(nums);
  if (office[0] && !office_has(nums, office)) {   // checked first: nothing is done for a wrong number
    snprintf(out, osz, "STN %s NOT DONE: %s is not an office number", stn, office);
    return false;
  }
  if (strlen(cached_iccid) < 10) get_ccid(cached_iccid, sizeof(cached_iccid));
  char num[14] = "";
  char src = 0;
  const char *why = "";
  SerialSIT.print("AT+CNUM\r");
  if (waitForResponse("OK", 3000) && sim_cnum_pick(modem_response_buf, num)) src = 'S';
  if (!src && !ussd[0]) why = "none on SIM, no USSD code";
  if (!src && ussd[0]) {
    if (sim_roaming()) {
      why = "none on SIM, roaming: no USSD";
    } else if (!sim_ussd_allowed_today()) {
      why = "none on SIM, USSD 3 a day used";
    } else {
      char cmd[48], text[180];
      int m = -1;
      snprintf(cmd, sizeof(cmd), "AT+CUSD=1,\"%s\",15\r", ussd);
      debugf("[SIM] USSD %s\n", ussd);
      SerialSIT.print(cmd);
      const bool got = waitForResponse("+CUSD:", 20000);
      if (got) sim_read_line_rest("+CUSD:", 3000);
      const bool have_text = got && sim_cusd_text(modem_response_buf, text, sizeof(text), &m);
      if (have_text) debugf("[SIM] USSD answer (%d): %s\n", m, text);
      SerialSIT.print("AT+CUSD=2\r");   // always: a menu left open would hold the next USSD and some modems' SMS
      waitForResponse("OK", 2000);
      if (have_text && sim_number_pick(text, num)) {
        src = 'U';
      } else {
        why = !got ? "none on SIM, no USSD answer" : m == 4 ? "none on SIM, USSD not supported"
              : have_text ? "none on SIM, no number in USSD answer" : "none on SIM, USSD gave no text";
      }
    }
  }
  if (src) sim_number_keep(num, src);
  int l;
  if (src) {
    l = snprintf(out, osz, "STN %s SIM %s (%s)", stn, num, src == 'S' ? "SIM" : "USSD");
  } else {
    char kept[14];
    l = sim_number_known(kept) ? snprintf(out, osz, "STN %s SIM %s (KEPT)", stn, kept)
                               : snprintf(out, osz, "STN %s SIM NOT KNOWN (%s)", stn, why);
  }
  if (l > 0 && (size_t)l < osz) l += snprintf(out + l, osz - l, " ICCID %s %.12s", cached_iccid[0] ? cached_iccid : "?", carrier);
  bool ok = true;
  if (office[0]) {
    char t[120];
    snprintf(t, sizeof(t), "STN %s TEST SMS from this unit's SIM. Reply VARSHA GET_STATUS to test SMS", stn);
    ok = sms_send_text(office, t, 60000);
    if (l > 0 && (size_t)l < osz) snprintf(out + l, osz - l, ok ? ". TEST SMS SENT to %s" : ". TEST SMS FAILED to %s", office);
  }
  return ok;
}
// ---------------------------------------------------------------- end of v7.07 the unit's own number

static bool cmd_change(sms_cmd_t cmd, const char *arg, char *out, size_t osz) {
  const char *stn = sms_stn();
  bool done = false;
  switch (cmd) {
  case SMS_CMD_GET_NUM: {
    char nums[SMS_OFFICE_MAX][11];
    office_load(nums);
    int len = snprintf(out, osz, "STN %s OFFICE NUMBERS:", stn);
    for (int i = 0; i < SMS_OFFICE_MAX && len > 0 && (size_t)len < osz; i++) {
      if (nums[i][0]) len += snprintf(out + len, osz - len, " %s", nums[i]);
    }
    done = true;
    break;
  }
  case SMS_CMD_SET_TIME: {
    char ts[15];
    if (sms_parse_time(arg, ts) && sms_set_clock(ts)) {
      snprintf(out, osz, "STN %s TIME SET %.14s", stn, ts);
      done = true;
    } else {
      snprintf(out, osz, "STN %s TIME NOT SET: use SET_TIME YYYYMMDDHHMMSS", stn);
    }
    break;
  }
  case SMS_CMD_SET_STN_ID: {
    // Bihar IDs are 8 digits on its server (stored here as 6 when they fit); others 6
    const int digits = strstr(UNIT, "BIHAR") ? 8 : 6;
    char id[12];
    char old[16];
    snprintf(old, sizeof(old), "%s", stn);
    if (!sms_parse_station_id(arg, digits, id, sizeof(id))) {
      snprintf(out, osz, "STN %s ID NOT SET: 1 to %d digits, not all 0", stn, digits);
      break;
    }
    const long v = atol(id);
    char store[12];
    if (v <= 999999L) snprintf(store, sizeof(store), "%06ld", v);
    else snprintf(store, sizeof(store), "%ld", v);
    if (atol(old) == v) {
      snprintf(out, osz, "STN %s ID ALREADY %s", stn, store);
      done = true;
      break;
    }
    // As from the keypad: the old station's records and backlog are cleared (they would go out
    // under the new ID)
    set_station_id(store, true);
    snprintf(out, osz, "STN %s ID SET: %s -> %s (old records cleared)", store, old, store);
    done = true;
    break;
  }
  case SMS_CMD_SET_SERVER_1: {   // v7.06: the old server is kept until the new one has stored a record (server1.h)
    char host[64], path[64], key[15];
    uint16_t port = 0;
    bool off = false;
    if (!sms_parse_server1(arg, host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off)) {
      snprintf(out, osz, "STN %s SERVER 1 NOT SET: host=..;port=..;path=/..;key=.. or OFF", stn);
      break;
    }
    const int r = server1_set(off ? "" : host, port, path, key);
    const srv1_addr_t *a = srv1_now(&srv1, &srv1_built_in);
    done = r >= 0;
    if (r < 0) {
      snprintf(out, osz, "STN %s SERVER 1 NOT SET: %s", stn, r == -1 ? "flash write failed" : "no server in this unit");
    } else if (srv1.state == SRV1_TRIAL) {
      snprintf(out, osz, "STN %s SERVER 1 %s TRIAL %.40s:%s%.30s", stn, r ? "ON" : "ALREADY ON", a->host, a->port, a->path);
    } else {
      snprintf(out, osz, "STN %s SERVER 1 %s %.40s:%s%.30s", stn, r ? "SET" : "ALREADY", a->host, a->port, a->path);
    }
    break;
  }
  case SMS_CMD_SET_SERVER_2: {
    char host[64], path[64], key[15];
    uint16_t port = 0;
    bool off = false;
    if (!sms_parse_server2(arg, host, sizeof(host), &port, path, sizeof(path), key, sizeof(key), &off)) {
      snprintf(out, osz, "STN %s SERVER 2 NOT SET: host=..;port=..;path=/..;key=.. or OFF", stn);
      break;
    }
    if (!server2_save(off ? "" : host, port, path, key)) {
      snprintf(out, osz, "STN %s SERVER 2 NOT SET: flash write failed", stn);
    } else if (off) {
      server_mode_save(0);   // nothing to send to
      snprintf(out, osz, "STN %s SERVER 2 OFF, MODE 0", stn);
      done = true;
    } else {
      snprintf(out, osz, "STN %s SERVER 2 SET %.40s:%u%.40s MODE %d", stn, host, (unsigned)port, path, server_mode);
      done = true;
    }
    break;
  }
  case SMS_CMD_SET_SERVER_MODE: {
    const int mode = (arg[0] >= '0' && arg[0] <= '2' && arg[1] == '\0') ? arg[0] - '0' : -1;
    if (mode < 0) {
      snprintf(out, osz, "STN %s MODE NOT SET: 0 server 1, 1 server 2, 2 both", stn);
    } else if (mode > 0 && !secondaryServer.serverName[0]) {
      snprintf(out, osz, "STN %s MODE NOT SET: set SERVER_2 first", stn);
    } else {
      done = server_mode_save(mode);
      snprintf(out, osz, done ? "STN %s MODE %d SET" : "STN %s MODE NOT SET (%d): flash write failed",
               stn, mode);
    }
    break;
  }
  case SMS_CMD_SET_OTA_SERVER: {
    char host[44];
    uint16_t port = 80;
    bool off = false;
    if (!sms_parse_ota_server(arg, host, sizeof(host), &port, &off)) {
      snprintf(out, osz, "STN %s OTA SERVER NOT SET: host [port], or OFF", stn);
    } else if (!ota_server_set(off ? NULL : host, port)) {
      snprintf(out, osz, "STN %s OTA SERVER NOT SET: flash write failed", stn);
    } else {
      snprintf(out, osz, "STN %s OTA SERVER %s %s:%d", stn, off ? "DEFAULT" : "SET", ota_server_host(), ota_server_port());
      done = true;
    }
    break;
  }
  case SMS_CMD_ADD_NUM:
  case SMS_CMD_DEL_NUM: {
    char nums[SMS_OFFICE_MAX][11];
    office_load(nums);
    char num[11];
    // v7.07: one number only: "ADD_NUM 9980945474 2" took the last 10 of all digits (8094547472)
    int ndig = 0;
    bool one_number = true;
    for (const char *c = arg; *c; c++) {
      if (*c >= '0' && *c <= '9') ndig++;
      else if (*c != '+' && *c != ' ' && *c != '-') one_number = false;
    }
    if (!one_number || ndig < 10 || ndig > 13 || !sms_number_last10(arg, num)) {
      snprintf(out, osz, "STN %s NUMBER NOT CHANGED: give 10 digits", stn);
      break;
    }
    int at = -1, free_at = -1;
    for (int i = 0; i < SMS_OFFICE_MAX; i++) {
      if (nums[i][0] && strcmp(nums[i], num) == 0) at = i;
      if (!nums[i][0] && free_at < 0) free_at = i;
    }
    const bool add = (cmd == SMS_CMD_ADD_NUM);
    if (add && at >= 0) {
      snprintf(out, osz, "STN %s %s ALREADY AN OFFICE NUMBER", stn, num);
      done = true;
      break;
    }
    if (add && free_at < 0) {
      snprintf(out, osz, "STN %s LIST FULL (%d): DEL_NUM one first", stn, SMS_OFFICE_MAX);
      break;
    }
    if (!add && at < 0) {
      snprintf(out, osz, "STN %s %s IS NOT IN THE LIST", stn, num);
      break;
    }
    if (!add && office_count(nums) <= 1) {
      snprintf(out, osz, "STN %s LAST OFFICE NUMBER: ADD_NUM another first", stn);
      break;
    }
    if (add) strcpy(nums[free_at], num);
    else nums[at][0] = '\0';
    if (office_save(nums)) {
      snprintf(out, osz, "STN %s %s %s, %d OFFICE NUMBERS", stn, num, add ? "ADDED" : "REMOVED", office_count(nums));
      done = true;
    } else {
      snprintf(out, osz, "STN %s %s NOT %s: flash write failed", stn, num, add ? "ADDED" : "REMOVED");
    }
    break;
  }
  case SMS_CMD_ERASE_DATA: {
    // The ID must be this unit's (leading zeros ignored), so a message meant for another unit can't
    char id[12] = "";
    if (!sms_parse_station_id(arg, 8, id, sizeof(id)) || atol(id) != atol(stn)) {
      snprintf(out, osz, "STN %s NOT ERASED: send VARSHA ERASE_DATA %s (this unit's ID)", stn, stn);
      break;
    }
    snprintf(out, osz, "STN %s ERASING ALL DATA (records, backlog). The unit restarts", stn);
    force_delete_data = true;   // done by the GPRS task after this slot's commands (the answer goes first)
    done = true;
    break;
  }
  case SMS_CMD_RESTART:   // v7.06
    snprintf(out, osz, "STN %s RESTARTING", stn);
    force_restart = true;       // by the GPRS task after this slot's commands (the answer goes first)
    done = true;
    break;
  case SMS_CMD_SET_RF_RES: {   // v7.06: as on the keypad: records in the old resolution are wiped, then a restart
#if SYSTEM == 1
    snprintf(out, osz, "STN %s NO RAIN GAUGE ON THIS UNIT", stn);
#else
    const int res = sms_parse_rf_res(arg);
    if (res == 0) {
      snprintf(out, osz, "STN %s RAIN RESOLUTION NOT SET: 0.25 or 0.5", stn);
      break;
    }
    const float v = res / 100.0f;
    if (fabsf(RF_RESOLUTION - v) < 0.01f) {
      snprintf(out, osz, "STN %s RAIN RESOLUTION ALREADY %.2f", stn, v);
      done = true;
      break;
    }
    bool ok = false;
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
      File f = SPIFFS.open("/rf_res.txt", FILE_WRITE);
      if (f) {
        f.print(v, 2);
        f.close();
      }
      xSemaphoreGive(fsMutex);
    }
    Preferences p;
    if (p.begin("sys-config", false)) {
      ok = p.putFloat("rf_res", v) > 0;   // this one is read first at boot: without it the old value would come back
      p.end();
    } else {
      ok = false;
    }
    if (!ok) {
      snprintf(out, osz, "STN %s RAIN RESOLUTION NOT SET: flash write failed", stn);
      break;
    }
    snprintf(out, osz, "STN %s RAIN RESOLUTION %.2f -> %.2f (old records cleared). The unit restarts", stn, RF_RESOLUTION, v);
    RF_RESOLUTION = v;          // now, not at the restart: a second one in the same slot (0.25, then 0.5) was answered
                                // "ALREADY 0.50" against the old value, and the unit came back at 0.25
    force_delete_data = true;   // the wipe and restart of ERASE_DATA
    done = true;
#endif
    break;
  }
  case SMS_CMD_RESEND: {   // v7.06
    uint64_t from = 0, to = 0;
    int skipped = 0, failed = 0;
    if (!sms_parse_range(arg, &from, &to)) {
      snprintf(out, osz, "STN %s NOT SENT AGAIN: use RESEND YYYYMMDDHHMM YYYYMMDDHHMM, at most 24 hours", stn);
      break;
    }
    const int n = resend_range(from, to, &skipped, &failed);
    if (n < 0) {
      snprintf(out, osz, "STN %s NOT SENT AGAIN: %s", stn, n == -1 ? "flash busy, send it again" : "too many records waiting already");
      break;
    }
    int l = snprintf(out, osz, n ? "STN %s %d RECORDS TO BE SENT AGAIN" : "STN %s NO RECORDS FOR THAT TIME", stn, n);
    if (skipped && l < (int)osz) l += snprintf(out + l, osz - l, ", %d WITHOUT A READING LEFT OUT", skipped);
    if (failed && l < (int)osz) l += snprintf(out + l, osz - l, ", %d NOT QUEUED (flash)", failed);
    if (n && live_post_muted && l < (int)osz) snprintf(out + l, osz - l, ", WAITING FOR RESUME");
    done = n > 0 && failed == 0;
    break;
  }
  case SMS_CMD_STOP:
  case SMS_CMD_RESUME: {
    const bool stop = (cmd == SMS_CMD_STOP);
    if (live_post_muted == stop) {
      snprintf(out, osz, stop ? "STN %s SENDING ALREADY STOPPED" : "STN %s ALREADY SENDING", stn);
      done = true;
      break;
    }
    const bool ok = sending_set_stopped(stop);
    done = ok;
    if (!ok) {
      snprintf(out, osz, "STN %s NOT CHANGED: flash write failed", stn);
    } else if (stop) {
      snprintf(out, osz, "STN %s SENDING STOPPED. Records kept on the unit, SMS still answered. VARSHA RESUME to restart", stn);
    } else {
      snprintf(out, osz, "STN %s SENDING RESUMED from the next slot", stn);
    }
    break;
  }
  case SMS_CMD_SIM_NUMBER:   // v7.07
    done = sim_number_find(arg, out, osz);
    break;
  default:
    snprintf(out, osz, "STN %s UNKNOWN COMMAND", stn);
    break;
  }
  return done;
}

// v7.06: a signed command from the office page, as the text of its SMS without the VARSHA ("SET_SERVER_MODE 2").
// Its signature is checked by the caller. Only the commands of cmd_change.
bool remote_change_run(const char *text, char *out, size_t osz) {
  static char body[224], arg[192];
  snprintf(body, sizeof(body), "VARSHA %s", text);
  const sms_cmd_t cmd = sms_cmd_parse(body, arg, sizeof(arg));
  if (!sms_cmd_needs_office(cmd)) {
    snprintf(out, osz, "STN %s UNKNOWN COMMAND", sms_stn());
    return false;
  }
  debugf("[CMD] Office: command %d, value '%s'\n", (int)cmd, arg);
  return cmd_change(cmd, arg, out, osz);
}

// ---------------------------------------------------------------- one command
static void sms_run(sms_in_t *m) {
  static char arg[192];   // v7.06: was 96: a long SET_SERVER_2 was cut, its key lost
  char *out = s_sms_reply;
  const size_t osz = sizeof(s_sms_reply);

  if (sms_decode_ucs2(m->body)) debugln("[SMS] UCS2 message decoded");
  const sms_cmd_t cmd = sms_cmd_parse(m->body, arg, sizeof(arg));
  if (cmd == SMS_CMD_NONE) {
    debugf("[SMS] Not a command (from %s): deleted\n", m->from);
    return;
  }
  char now14[16];
  sms_now14(now14);
  long age = 0;
  if (sms_age_minutes(m->ts, now14, &age) && age > SMS_MAX_AGE_MIN) {
    debugf("[SMS] Command sent %ld min ago (%.17s): too old, not run\n", age, m->ts);
    return;
  }
  char from10[11];
  if (!sms_number_last10(m->from, from10)) {
    debugf("[SMS] Command from non-phone sender %s: ignored\n", m->from);
    return;
  }
  if (sms_seen_before(m)) {
    debugf("[SMS] Same message from %s delivered again (%.17s): not run twice\n", from10, m->ts);
    return;
  }
  char nums[SMS_OFFICE_MAX][11];
  office_load(nums);
  const char *stn = sms_stn();
  // v7.06: an advert or private message with a '#' in it got "UNKNOWN COMMAND" as an answer. Office
  // numbers, and anyone who wrote VARSHA, still get it.
  if (cmd == SMS_CMD_UNKNOWN && !sms_has_keyword(m->body) && !office_has(nums, m->from)) {
    debugf("[SMS] '#' but no command (from %s): ignored\n", m->from);
    return;
  }
  debugf("[SMS] Command %d from %s, value '%s'\n", (int)cmd, from10, arg);

  if (sms_cmd_needs_office(cmd) && !office_has(nums, m->from)) {
    if (sms_answered_within(SMS_KEY_NOT_ALLOWED, from10, 60)) return;
    snprintf(out, osz, "STN %s: NOT ALLOWED from %s (office numbers only)", stn, from10);
    sms_reply(m->from, out);
    return;
  }
  if (sms_get_answered_lately(cmd, from10)) return;

  switch (cmd) {
  case SMS_CMD_GET_STATUS:
    prepare_and_send_status(m->from, true);
    return;
  case SMS_CMD_GET_GPS:
    get_lat_long_date_time(m->from, true);
    return;
  case SMS_CMD_GET_CONFIG:
    // v7.07: SENDING STOPPED first: at the end it was the part cut off at 160 characters
    snprintf(out, osz, "STN %s%s %s FW %s MODE %d S2 %.40s%s%.30s NUMS %d OTA %.30s:%d", stn,
             live_post_muted ? " SENDING STOPPED" : "", UNIT, FIRMWARE_VERSION,
             server_mode, secondaryServer.serverName[0] ? secondaryServer.serverName : "NONE",
             secondaryServer.serverName[0] ? ":" : "", secondaryServer.serverName[0] ? secondaryServer.Port : "",
             office_count(nums), ota_server_host(), ota_server_port());
    break;
  case SMS_CMD_SET_TIME: {
    // Only a fresh one: an SMS can wait hours, and an old time moves the clock back over slots
    // already sent. Aged by the network's clock, not this unit's (which may be what is wrong).
    char net14[16];
    long set_age = 0;
    // v7.07: no network time: aged by this unit's clock when that is valid (the check was skipped)
    bool have_now = sms_network_ts14(net14);
    if (!have_now) {
      int y, mo, d, h, mi, se;
      portENTER_CRITICAL(&rtcTimeMux);
      y = current_year; mo = current_month; d = current_day; h = current_hour; mi = current_min; se = current_sec;
      portEXIT_CRITICAL(&rtcTimeMux);
      if (y >= 2025 && y < 2100) {
        snprintf(net14, sizeof(net14), "%04d%02d%02d%02d%02d%02d", y, mo, d, h, mi, se);
        have_now = true;
      }
    }
    if (have_now && sms_age_minutes(m->ts, net14, &set_age) && set_age > SMS_SET_TIME_MAX_AGE_MIN) {
      snprintf(out, osz, "STN %s TIME NOT SET: SMS was %ld min old. Send it again", stn, set_age);
    } else {
      cmd_change(cmd, arg, out, osz);
    }
    break;
  }
  case SMS_CMD_GET_NUM:
  case SMS_CMD_SET_STN_ID:
  case SMS_CMD_SET_SERVER_1:
  case SMS_CMD_SET_SERVER_2:
  case SMS_CMD_SET_SERVER_MODE:
  case SMS_CMD_SET_OTA_SERVER:
  case SMS_CMD_ADD_NUM:
  case SMS_CMD_DEL_NUM:
  case SMS_CMD_ERASE_DATA:
  case SMS_CMD_STOP:
  case SMS_CMD_RESUME:
  case SMS_CMD_RESTART:
  case SMS_CMD_SET_RF_RES:
  case SMS_CMD_RESEND:
  case SMS_CMD_SIM_NUMBER:
    cmd_change(cmd, arg, out, osz);   // v7.06: shared with the office page
    break;
  default:
    // v7.06: the whole list was over 160 characters: the modem refused it and this answer never went out
    snprintf(out, osz, "STN %s UNKNOWN COMMAND. After VARSHA: GET_STATUS GET_GPS GET_CONFIG GET_NUM STOP RESUME RESTART RESEND "
             "SET_TIME SET_STN_ID SET_RF_RES ERASE_DATA", stn);
    break;
  }
  sms_reply(m->from, out);
}

// v7.04: the rest of an SMS list that did not fit the buffer (or was cut short) is read off the UART
// and dropped until the modem has been quiet for 300 ms (8 s at most)
static void sms_drain_list() {
  const uint32_t t0 = millis();
  uint32_t last_rx = millis();
  size_t dropped = 0;
  while (millis() - t0 < 8000 && millis() - last_rx < 300) {
    while (SerialSIT.available()) {
      SerialSIT.read();
      dropped++;
      last_rx = millis();
    }
    esp_task_wdt_reset();
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
  if (dropped) debugf("[SMS] %u bytes of the list dropped (read next slot)\n", (unsigned)dropped);
}

// ---------------------------------------------------------------- each slot
// Reads the SIM once and runs the commands found. Called by the GPRS task after the slot's send.
void send_sms() {
  if (modem_reset_this_slot) {   // v7.07: the modem was just power-cycled and is not on the network yet
    debugln("[SMS] Modem reset in this slot: SIM read next slot.");
    portENTER_CRITICAL(&syncMux);
    if (sync_mode == eSMSStart) sync_mode = eSMSStop;
    portEXIT_CRITICAL(&syncMux);
    return;
  }
  set_sys_status("CHECKING SMS");
  if (xSemaphoreTake(modemMutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
    debugln("[SMS] Modem busy: SIM not read this slot.");
    // v7.04: the callers set eSMSStart before this call; left set, the GPRS task took it for a keypad
    // request and sent a status SMS nobody asked for
    portENTER_CRITICAL(&syncMux);
    if (sync_mode == eSMSStart) sync_mode = eSMSStop;
    portEXIT_CRITICAL(&syncMux);
    return;
  }
  SerialSIT.print("AT+CMGF=1\r");
  waitForResponse("OK", 2000);
  // The buffer is cleared before the command and not after it, so the start of a long list
  // can't be dropped; the wait is for the list's own closing line ("OK" alone can be in a message)
  flushSerialSIT();
  modem_response_buf[0] = '\0';   // the no-flush wait appends to what is there
  SerialSIT.print("AT+CMGL=\"ALL\"\r");
  const bool listed = waitForResponseNoFlush("\r\nOK\r\n", 6000);
  // v7.04: a list longer than the buffer (about 10 messages: operator offers fill field SIMs) never
  // showed its closing OK, so nothing was read or deleted: the SIM stayed full and no command ever
  // ran again. The whole messages at the start of the list are handled (a message cut off by the end
  // of the buffer is not taken), up to SMS_INBOX_MAX a slot, until the SIM is empty.
  // Also a list that started and did not finish for another reason (6 s not enough, a message line
  // that reads "ERROR"): the same safe reading (only messages followed by the next one's header).
  const bool cut = !listed && strstr(modem_response_buf, "+CMGL: ") != NULL;
  if (!listed) sms_drain_list(); // the rest of the list must not be read as the deletes' answer
  int n = 0;
  if (listed || cut) {
    snprintf(s_sms_list, sizeof(s_sms_list), "%s", modem_response_buf);
    n = sms_split_inbox(s_sms_list, listed);
    if (cut) debugf("[SMS] SIM list not read to its end: %d whole message(s) at its start handled now\n", n);
  } else {
    debugf("[SMS] SIM not read: %.60s\n", modem_response_buf);
  }
  if (n == 0 && listed) debugln("[SMS] No SMS waiting.");
  for (int i = 0; i < n; i++) {
    bool twice = false;   // v7.07: an index a message's text repeated
    for (int j = 0; j < i; j++) twice |= s_inbox[j].index == s_inbox[i].index;
    if (twice || s_inbox[i].index < 0) continue;
    char cmd[24];
    // v7.07: the message read again by its index: sender and text as the modem holds them
    snprintf(cmd, sizeof(cmd), "AT+CMGR=%d\r", s_inbox[i].index);
    flushSerialSIT();
    modem_response_buf[0] = '\0';
    SerialSIT.print(cmd);
    const bool read_whole = waitForResponseNoFlush("\r\nOK\r\n", 3000);
    sms_in_t one;
    const bool got = sms_parse_cmgr(modem_response_buf, s_inbox[i].index, &one);
    if (!read_whole) sms_drain_list();
    if (!got) {
      if (strstr(modem_response_buf, "+CMGR: ") == NULL) {
        debugf("[SMS] No message at index %d: nothing done\n", s_inbox[i].index);
        continue;
      }
      one.body[0] = '\0';   // a message the modem holds but that cannot be read: deleted, not run
    }
    snprintf(cmd, sizeof(cmd), "AT+CMGD=%d\r", s_inbox[i].index);
    SerialSIT.print(cmd);
    if (!waitForResponse("OK", 5000)) {
      debugf("[SMS] Could not delete message %d: not run (it would run again)\n", s_inbox[i].index);
      continue;
    }
    if (got) sms_run(&one);
  }
  portENTER_CRITICAL(&syncMux);
  if (sync_mode != eHttpBegin) sync_mode = eSMSStop; // v7.04: never over a slot send asked for meanwhile
  portEXIT_CRITICAL(&syncMux);
  xSemaphoreGive(modemMutex);
}
