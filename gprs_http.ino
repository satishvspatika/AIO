#include "globals.h"


static bool http_stack_prepare(); // v6.56 M-3 (defined below)
static bool queue_slot_record();                   // v7.04 (defined below)
// v7.06: a web page where the server's short answer should be ("recharge your SIM" from the operator, a
// proxy's own page): HTTP 200, but the record did not arrive. KSNDMC only: every answer seen from it says
// Success (761 of 761), so a page is taken as delivered only with that word in it. The other servers'
// answers have not been seen: a page from them still counts as delivered, or one that answers with a page
// would never be taken to have accepted anything.
static bool body_is_foreign_page(const char *b, const char *host) {
  return strstr(host, "ksndmc.net") && (strstr(b, "<html") || strstr(b, "<HTML") || strstr(b, "<!doctype") || strstr(b, "<!DOCTYPE")) &&
         !strstr(b, "Success") && !strstr(b, "SUCCESS");
}
// v7.06: a server set from the office (server1.h): the same check for a page, whatever its name
static const char *page_check_host() {
  const char *h = httpSet[http_no].serverName;
  return srv1.now.host[0] && !strcmp(h, srv1.now.host) ? "ksndmc.net" : h;
}
static bool srv1_trial_slot = false; // this slot's record goes to the server on trial first
static bool srv1_trying = false;     // that try is running
static bool srv1_tried = false;      // it was made: connected, refused or not answered
static void server1_first_try();
static bool secondary_send_active = false;         // v7.04: dual mode, the copy to server 2 is being sent
// v7.04: the backlog record that the server answered without accepting, and in how many slots (RTC
// memory: kept over deep sleep; a restart starts the count again, which only costs more tries)
static RTC_DATA_ATTR uint32_t bk_strike_key = 0;
static RTC_DATA_ATTR uint8_t bk_strike_n = 0;

// ---- v7.04 backlog answer handling (bench/tests/test_backlog_strike.cpp builds this block as it is)
static uint32_t bk_record_key(const char *rec) { // FNV-1a of the record text
  uint32_t h = 2166136261UL;
  for (const char *p = rec; *p; p++) {
    h ^= (uint8_t)*p;
    h *= 16777619UL;
  }
  return h ? h : 1;
}
enum { BK_SENT, BK_SKIP, BK_SET_ASIDE, BK_STOP }; // int: the Arduino build's prototypes see no .ino types
// What the backlog loop does with one record after the send (code: send_at_cmd_data's result as
// prepare_data_and_send leaves it). delivered_this_slot: something reached the server this slot.
//   1 sent: pointer moves on (a strike on it is cleared)
//   2 not a record: skipped
//   3 rejected outright: set aside at once (v6.56 H-2 skipped it)
//   4 answered, not accepted: a strike if delivered_this_slot (else the server itself may be failing:
//     stop, no strike); set aside at the BACKLOG_STRIKES_MAX-th strike, else stop until next slot
//   0 (no answer): stop, the network failed
// The strike count is kept for one record at a time (key), so one strike a slot at most: the loop
// stops after a strike.
static int bk_answer_action(int code, bool delivered_this_slot, uint32_t key, uint32_t *strike_key,
                            uint8_t *strike_n) {
  switch (code) {
  case 1:
    if (*strike_key == key) *strike_n = 0;
    return BK_SENT;
  case 2:
    return BK_SKIP;
  case 3:
    return BK_SET_ASIDE;
  case 4:
    if (!delivered_this_slot) return BK_STOP;
    if (key != *strike_key) {
      *strike_key = key;
      *strike_n = 0;
    }
    if (*strike_n < 255) (*strike_n)++;
    return (*strike_n >= BACKLOG_STRIKES_MAX) ? BK_SET_ASIDE : BK_STOP;
  default:
    return BK_STOP;
  }
}
// ---- end of v7.04 backlog answer handling
static void live_record_not_delivered(const char *why);

// v7.06: this slot's record to the server on trial, once. Not taken: the old server's address is put in place for the
// rest of the slot (the record's other tries, the backlog), with its key in the record. success_count: 1 or 0.
static void server1_first_try() {
  debugf("[SRV1] On trial: %s:%s%s\n", httpSet[http_no].serverName, httpSet[http_no].Port, httpSet[http_no].Link);
  srv1_trying = srv1_tried = true;
  success_count = send_at_cmd_data(http_data, false);
  srv1_trying = false;
  if (success_count == 1) return;
  success_count = 0;
  server1_use_old();
  httpPostRequest[0] = '\0'; // built again from httpSet if the modem's own HTTP is used
  static char with_key[sizeof(http_data)];
  if (sms_payload_with_key(http_data, httpSet[http_no].Key, with_key, sizeof(with_key))) strcpy(http_data, with_key);
  debugf("[SRV1] Not taken (%s): the record goes to %s now.\n", diag_http_fail_reason, httpSet[http_no].serverName);
}

void prepare_data_and_send() {

  // v5.65 P0: Range guard for server configuration index
  // v7.04: every return sets success_count; the callers used to read the last send's value
  success_count = 0;
  if (http_no < 0 || http_no >= (int)(sizeof(httpSet) / sizeof(httpSet[0]))) {
    debugf("[HTTP] FATAL: http_no out of range (%d). Aborting send.\n",
           http_no);
    return;
  }

  esp_task_wdt_reset();

  // v5.83: If we are in backlog mode, the buffer was ALREADY filled by
  // gprs_core so we skip the early-return check and let the loop process it. if
  // (strlen(gprs_payload) < 10 && data_mode == eUnsentData) { ... }

  // v5.65: Guard against unconfigured UNIT string (http_no == -1).
  // Without this, httpSet[-1] or httpSet[11+] causes memory corruption.
  // http_no = -1 is set by setup() when UNIT doesn't match any known branch.
  const int httpSet_count = (int)(sizeof(httpSet) / sizeof(httpSet[0]));
  if (http_no < 0 || http_no >= httpSet_count) {
    debugln("[HTTP] FATAL: http_no out of range. UNIT/SYSTEM not configured!");
    debugln(
        "[HTTP] Check UNIT and SYSTEM defines in globals.h. Aborting send.");
    success_count = 0;
    return;
  }

  if (data_mode == eCurrentData) {

    debugln();
    debugln("*********  Sending Current data to main server... ***********");
    debugln();
    snprintf(temp_file, sizeof(temp_file), "%s", cur_file);

  } else if (data_mode == eClosingData) {

    debugln();
    debugln("*********  Sending PREVIOUS day's last_data/8:30am data to main "
            "server... ***********");
    debugln();
    previous_rfclose_day = rf_cls_dd;
    previous_rfclose_month = rf_cls_mm;
    previous_rfclose_year = rf_cls_yy;
    previous_date(
        &previous_rfclose_day, &previous_rfclose_month,
        &previous_rfclose_year); // to ge the previous rf_close_date file
    snprintf(temp_file, sizeof(temp_file), "/%s_%04d%02d%02d.txt", station_name,
             previous_rfclose_year, previous_rfclose_month,
             previous_rfclose_day);
  }

  if (data_mode == eCurrentData || data_mode == eClosingData) {
    // v5.83 Hardening: Zero out the payload buffer BEFORE file read
    // to prevent stale RAM data from leaking if a file read fails.
    memset(gprs_payload, 0, sizeof(gprs_payload));

    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      bool day_file_read = false; // v7.04
      File file1 = SPIFFS.open(temp_file, FILE_READ);
      if (file1) {
        day_file_read = true;
        debug("SPIFF FILE EXISTS ....");
        debugln(temp_file);
        s = file1.size();
        // v5.85 Hardened: Safely jump back ~3 records to generously accommodate
        // highly variable negative/positive decimal string fluctuations without
        // accidentally landing inside the final record and swallowing it.
        int seek_back = (record_length * 3);
        s = (s > (size_t)seek_back) ? (s - seek_back) : 0;

        file1.seek(s);

        if (s > 0) {
          // Skip partial line
          while (file1.available()) {
            char c = file1.read();
            if (c == '\n')
              break;
          }
        }

        // Read the actual last valid record into gprs_payload
        // v5.85: Iterate to the very last line to guarantee we don't pull
        // the previous slot if the record size was smaller than seek_back.
        char temp_buf[sizeof(gprs_payload)];
        while (file1.available()) {
          int len = read_line_to_buf(file1, temp_buf, sizeof(temp_buf));
          if (len > 10) {
            strcpy(gprs_payload, temp_buf);
          }
        }
        file1.close();
      } else {
        debugln("Failed to open temp_file for reading");
      }
      xSemaphoreGive(fsMutex);
      if (strlen(gprs_payload) < 10) {
        // v7.04: a day file read with no record in it: nothing to send this slot (2, the backlog
        // still goes). Not opened: 0 (send_http_data then queues the slot's record if it is there).
        success_count = day_file_read ? 2 : 0;
        return;
      }
    } else {
      debugln("[FS] Mutex Timeout: Skipping main data read.");
      success_count = 0; // v7.04: send_http_data queues the slot's record
      return;
    }
  }

  const char *charArray = gprs_payload;

  debugln();
  debugf1("Current Data to be sent is : %s", charArray);
  debugln();

  // v5.65: Zero metadata variables before parsing to prevent stale data
  // from a previous successful send being used if this sscanf fails.
  temp_sampleNo = -1;
  temp_year = 0;
  temp_month = 0;
  temp_day = 0;
  temp_hr = 0;
  temp_min = 0;
  temp_sig = 0;
  temp_bat = 0.0;

#if SYSTEM == 0
  int res = sscanf(charArray, "%02d,%04d-%02d-%02d,%02d:%02d,%f,%f,%04d,%f",
                   &temp_sampleNo, &temp_year, &temp_month, &temp_day, &temp_hr,
                   &temp_min, &temp_instrf, &temp_crf, &temp_sig, &temp_bat);
  if (res < 10) {
    char dummyStn[20];
    res = sscanf(charArray, "%19[^;];%04d-%02d-%02d,%02d:%02d;%f;%f;%d;%f",
                 dummyStn, &temp_year, &temp_month, &temp_day, &temp_hr,
                 &temp_min, &temp_instrf, &temp_crf, &temp_sig, &temp_bat);
    if (res >= 9) {
      int rawSlot = temp_hr * 4 + temp_min / 15;
      temp_sampleNo = (rawSlot + 61) % 96;
    } else {
      debugln("[HTTP] ERROR: sscanf parse failed (TRG). Skipping record.");
      success_count = 2;
      return;
    }
  }
#endif
#if SYSTEM == 1
  // TWS: 12 components
  int res = sscanf(
      charArray, "%02d,%04d-%02d-%02d,%02d:%02d,%f,%f,%f,%03d,%04d,%f",
      &temp_sampleNo, &temp_year, &temp_month, &temp_day, &temp_hr, &temp_min,
      &temp_temp, &temp_hum, &temp_avg_ws, &temp_dir, &temp_sig, &temp_bat);
  if (res < 12) {
    // Try FTP Fallback Format (12 fields, semicolon separated)
    char dummyStn[20];
    res = sscanf(charArray, "%19[^;];%04d-%02d-%02d,%02d:%02d;%f;%f;%f;%d;%d;%f",
                 dummyStn, &temp_year, &temp_month, &temp_day, &temp_hr,
                 &temp_min, &temp_temp, &temp_hum, &temp_avg_ws, &temp_dir,
                 &temp_sig, &temp_bat);
    if (res >= 11) {
      int rawSlot = temp_hr * 4 + temp_min / 15;
      temp_sampleNo = (rawSlot + 61) % 96;
    } else {
      debugln("[HTTP] ERROR: sscanf parse failed (TWS). Skipping record.");
      success_count = 2;
      return;
    }
  }
#endif
#if SYSTEM == 2
  // TWS-RF: 13 components
  int res = sscanf(charArray,
                   "%02d,%04d-%02d-%02d,%02d:%02d,%f,%f,%f,%f,%03d,%04d,%f",
                   &temp_sampleNo, &temp_year, &temp_month, &temp_day, &temp_hr,
                   &temp_min, &temp_crf, &temp_temp, &temp_hum, &temp_avg_ws,
                   &temp_dir, &temp_sig, &temp_bat);
  if (res < 13) {
    // Try FTP Fallback Format (13 fields, semicolon separated)
    char dummyStn[20];
    res =
        sscanf(charArray, "%19[^;];%04d-%02d-%02d,%02d:%02d;%f;%f;%f;%f;%d;%d;%f",
               dummyStn, &temp_year, &temp_month, &temp_day, &temp_hr,
               &temp_min, &temp_crf, &temp_temp, &temp_hum, &temp_avg_ws,
               &temp_dir, &temp_sig, &temp_bat);
    if (res >= 12) {
      int rawSlot = temp_hr * 4 + temp_min / 15;
      temp_sampleNo = (rawSlot + 61) % 96;
    } else {
      debugln("[HTTP] ERROR: sscanf parse failed (TWS-RF). Skipping record.");
      success_count = 2;
      return;
    }
  }
#endif
#if SYSTEM == 3
  // TWSRP (Rain + Temp + Hum + Wind + Dir + Press): 14 components
  int res = sscanf(charArray,
                   "%02d,%04d-%02d-%02d,%02d:%02d,%f,%f,%f,%f,%03d,%f,%04d,%f",
                   &temp_sampleNo, &temp_year, &temp_month, &temp_day, &temp_hr,
                   &temp_min, &temp_crf, &temp_temp, &temp_hum, &temp_avg_ws,
                   &temp_dir, &temp_press, &temp_sig, &temp_bat);
  if (res < 14) {
    // Try FTP Fallback Format (14 fields, semicolon separated)
    char dummyStn[20];
    res = sscanf(charArray,
                 "%19[^;];%04d-%02d-%02d,%02d:%02d;%f;%f;%f;%f;%d;%f;%d;%f",
                 dummyStn, &temp_year, &temp_month, &temp_day, &temp_hr,
                 &temp_min, &temp_crf, &temp_temp, &temp_hum, &temp_avg_ws,
                 &temp_dir, &temp_press, &temp_sig, &temp_bat);
    if (res >= 13) {
      int rawSlot = temp_hr * 4 + temp_min / 15;
      temp_sampleNo = (rawSlot + 61) % 96;
    } else {
      debugln("[HTTP] ERROR: sscanf parse failed (TWSRP). Skipping record.");
      success_count = 2;
      return;
    }
  }
#endif

  // v7.02: the current record must be THIS slot's. When the slot's write was aborted (SPIFFS full,
  // file lock timeout) the day file's last line is the previous slot's record, and it was sent
  // stamped with this slot's time below (old values reported as new). 2 = nothing to send now.
  if (data_mode == eCurrentData && temp_sampleNo != sampleNo) {
    debugf("[HTTP] Last record in the day file is slot %d, not this slot (%d): not sent as current.\n",
           temp_sampleNo, sampleNo);
    success_count = 2;
    return;
  }

  // v5.77: Timestamp-Redundancy Fix
  // If we are sending the 'Current' met-day record, force the timestamp
  // to be exactly what the scheduler intended (record_hr/min) rather than
  // what sscanf parsed from the file. This prevents duplicate entries in the
  // backlog if the file contains a legacy record from the previous slot.
  if (data_mode == eCurrentData) {
    temp_hr = record_hr;
    temp_min = record_min;
  }

#if (SYSTEM == 0)
  snprintf(sample_bat, sizeof(sample_bat), "%04.1f", float(temp_bat));
#endif
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  // v5.52 LOOP-3 FIX: Guard against empty station name before building FTP
  // filename
  if (strlen(ftp_station) == 0) {
    debugln("[FTP] Skip: ftp_station (Station ID) not configured.");
    success_count = 0; // v7.04: kept for the backlog, not dropped
    return;
  }
  sample_WD[3] = 0; // AG1
  snprintf(sample_temp, sizeof(sample_temp), "%05.1f", float(temp_temp));
  snprintf(sample_hum, sizeof(sample_hum), "%05.1f", float(temp_hum));
  snprintf(sample_avgWS, sizeof(sample_avgWS), "%04.1f", float(temp_avg_ws));
  snprintf(ftpsample_avgWS, sizeof(ftpsample_avgWS), "%04.1f",
           float(temp_avg_ws)); // v1.10 from %04.1f
  snprintf(sample_WD, sizeof(sample_WD), "%03d", temp_dir);
  snprintf(sample_bat, sizeof(sample_bat), "%05.2f", float(temp_bat));
#endif
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
  snprintf(sample_cum_rf, sizeof(sample_cum_rf), "%06.2f", float(temp_crf));
  snprintf(sample_inst_rf, sizeof(sample_inst_rf), "%06.2f",
           float(temp_instrf));
  snprintf(ftpsample_cum_rf, sizeof(ftpsample_cum_rf), "%05.2f",
           float(temp_crf));
#endif

  // P0-B fix v5.65: Only apply live signal to CURRENT data.
  // For eUnsentData (backlog), temp_sig was already set by sscanf() from the
  // SPIFFS record and reflects the actual signal at the time of recording.
  // Overwriting with the current signal_lvl would corrupt historical signal
  // values in every backlog record sent to the server database.
  // v7.04 (user: a record sent twice must carry the same values): the current record is sent with the
  // signal stored in it as well (taken from the live signal when the record was made, scheduler
  // [FTP-04]). It used to be swapped for the signal at send time, so when a send that the server had
  // stored was sent again from the backlog (its answer lost), the two copies differed.

  // v5.50: BOGUS DATA GUARD — After DELETE DATA all SPIFFS files are wiped.
  // On the next boot, signature.txt is recreated as "0000-00-00,00:00"
  // which causes temp_year=0 after sscanf. Block this slot entirely and
  // show a clear LCD message so the user knows the unit is in fresh-start mode.
  if (temp_year == 0 && data_mode == eUnsentData) {
    // v7.02: a backlog line with no date can never be sent: skip it (0 stopped the backlog at
    // this line in every slot)
    debugln("[HTTP] Backlog record without a date: skipped.");
    success_count = 2;
    return;
  }
  if (temp_year == 0) {
    debugln(
        "[HTTP] ⚠ Bogus date detected (year=0). Skipping HTTP — fresh "
        "start or DELETE DATA reboot. Waiting for first valid 15-min slot.");
    snprintf(ui_data[FLD_SEND_STATUS].bottomRow,
             sizeof(ui_data[FLD_SEND_STATUS].bottomRow), "YES ?           ");
    snprintf(ui_data[FLD_LAST_LOGGED].bottomRow,
             sizeof(ui_data[FLD_LAST_LOGGED].bottomRow), "NO DATA YET");
    portENTER_CRITICAL(&syncMux);
    sync_mode = eHttpStop;
    portEXIT_CRITICAL(&syncMux);
    success_count = 0;
    return;
  }

  if (data_mode == eClosingData) {
    temp_hr = 8;
    temp_min = 30;
  }

  // Create trimmed station name for URL
  char rawStn[16];
  strncpy(rawStn, station_name, 15);
  rawStn[15] = '\0';

  // Trim leading
  char *st = rawStn;
  while (*st == ' ')
    st++;

  char cleanStn[16];
  strncpy(cleanStn, st, 15);
  cleanStn[15] = '\0';

  // Trim trailing
  int tLen = strlen(cleanStn);
  while (tLen > 0 && cleanStn[tLen - 1] == ' ') {
    cleanStn[tLen - 1] = '\0';
    tLen--;
  }

  // v5.75 Hardened: KSNDMC Padding Rule - Pad 4-digit numeric IDs to 6-digits
  // (e.g. 1921 -> 001921) Required for TRG, TWS and TWS-RF legacy servers on
  // KSNDMC to match database primary keys.
  if (strlen(cleanStn) == 4 && isDigitStr(cleanStn)) {
    char padded[16];
    snprintf(padded, sizeof(padded), "00%s", cleanStn);
    strncpy(cleanStn, padded, sizeof(cleanStn) - 1);
    cleanStn[sizeof(cleanStn) - 1] = '\0';
  }

  // v6.56b: Bihar station IDs are 8 digits on the Bihar server, as the LPC unit sends them
  // (AIO_LPC v6.9.32, STATION_ID_DIGITS 8): stored 009983 goes out as 00009983.
  if (!strcmp(NETWORK, "DES-BIH") && cleanStn[0] && isDigitStr(cleanStn) && strlen(cleanStn) < 8) {
    char padded[16];
    snprintf(padded, sizeof(padded), "%08ld", atol(cleanStn));
    strncpy(cleanStn, padded, sizeof(cleanStn) - 1);
    cleanStn[sizeof(cleanStn) - 1] = '\0';
  }

  if (!strcmp(httpSet[http_no].Format,
              "json")) { // if json then this loop otherwise goto urlencoded one
// BIHAR TRG
#if SYSTEM == 0
    snprintf(http_data, sizeof(http_data),
             "{\"StnNo\":\"%s\",\"DeviceTime\":\"%04d-%02d-%02d "
             "%02d:%02d:00\",\"RainDP\":\"%05.1f\",\"RainCuml\":\"%05.1f\","
             "\"BatVolt\":\"%s\",\"SigStr\":\"%04d\",\"ApiKey\":\"%s\"}",
             cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
             temp_instrf, temp_crf, sample_bat, temp_sig, httpSet[http_no].Key);
#endif
#if SYSTEM == 1
    // TWS JSON Format
    snprintf(http_data, sizeof(http_data),
             "{\"StnNo\":\"%s\",\"DeviceTime\":\"%04d-%02d-%02d "
             "%02d:%02d:00\",\"Temp\":\"%s\",\"Humid\":\"%s\",\"WS\":\"%s\","
             "\"WD\":\"%s\",\"BatVolt\":\"%s\",\"SigStr\":\"%04d\",\"ApiKey\":"
             "\"%s\"}",
             cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
             sample_temp, sample_hum, sample_avgWS, sample_WD, sample_bat,
             temp_sig, httpSet[http_no].Key);
#endif
#if SYSTEM == 2
    // TWS-RF JSON Format
    snprintf(http_data, sizeof(http_data),
             "{\"StnNo\":\"%s\",\"DeviceTime\":\"%04d-%02d-%02d "
             "%02d:%02d:00\",\"RainCuml\":\"%05.1f\",\"Temp\":\"%s\",\"Humid\":"
             "\"%s\","
             "\"WS\":\"%s\",\"WD\":\"%s\",\"BatVolt\":\"%s\",\"SigStr\":\"%"
             "04d\",\"ApiKey\":\"%s\"}",
             cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
             temp_crf, sample_temp, sample_hum, sample_avgWS, sample_WD,
             sample_bat, temp_sig, httpSet[http_no].Key);
#endif

  } else {
    // KSNDMC TRG
    if (!strcmp(NETWORK, "KSNDMC")) {
#if (SYSTEM == 0)
      snprintf(http_data, sizeof(http_data),
               "stn_id=%s&rec_time=%04d-%02d-%02d,%02d:%02d&rainfall=%05.2f&"
               "signal=%04d&key=%s&bat_volt=%s&bat_volt1=%s",
               cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
               temp_crf, temp_sig, httpSet[http_no].Key, sample_bat,
               sample_bat);
#endif
    } else if (!strcmp(NETWORK, "SPATIKA")) {
      debugln();
      debugf("Key is %s\n", httpSet[http_no].Key);
#if (SYSTEM == 0)
      snprintf(http_data, sizeof(http_data),
               "stn_id=%s&rec_time=%04d-%02d-%02d,%02d:%02d&rainfall=%05.2f&"
               "signal=%04d&bat_volt=%s&key=%s",
               cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
               temp_crf, temp_sig, sample_bat, httpSet[http_no].Key);
      debugln();
      debugln("SPATIKA TRG data ..");
#endif
    }
  } // Ensure this cleanly closes the TRG checks

// TWS
#if SYSTEM == 1
  if (strcmp(httpSet[http_no].Format, "json")) { // Only if NOT json
    snprintf(http_data, sizeof(http_data),
             "stn_no=%s&rec_time=%04d-%02d-%02d,%02d:%02d&temp=%s&humid=%s&w_"
             "speed=%s&w_dir=%s&signal=%d&bat_volt=%s&key=%s",
             cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
             sample_temp, sample_hum, sample_avgWS, sample_WD, temp_sig,
             sample_bat, httpSet[http_no].Key);
  }
#endif

// TWS-RF (ADDON / SPATIKA)
#if SYSTEM == 2
  if (strcmp(httpSet[http_no].Format, "json")) { // Only if NOT json
    // v7.53: DMC Legacy requires stn_no and %05.1f. Spatika General requires
    // stn_id.
    if (strstr(UNIT, "SPATIKA")) {
      snprintf(
          http_data, sizeof(http_data),
          "stn_id=%s&rec_time=%04d-%02d-%02d,%02d:%02d&key=%s&rainfall=%05."
          "2f&temp=%s&humid=%s&w_speed=%s&w_dir=%s&signal=%04d&"
          "bat_volt=%s&bat_volt2=%s",
          cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
          httpSet[http_no].Key, temp_crf, sample_temp, sample_hum, sample_avgWS,
          sample_WD, temp_sig, sample_bat, sample_bat);
    } else {
      snprintf(
          http_data, sizeof(http_data),
          "stn_no=%s&rec_time=%04d-%02d-%02d,%02d:%02d&rainfall=%05."
          "1f&temp=%s&humid=%s&w_speed=%s&w_dir=%s&signal=%d&"
          "bat_volt=%s&key=%s",
          cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min,
          temp_crf, sample_temp, sample_hum, sample_avgWS, sample_WD, temp_sig,
          sample_bat, httpSet[http_no].Key);
    }
  }
#endif

// TWSRP (SPATIKA)
#if SYSTEM == 3
  if (strcmp(httpSet[http_no].Format, "json")) { // Only if NOT json
    float safe_press = temp_press;
    if (safe_press < 700.0f || safe_press > 1150.0f) {
      if (pressure >= 700.0f && pressure <= 1150.0f) {
        safe_press = pressure;
      } else {
        safe_press =
            911.0f; // Default standard altitude pressure fallback (~911 hPa)
      }
      debugf1("[HTTP] [WARN] Sanitized glitched pressure %.2f -> %.2f hPa for "
              "payload\n",
              temp_press, safe_press);
    }
    snprintf(
        http_data, sizeof(http_data),
        "stn_id=%s&rec_time=%04d-%02d-%02d,%02d:%02d&rainfall=%05.2f&temp=%s&"
        "humid=%s&w_speed=%s&w_dir=%s&atm_pressure=%.2f&signal=%04d&"
        "bat_volt=%s&key=%s",
        cleanStn, temp_year, temp_month, temp_day, temp_hr, temp_min, temp_crf,
        sample_temp, sample_hum, sample_avgWS, sample_WD, safe_press, temp_sig,
        sample_bat, httpSet[http_no].Key);
  }
#endif

  debug("http_data format is ");
  debugln(http_data);
  debugln();

  // v5.83 Elite Polish: Only audit DNS if the endpoint is a domain name
  bool is_domain = false;
  const char *srvStr = httpSet[http_no].serverName;
  for (int d = 0; srvStr[d] != '\0'; d++) {
    if (isalpha(srvStr[d])) {
      is_domain = true;
      break;
    }
  }

  // Direct Layer-4 TCP Socket Engine connects directly to destination IP / domain
  success_count = 0;
  if (srv1_trial_slot && data_mode == eCurrentData && !secondary_send_active) server1_first_try(); // v7.06
  if (success_count == 0) success_count = send_at_cmd_data(http_data, false);
  // v7.07: nothing delivered for an hour: one quick try a slot, the full effort once an hour (the slot
  // after the hourly modem reset). The record is queued either way and goes out with the backlog.
  const bool outage_light = success_count == 0 && data_mode == eCurrentData &&   // 0: no answer (3/4 = answered)
                            !OUTAGE_FULL_EFFORT(diag_consecutive_http_fails);
  if (outage_light) debugf("[HTTP] %d slots without delivery: one try this slot, the full effort hourly.\n",
                           diag_consecutive_http_fails);
  if (success_count == 0 && !outage_light) {
    debugln("[HTTP] 1st Attempt (Fast) failed. Retrying in 2s (Fast Attempt 2)...");
    vTaskDelay(2000 / portTICK_PERIOD_MS);
    success_count = send_at_cmd_data(http_data, false);
    if (success_count == 0) {
      debugln("[HTTP] 2nd Attempt (Fast) also failed. Falling back to Robust method...");
      vTaskDelay(2000 / portTICK_PERIOD_MS);
      success_count = send_at_cmd_data(http_data, true);
    }
  }
  // v6.76: One retry added above for current data.
  // Fails after retry will trigger FTP backlog storage.

  // v6.56 H-2: 3 = the server answered and rejected this record. No radio-reset
  // retries (the answer won't change). Backlog: returned as 3 and skipped by the
  // backlog loop. Current record: stored to the backlog below for one more try
  // after the clock correction made on the rejection.
  // v7.04: 4 = the server answered but did not accept it (an HTTP error, a reply it does not
  // know): the network works, so no radio reset either (each reset used to post the record again).
  // Current record: to the backlog below. Backlog: a strike (send_http_data).
  bool server_rejected = (success_count == 3 || success_count == 4);
  if (server_rejected && data_mode != eUnsentData) {
    success_count = 0;
  }

  if (success_count == 1) {
    health_note_delivered(temp_year, temp_month, temp_day, temp_hr, temp_min, data_mode == eUnsentData); // v6.57
    heal_slot_delivered = true;      // v6.56 M-1: something reached the server this slot
    diag_consecutive_http_fails = 0; // v5.49 Build 5: Reset fail streaks
    diag_consecutive_reg_fails = 0;
    last_http_ok = true;          // v5.84: Success recorded
    last_http_ok_slot = sampleNo; // v5.72: Store successful slot for bearer age
                                  // check (fixed from temp_sampleNo)

    // v7.70+: PR counter resets on ANY successful HTTP/FTP (Current or Backlog)
    diag_http_present_fails = 0;
    snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
             sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:%d",
             diag_http_present_fails, diag_http_cum_fails,
             get_total_backlogs(false));

    bool isToday = true;
    if (temp_sampleNo >= 0 && temp_sampleNo < 96 && temp_year > 2024) {
      int cur_dd = current_day, cur_mm = current_month, cur_yy = current_year;
      int curr_h = (current_hour < 24) ? current_hour : 0;
      int curr_m = (current_min < 60) ? current_min : 0;
      int curr_sNum = (curr_h * 4 + curr_m / 15 + 61) % 96;
      if (curr_sNum <= 60) {
        next_date(&cur_dd, &cur_mm, &cur_yy);
      }

      int rec_dd = temp_day, rec_mm = temp_month, rec_yy = temp_year;
      if (temp_sampleNo <= 60) {
        next_date(&rec_dd, &rec_mm, &rec_yy);
      }

      isToday = (cur_yy == rec_yy && cur_mm == rec_mm && cur_dd == rec_dd);
    } else {
      isToday = (data_mode == eCurrentData);
    }

    if (data_mode == eCurrentData) {
      diag_first_http_count++;
      if (isToday) {
        diag_http_success_count++;
      } else {
        diag_http_success_count_prev++;
      }
    } else if (data_mode == eUnsentData) {
      if (isToday) {
        diag_http_retry_count++;
      } else {
        diag_http_retry_count_prev++;
      }
    }

    if (temp_sampleNo >= 0 && temp_sampleNo < 96) {
      if (isToday) {
        diag_sent_mask_cur[temp_sampleNo / 32] |= (1UL << (temp_sampleNo % 32));
      } else {
        diag_sent_mask_prev[temp_sampleNo / 32] |= (1UL << (temp_sampleNo % 32));
      }
    }
  }
  vTaskDelay(200 / portTICK_PERIOD_MS);

  unsent_counter = 0; // Initialize each time ...

  //      if(success_count == 0) { // Failure to send the current data in 1st
  //      attempt
  //            for(unsent_counter=1; unsent_counter <=5 && http_code!=200;
  //            unsent_counter++)  {
  //              esp_task_wdt_reset();
  //                debug("Retrying ");debug(unsent_counter);debugln(" times");
  //                success_count = send_at_cmd_data(http_data,charArray);
  //                vTaskDelay(200 / portTICK_PERIOD_MS);
  //
  //                if(success_count == 1){
  //                  debug("Success in sending current data .. Attempt :
  //                  ");debugln(unsent_counter);
  //
  //
  //                  break;
  //                }
  //             }
  //       }

  if (success_count == 0) { // First attempt failed
   if (!server_rejected && !outage_light) { // v6.56 H-2: no radio-reset retry for a server rejection
    // v5.54: SIMPLIFIED RETRY STRATEGY
    // ─────────────────────────────────────────────────────────────────────
    // Errors 706/713/714 are TCP/server-path failures, NOT bearer failures.
    // Bearer resets, CGACT resets, and CREG polling don't fix a server that
    // won't respond — they just waste 1-3 minutes of battery per cycle.
    //
    // New strategy: ONE clean HTTP stack re-init, ONE retry.
    // If that fails [INFO] store to backlog immediately and sleep.
    // The 15-min wake cycle + backlog is the recovery mechanism.
    // ─────────────────────────────────────────────────────────────────────

    if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      debugln(
          "[HTTP] Attempt 1 failed. Re-initialising stack for single retry...");
      xSemaphoreGive(serialMutex);
    }
    esp_task_wdt_reset();

    // v5.58: Hard-Kill 706/714 TCP Zombie Guard (Airtel Fix)
    bool tcp_zombie = (strcmp(diag_http_fail_reason, "706") == 0 ||
                       strcmp(diag_http_fail_reason, "713") == 0 ||
                       strcmp(diag_http_fail_reason, "714") == 0 ||
                       strcmp(diag_http_fail_reason, "TIMEOUT") == 0 ||
                       strcmp(diag_http_fail_reason, "HTTPDATA_ERR") == 0);

    SerialSIT.println("AT+HTTPTERM");
    waitForResponse("OK", 3000);

    if (tcp_zombie) {
      if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        debugln("[HTTP] TCP Zombie (706/714) detected. Executing Hard Bearer "
                "Nuke...");
        xSemaphoreGive(serialMutex);
      }

      // v5.85.1: Invalidate false freshness - Bearer is dead
      last_http_ok = false;
      last_http_ok_slot = -1;

      dns_fallback_active =
          false; // v5.72: Clear fallback cache to force fresh DNS next slot

      // Mandatory Nuke Protocol for SIMCom A7672S: AT+CFUN=0/1 forces RF stack reset and clears zombie IP
      debugln("[HTTP] Executing Radio Refresh (AT+CFUN=0/1) to force fresh IP...");
      SerialSIT.println("AT+CFUN=0");
      waitForResponse("OK", 3000);
      vTaskDelay(1000 / portTICK_PERIOD_MS);
      SerialSIT.println("AT+CFUN=1");
      waitForResponse("OK", 3000);

      vTaskDelay(3000 /
                 portTICK_PERIOD_MS); // Crucial carrier breather for cell re-registration
    } else {
      vTaskDelay(500 / portTICK_PERIOD_MS);
    }

    flushSerialSIT();

    // After a Hard Nuke (CIPSHUT), we MUST use the full recovery routine
    // to ensure the APN is properly re-attached and a valid IP is acquired.
    if (!verify_bearer_or_recover()) {
      if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        debugln("[RECOVERY] Bearer failed to recover. Skipping retry.");
        xSemaphoreGive(serialMutex);
      }
      goto fail_handling;
    } else {
      // ──────────────────────────────────────────────────────────────────
      // FIX FOR AIRTEL 706 TCP ZOMBIE ERROR
      // Do NOT execute AT+CIPSHUT here! verify_bearer_or_recover() just
      // established a pristine, clean IP mapping. CIPSHUT would destroy it.
      // ──────────────────────────────────────────────────────────────────

      // Rule 1: Silence URCs before HTTP setup (was missing in the retry block)
      SerialSIT.println("AT+CGEREP=0");
      waitForResponse("OK", 1000);

      // v6.56 M-3: one helper sets up HTTPINIT + URL + CONTENT (the URL used to be
      // sent as bare text). Method 1 (TCP) doesn't need it; Method 2 does.
      if (http_stack_prepare()) {

        if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
          debugln("[HTTP] Retry attempt...");
          xSemaphoreGive(serialMutex);
        }
        // rate on weak/noisy networks, as this is already a retry cycle.
        success_count = send_at_cmd_data(http_data, true);
        // v6.56 H-2 / v7.04: answered, not accepted. Current record: stored to the backlog below.
        // Backlog record: 3/4 kept, so the backlog loop sets it aside or counts a strike.
        if ((success_count == 3 || success_count == 4) && data_mode != eUnsentData) success_count = 0;

        // v5.63: Tower Cooldown. Airtel towers need ~3s to clear previous
        // socket before accepting a new rapid-fire request in a backlog loop.
        vTaskDelay(3000 / portTICK_PERIOD_MS);

        if (success_count == 1) {
          health_note_delivered(temp_year, temp_month, temp_day, temp_hr, temp_min, data_mode == eUnsentData); // v6.57
          heal_slot_delivered = true; // v6.56 M-1
          diag_consecutive_reg_fails = 0;
          diag_consecutive_http_fails = 0;
          last_http_ok = true;          // v5.84: Success on retry
          last_http_ok_slot = sampleNo; // v5.72: Keep bearer age fresh (fixed
                                        // from temp_sampleNo)

          // v7.70+: Reset present fails on successful backlog retry too
          diag_http_present_fails = 0;
          snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
                   sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:%d",
                   diag_http_present_fails, diag_http_cum_fails,
                   get_total_backlogs(false));

          if (data_mode == eCurrentData) {
            // Success tracking centralized in send_at_cmd_data loop below
            diag_first_http_count++; // v7.86
          } else if (data_mode == eUnsentData) {
            diag_http_retry_count++; // v7.86
          }
          if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            debugln("[HTTP] Retry succeeded.");
            xSemaphoreGive(serialMutex);
          }
        }
      } else {
        if (xSemaphoreTake(serialMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
          debugln("[HTTP] HTTPINIT failed on retry. Skipping to backlog.");
          xSemaphoreGive(serialMutex);
        }
      }
    } // End of verify_bearer_or_recover else block
   } // v6.56 H-2: end of if (!server_rejected)

  fail_handling:
    if (success_count == 0) { // Complete failure
      last_http_ok =
          false; // v5.84: Failure recorded - force full check next slot

      // v5.72: Force DNS re-resolution if the failure was a TCP zombie code
      if (strstr(diag_http_fail_reason, "706") != nullptr ||
          strstr(diag_http_fail_reason, "713") != nullptr ||
          strstr(diag_http_fail_reason, "714") != nullptr) {
        dns_fallback_active = false;
        debugln("[DNS] Cleared fallback cache due to TCP zombie failure code.");
      }

      diag_consecutive_http_fails++;
      diag_daily_http_fails++;
      if (data_mode == eCurrentData) {
        // v7.70: Monthly cum reset logic (Robust: any day of new month triggers
        // it)
        if (current_month > 0 && diag_cum_fail_reset_month != current_month) {
          diag_http_cum_fails = 0;
          diag_cum_fail_reset_month = current_month;
          debugln(
              "[HTTP] Monthly cum fail counter reset (New Month detected).");
        }
        diag_http_present_fails++;
        diag_http_cum_fails++;
        health_note_failed(diag_http_fail_reason); // v6.57: the day's report
        snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
                 sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:%d",
                 diag_http_present_fails, diag_http_cum_fails,
                 get_total_backlogs(false));
      }
      debugf1("[RECOVERY] Consec HTTP Fails: %d", diag_consecutive_http_fails);
      debugf1(" | Present: %d", diag_http_present_fails);
      debugf1(" | CumMth: %d\n", diag_http_cum_fails);

      if (data_mode == eCurrentData && !secondary_send_active) { // v7.04: not for server 2 (dual mode)
        // v6.56 H-7: the record queued here is built only from this send's own
        // snapshot (temp_*/sample_*, parsed from the slot's stored line). It used to be
        // the scheduler's globals (append_text for TWS/TWS-RF, inst_rf/cum_rf for TRG),
        // which the next slot or a gap-fill may have rewritten by the time the retries
        // give up: the wrong record went to the backlog and the real one was lost.
        // Room to spare so a long field can never cut off the "\r\n".
        char current_record[record_length + 32];
        debugln("CURRENT DATA : Retries exceeded limit... Storing to backlog.");

        debugln();
#if SYSTEM == 0 // RF
        snprintf(current_record, sizeof(current_record),
                 "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n",
                 temp_sampleNo, temp_year, temp_month, temp_day, temp_hr,
                 temp_min, sample_inst_rf, sample_cum_rf, temp_sig, temp_bat);
#endif
#if SYSTEM == 1 // TWS
        snprintf(current_record, sizeof(current_record),
                 "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                 temp_sampleNo, temp_year, temp_month, temp_day, temp_hr,
                 temp_min, sample_temp, sample_hum, sample_avgWS, sample_WD,
                 temp_sig, temp_bat);
        char stnId[16];
        if (strlen(ftp_station) == 4 && isDigitStr(ftp_station)) {
          snprintf(stnId, sizeof(stnId), "00%s", ftp_station);
        } else {
          strcpy(stnId, ftp_station);
        }

        snprintf(ftpappend_text, sizeof(ftpappend_text),
                 "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                 stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                 sample_temp, sample_hum, sample_avgWS, sample_WD, temp_sig,
                 temp_bat);
        debug("ftpappend_text is : ");
        debugln(ftpappend_text);
#endif
#if SYSTEM == 2 // TWS-RF
        snprintf(current_record, sizeof(current_record),
                 "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05.2f\r\n",
                 temp_sampleNo, temp_year, temp_month, temp_day, temp_hr,
                 temp_min, sample_cum_rf, sample_temp, sample_hum, sample_avgWS,
                 sample_WD, temp_sig, temp_bat);
        char stnId[16];
        if (strlen(ftp_station) == 4 && isDigitStr(ftp_station)) {
          snprintf(stnId, sizeof(stnId), "00%s", ftp_station);
        } else {
          strcpy(stnId, ftp_station);
        }

        snprintf(ftpappend_text, sizeof(ftpappend_text),
                 "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n",
                 stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                 ftpsample_cum_rf, sample_temp, sample_hum, sample_avgWS,
                 sample_WD, temp_sig, temp_bat);
        debug("ftpappend_text is : ");
        debugln(ftpappend_text);
#endif
#if SYSTEM == 3 // TWSRP
        float log_press = (temp_press >= 700.0f && temp_press <= 1150.0f)
                              ? temp_press
                              : 911.0f;
        snprintf(current_record, sizeof(current_record),
                 "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05."
                 "2f\r\n",
                 temp_sampleNo, temp_year, temp_month, temp_day, temp_hr,
                 temp_min, sample_cum_rf, sample_temp, sample_hum, sample_avgWS,
                 sample_WD, log_press, temp_sig, temp_bat);
        char stnId[16];
        if (strlen(ftp_station) == 4 && isDigitStr(ftp_station)) {
          snprintf(stnId, sizeof(stnId), "00%s", ftp_station);
        } else {
          strcpy(stnId, ftp_station);
        }
        snprintf(
            ftpappend_text, sizeof(ftpappend_text),
            "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
            stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
            ftpsample_cum_rf, sample_temp, sample_hum, sample_avgWS, sample_WD,
            log_press, temp_sig, temp_bat);
        debug("ftpappend_text is : ");
        debugln(ftpappend_text);
#endif

        // v7.04 (user: a record sent twice must carry the same values): the backlog copy is the stored
        // line this send read from the day file (gprs_payload, checked above to be this slot's), as it
        // is, not one rebuilt from the parsed numbers, so a resend is the same record character for
        // character. The rebuilt one stays only if that line is not usable.
        {
          char stored[record_length + 32];
          if (strlen(gprs_payload) < sizeof(stored) - 3) {
            snprintf(stored, sizeof(stored), "%s", gprs_payload);
            trim_whitespace(stored);
            if (strlen(stored) >= 10 && atoi(stored) == temp_sampleNo) {
              snprintf(current_record, sizeof(current_record), "%s\r\n", stored);
            }
          }
        }

        vTaskDelay(100 / portTICK_PERIOD_MS);

        // SMART RECOVERY: If data fails for 4 consecutive slots (~1 hour),
        // trigger a Full Modem Reset. Use diag_consecutive_http_fails here
        // (NOT diag_consecutive_reg_fails — that counter is only for actual
        // registration failures and gates graceful_modem_shutdown).
        // v5.55 SELF-HEALING: If we are failing 4 times in a row, the bearer is
        // likely a zombie. Force a HARD MODEM RESET (GPIO 26 cycle) as per
        // Rule 19.
        // v6.56 M-1: every 4th failure in a row, and the count is kept (it was reset to
        // 0 here, so nothing that waits for a longer streak could ever see one).
        // v7.04: not when the server answered (3/4): the modem and the network work
        if (!server_rejected && diag_consecutive_http_fails > 0 && diag_consecutive_http_fails % 4 == 0) {
          debugln("[RECOVERY] 4 Consecutive HTTP Fail Slots (Zombie Bearer). "
                  "Hard Resetting Modem...");
          SerialSIT.println("AT+HTTPTERM");
          waitForResponse("OK", 2000);
          digitalWrite(26, LOW);                 // Pull GPRS Power LOW
          vTaskDelay(2500 / portTICK_PERIOD_MS); // ≥2s guaranteed off
          digitalWrite(26, HIGH);                // Pull GPRS Power HIGH
          vTaskDelay(8000 / portTICK_PERIOD_MS); // allow boot + SIM init
          recoverI2CBus(); // v5.82 Platinum: Mitigate spike on HTTP recovery
          modem_reset_this_slot = true;   // v7.07: SMS, office and update steps wait for the next slot
        }

        // v6.31 Fix: Dynamic buffer sizing tied to record_length + 32 padding
        char finalBuffer[record_length + 32];
        memset(finalBuffer, 0, sizeof(finalBuffer));

        // SYSTEM 0 BACKLOG APPEND handled above in unified TWS pattern v7.70
        // v7.04: marked queued only when the whole record was written (it used to be marked even
        // when the lock or the file open failed: the record was then never queued by anyone).
        // If it is not queued here, send_http_data queues it from the day file.
#if SYSTEM == 0
        if (last_unsent_sampleNo !=
            temp_sampleNo) { // v5.72 Dedup guard; v6.56 H-7: this record's own slot
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
            if (backlog_append_locked(current_record)) last_unsent_sampleNo = temp_sampleNo;
            xSemaphoreGive(fsMutex);
          } else {
            debugln("[HTTP] fsMutex busy: record not queued here.");
          }
        }
#endif

#if SYSTEM == 1
        strncpy(finalBuffer, ftpappend_text, sizeof(finalBuffer) - 1);
        finalBuffer[sizeof(finalBuffer) - 1] = '\0';
        if (last_unsent_sampleNo != temp_sampleNo) {
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
            // v6.56 H-7 (was append_text); v7.04: whole record checked (backlog_append_locked)
            if (backlog_append_locked(current_record)) last_unsent_sampleNo = temp_sampleNo;
            xSemaphoreGive(fsMutex);
          } else {
            debugln("[HTTP] fsMutex busy: record not queued here.");
          }
        } else {
          debugln("[HTTP] Record already in backlog. Skipping duplicate.");
        }
#endif

#if (SYSTEM == 2 || SYSTEM == 3)
        strncpy(finalBuffer, ftpappend_text, sizeof(finalBuffer) - 1);
        finalBuffer[sizeof(finalBuffer) - 1] = '\0';
        if (last_unsent_sampleNo != temp_sampleNo) {
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
            // v6.56 H-7 (was append_text); v7.04: whole record checked (backlog_append_locked)
            if (backlog_append_locked(current_record)) last_unsent_sampleNo = temp_sampleNo;
            xSemaphoreGive(fsMutex);
          } else {
            debugln("[HTTP] fsMutex busy: record not queued here.");
          }
        } else {
          debugln("[HTTP] Record already in backlog. Skipping duplicate.");
        }
#endif
      } // closes if(data_mode == eCurrentData)
    }   // closes if(success_count == 0 - second try)
  }     // closes if(success_count == 0 - first try)
  // v5.70: fsMutex is no longer held here.
  // GPRS task now follows granular lock pattern.
} // closes prepare_data_and_send()

// v6.56: true when the backlog should stop for this slot: too close to the next slot
// boundary (BACKLOG_STOP_BEFORE_SLOT_S), the per-slot maximum, or a weak battery (then
// the old 15-record limit).
static bool backlog_session_over(int sent_this_slot) {
  if (sent_this_slot >= BACKLOG_MAX_PER_SLOT) return true;
  // v7.03 (user): kept for all units, divider or not (a slower catch-up loses nothing), as in 7.02
  if (li_bat_val > 0.5f && li_bat_val < BACKLOG_FULL_DRAIN_MIN_V && sent_this_slot >= 15) return true;
  int mi, se;
  portENTER_CRITICAL(&rtcTimeMux);
  mi = current_min;
  se = current_sec;
  portEXIT_CRITICAL(&rtcTimeMux);
  const int to_boundary = (15 - (mi % 15)) * 60 - se;
  return to_boundary < BACKLOG_STOP_BEFORE_SLOT_S;
}

// v6.56 H-5: moves records left in /ftpunsent.txt (from an FTP build) to the end of
// /unsent.txt, where the HTTP backlog sends them (it reads both record formats). Caller
// holds fsMutex. The source used to be deleted even when the copy failed (flash full is
// the usual cause, and that is when the backlog is big): now only after a complete copy.
static void migrate_ftp_backlog_locked() {
  File fSource = SPIFFS.open("/ftpunsent.txt", FILE_READ);
  if (!fSource) return;
  const size_t need = fSource.size();
  const size_t free_bytes = SPIFFS.totalBytes() - SPIFFS.usedBytes();
  if (need + 8192 > free_bytes) {
    fSource.close();
    debugf("[Backlog] Migration put off: %u bytes to move, %u free\n", (unsigned)need, (unsigned)free_bytes);
    return;
  }
  File fDest = SPIFFS.open("/unsent.txt", FILE_APPEND);
  bool ok = (bool)fDest;
  if (ok) {
    uint8_t fb[256];
    int br;
    while ((br = fSource.read(fb, sizeof(fb))) > 0) {
      if (fDest.write(fb, br) != (size_t)br) {
        ok = false;
        break;
      }
      esp_task_wdt_reset();
    }
    fDest.close();
  }
  fSource.close();
  if (ok) {
    SPIFFS.remove("/ftpunsent.txt");
    debugln("[Backlog] /ftpunsent.txt moved to /unsent.txt");
  } else {
    debugln("[Backlog] Migration FAILED: /ftpunsent.txt kept");
  }
}

void send_http_data() {
  modem_reset_this_slot = false;   // v7.07
  data_mode = eCurrentData;   // v7.07: the Spatika hold below read the backlog's mode left from the slot before
  if (live_post_muted) {
    // VARSHA STOP: nothing sent or queued; the SIM is still read so VARSHA RESUME can come
    debugln("[GPRS] Sending stopped by SMS (VARSHA STOP): nothing sent. Reading SMS only.");
    success_count = 2; // v7.04: nothing to send (was the last send's value)
    portENTER_CRITICAL(&syncMux);
    sync_mode = eSMSStart;
    portEXIT_CRITICAL(&syncMux);
    send_sms();
    return;
  }
  if (xSemaphoreTake(modemMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    debugln("[GPRS] Error: Modem Mutex Timeout - deferring HTTP send");
    diag_modem_mutex_fails++;
    // v7.04: the record goes to the backlog ("deferred" used to mean: left in the day file only)
    success_count = 0;
    live_record_not_delivered("MODEM_BUSY");
    return;
  }
  set_sys_status("SENDING HTTP");

  // Lock target profile index to the unit's configured primary profile index
  if (primary_http_no >= 0 && primary_http_no < (int)(sizeof(httpSet) / sizeof(httpSet[0]))) {
    http_no = primary_http_no;
    server1_use(); // v7.06: set, or given up, since the last slot
  }
  srv1_trial_slot = srv1.state == SRV1_TRIAL && !(server_mode == 1 && secondaryServer.serverName[0]);
  srv1_tried = false;

  struct http_params primary_backup;
  bool is_server2_override = false;
  if (server_mode == 1 && secondaryServer.serverName[0] != '\0' && http_no >= 0) {
    primary_backup = httpSet[http_no];
    httpSet[http_no] = secondaryServer;
    is_server2_override = true;
    debugln("[GPRS] Server Mode 1: Routing transmission to Secondary Server 2...");
  }

  // Clear any stale TCP errors from previous runs to prevent false-positive
  // network nuke loops
  diag_http_fail_reason[0] = '\0';

  // v6.31: Spatika Server Slot Boundary Guard
  // The Spatika/RTDAS server strictly rejects any slot timestamp if submitted
  // less than 2 minutes (120s) after the slot boundary (e.g. at 08:30:15 IST
  // for slot 08:30:00, total_elapsed = 15s < 120s => body 'Rejected'). MUST
  // execute BEFORE any AT+HTTPINIT / modem AT setup to avoid session timeouts
  // during the hold!
  if (data_mode == eCurrentData) {
    int m_into, s_into;
    portENTER_CRITICAL(&rtcTimeMux);
    m_into = current_min % 15;
    s_into = current_sec;
    portEXIT_CRITICAL(&rtcTimeMux);

    int total_elapsed = (m_into * 60) + s_into;
    if (total_elapsed < 62) {
      int wait_sec = 62 - total_elapsed;
      debugf("[SPATIKA-GUARD] Current time %02d:%02d is %ds past slot boundary "
             "(< 62s). Holding %ds to reach T+1m02s...\n",
             current_min, current_sec, total_elapsed, wait_sec);
      for (int w = 0; w < wait_sec; w++) {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        esp_task_wdt_reset();
      }
    }
  }

  const char *charArray;
  /*
   * PREPARE HTTP PARAMS
   */

  const char *domain = httpSet[http_no].serverName;
  // char target_ip[64] = {0}; // Removed, target_ip is now handled by
  // httpPostRequest directly

  bool is_ip_format = true;
  for (int i = 0; domain[i] != '\0'; i++) {
    if (isalpha(domain[i])) {
      is_ip_format = false;
      break;
    }
  }

  // v5.55: PREPARE URL (Zero-Gap Prep)
  char fallbackUrl[150] = {0};
  if (strcmp(httpSet[http_no].Port, "80") == 0) {
    snprintf(fallbackUrl, sizeof(fallbackUrl),
             "http://%s%s", httpSet[http_no].IP,
             httpSet[http_no].Link);
    snprintf(httpPostRequest, sizeof(httpPostRequest),
             "http://%s%s", domain,
             httpSet[http_no].Link);
  } else {
    snprintf(fallbackUrl, sizeof(fallbackUrl),
             "http://%s:%s%s", httpSet[http_no].IP,
             httpSet[http_no].Port, httpSet[http_no].Link);
    snprintf(httpPostRequest, sizeof(httpPostRequest),
             "http://%s:%s%s", domain,
             httpSet[http_no].Port, httpSet[http_no].Link);
  }

  debugf("[GPRS] Target Endpoint: %s\n", httpPostRequest);

  // Ensure PDP context is active AND verify assigned IP is valid (catches Airtel zombie bearer)
  int check_cid = (active_cid > 0) ? active_cid : 1;
  bool bearer_valid = false;

  SerialSIT.println("AT+CGACT?");
  if (waitForResponse("OK", 3000)) {
    char target[20];
    snprintf(target, sizeof(target), "+CGACT: %d,1", check_cid);
    if (strstr(modem_response_buf, target) != NULL) {
      // Context active in command layer. Now verify actual assigned IP
      char paddr_cmd[32];
      snprintf(paddr_cmd, sizeof(paddr_cmd), "AT+CGPADDR=%d", check_cid);
      SerialSIT.println(paddr_cmd);
      if (waitForResponse("OK", 3000)) {
        if (strstr(modem_response_buf, "0.0.0.0") == NULL &&
            strstr(modem_response_buf, "+CGPADDR:") != NULL) {
          bearer_valid = true;
          debugf("[GPRS] Bearer verified active & IP valid for CID %d\n",
                 check_cid);
        } else {
          debugf("[GPRS] WARNING: Zombie bearer detected for CID %d (IP 0.0.0.0 "
                 "or missing). Reactivating...\n",
                 check_cid);
        }
      }
    } else {
      debugf("[GPRS] PDP context inactive for CID %d. Reactivating...\n",
             check_cid);
    }
  }

  if (!bearer_valid) {
    debugf("[GPRS] PDP context inactive or IP invalid for CID %d. Triggering bearer recovery...\n", check_cid);
    if (!verify_bearer_or_recover()) {
      debugln("[GPRS] FATAL: Full bearer recovery failed. Aborting HTTP send.");
      if (is_server2_override && http_no >= 0) httpSet[http_no] = primary_backup;
      xSemaphoreGive(modemMutex);
      // v7.04: the slot's record goes to the backlog (it used to stay in the day file only: never
      // sent), and the SIM is read as in every slot (SMS needs no data connection)
      success_count = 0;
      live_record_not_delivered("NO_BEARER");
      portENTER_CRITICAL(&syncMux);
      sync_mode = eSMSStart;
      portEXIT_CRITICAL(&syncMux);
      send_sms();
      return;
    }
  }

  // PDP context checked via AT+CGACT and AT+CGPADDR above

  // v5.55: SMART DNS FALLBACK (Fast-Track)
  bool forceDnsRetry =
      (diag_http_success_count % 10 == 0) || (diag_consecutive_http_fails == 1);

  if (dns_fallback_active && strcmp(cached_server_domain, domain) == 0 &&
      !forceDnsRetry) {
    debugf("[GPRS] Smart Fallback ACTIVE. Bypassing DNS trials for %s\n",
           domain);
    strncpy(httpPostRequest, fallbackUrl, sizeof(httpPostRequest) - 1);
    httpPostRequest[sizeof(httpPostRequest) - 1] = '\0';
  }
  // v6.33: Removed legacy AT+CDNSGIP manual resolution attempt on consecutive fails.
  // AT+CDNSGIP generates asynchronous/error responses on A7672S that pollute UART buffers
  // and trigger DOWNLOAD prompt timeouts on subsequent AT+HTTPDATA commands.
  // snprintf(gprs_xmit_buf, sizeof(gprs_xmit_buf), ...); // Prepared in
  // prepare_data_and_send()

  // Silence CGEV URC noise during HTTP session
  SerialSIT.println("AT+CGEREP=0");
  waitForResponse("OK", 1000);

  // Pre-HTTP Diagnostic Audit
  SerialSIT.println("AT+CSQ");
  waitForResponse("OK", 2000);
  debugf("[GPRS-AUDIT] Signal (CSQ): %s\n", modem_response_buf);
  SerialSIT.println("AT+CGPADDR=1");
  waitForResponse("OK", 2000);
  debugf("[GPRS-AUDIT] Assigned IP (CID 1): %s\n", modem_response_buf);

  http_ready = true;

  /*
   * SENDING CURRENT DATA
   */

  debugln();
  debugln("*********  STARTING TO SEND HTTP ... ***********");
  debugln();
  data_mode = eCurrentData; // Set the data mode
  prepare_data_and_send();
  // v7.06: no record this slot, so the server on trial was not asked: the backlog goes to the old server, not to one
  // that has not stored a record yet (a wrong address that answers 200 to anything would have taken it)
  if (srv1_trial_slot && !srv1_tried) server1_use_old();
  if (srv1_tried) { // v7.06: sent to the old server as well if the new one did not take it
    const bool by_new = success_count == 1 && !strcmp(httpSet[http_no].serverName, srv1.now.host) &&
                        !strcmp(httpSet[http_no].Port, srv1.now.port) && !strcmp(httpSet[http_no].Link, srv1.now.path) &&
                        !strcmp(httpSet[http_no].Key, srv1.now.key);
    if (srv1_slot_result(&srv1, by_new, success_count == 1 && !by_new)) {
      server1_save();
      debugf("[SRV1] %s\n", srv1.state == SRV1_KEPT ? "The new server stored the record: kept."
                           : srv1.state == SRV1_RETURNED ? "The new server was given up: back to the old one."
                                                         : "The new server did not take the record: tried again next slot.");
    }
  }
  srv1_trial_slot = false;
  // v7.04: not delivered: the record must be in the backlog. prepare_data_and_send queues it when its
  // retries give up; on its early returns (file lock busy, no station ID) and if that write failed,
  // nothing did. queue_slot_record does nothing if it is queued already.
  if (success_count == 0) {
    queue_slot_record();
  } else if (success_count == 1) {
    live_mark_clear(temp_sampleNo); // v7.06: delivered
  }

  // v7.02: 2 = this slot has no record to send (its write was aborted): the backlog still goes
  const bool current_sent = (success_count == 1);
  if (current_sent || success_count == 2) {
   if (current_sent) {
    // Update internal persistent markers for 'Last Logged'
    last_recorded_hr = record_hr;
    last_recorded_min = record_min;
    last_recorded_dd = current_day;
    last_recorded_mm = current_month;
    last_recorded_yy = current_year;

    // Storing last logged data for signature check
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
      File fileTemp2 = SPIFFS.open("/signature.tmp", FILE_WRITE);
      if (fileTemp2) {
        snprintf(signature, sizeof(signature), "%04d-%02d-%02d,%02d:%02d",
                 last_recorded_yy, last_recorded_mm, last_recorded_dd,
                 last_recorded_hr, last_recorded_min);
        fileTemp2.print(signature);
        fileTemp2.close();

        if (SPIFFS.exists("/signature.txt"))
          SPIFFS.remove("/signature.txt");
        if (SPIFFS.rename("/signature.tmp", "/signature.txt")) {
          debugln("[PWR] Signature persisted successfully.");
        }
      }
      xSemaphoreGive(fsMutex);
    }

    // Update Internal LCD Markers
    snprintf(last_logged, sizeof(last_logged), "%04d-%02d-%02d,%02d:%02d",
             last_recorded_yy, last_recorded_mm, last_recorded_dd,
             last_recorded_hr, last_recorded_min);
    strcpy(ui_data[FLD_LAST_LOGGED].bottomRow, last_logged);

    debugln();
    debug("**** Storing Last Logged Data as ");
    debugln(signature);

    // Dual Broadcast Mode (server_mode == 2): Transmit to Secondary Server 2
    if (server_mode == 2 && secondaryServer.serverName[0] != '\0' && http_no >= 0) {
      debugln("[GPRS] Dual Broadcast Mode: Transmitting to Secondary Server 2...");
      struct http_params orig_params = httpSet[http_no];
      httpSet[http_no] = secondaryServer;
      // v7.04: the second server's result must not replace the first's (the caller read a failure
      // here as the slot's record not delivered), and a failure there must not queue the record
      // for the backlog, which goes to the first server (it has it already)
      const int primary_result = success_count;
      secondary_send_active = true;
      httpPostRequest[0] = '\0'; // v7.06: it named server 1, where the modem's own HTTP sent server 2's copy
      prepare_data_and_send();
      secondary_send_active = false;
      success_count = primary_result;
      httpSet[http_no] = orig_params; // Restore primary profile
    }
   } // v7.02: end of if (current_sent)

    /*
     * SENDING 8:30 as well as UNSENT DATA IF FILE EXISTS ...
     */
    // v6.56: anything an older FTP build left in flash joins the HTTP backlog first
    // (once per power-on: a directory walk is not needed every slot)
    static RTC_DATA_ATTR bool legacy_ftp_swept = false;
    if (!legacy_ftp_swept || SPIFFS.exists("/ftpunsent.txt")) {
      send_unsent_data();
      legacy_ftp_swept = true;
    }

    // v7.70+: Broad fsMutex removed. Helper pulses used below.
    bool exists = false;
    size_t fsize = 0;
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
      exists = SPIFFS.exists(unsent_file);
      if (exists) {
        File f = SPIFFS.open(unsent_file, FILE_READ);
        if (f) {
          fsize = f.size();
          f.close();
        }
      }
      if (exists && fsize == 0) {
        SPIFFS.remove(unsent_file);
        SPIFFS.remove("/unsent_pointer.txt");
      }
      xSemaphoreGive(fsMutex);
    }

    if (exists && fsize > 0) {
      // Backlog exists, proceed with granular locking below
      debugln();
      debugln("*********  Sending UNSENT data to main server... ***********");
      debugln();

      // [CRIT] CRITICAL FIX: If skip_primary_http was true, send_http_data()
      // was skipped and httpPostRequest is empty. Rebuild it locally so backlog
      // has a target!
      const char *domain = httpSet[http_no].serverName;
      snprintf(httpPostRequest, sizeof(httpPostRequest),
               "AT+HTTPPARA=\"URL\",\"http://%s:%s%s\"", domain,
               httpSet[http_no].Port, httpSet[http_no].Link);
      unsent_pointer_count = 0; // resetting to 1st record of unsent data ..
      unsent_counter = 0;
      // v6.56: records still to send (from the pointer on). countStored() counted
      // the records already sent too, so the queue looked full after every slot.
      int total_unsent = get_total_backlogs(true);
      debugf("[Backlog] Records waiting to be sent: %d\n", total_unsent);

      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        bool ptr_loaded = false;
        if (SPIFFS.exists("/unsent_pointer.txt")) {
          File read_unsent_count =
              SPIFFS.open("/unsent_pointer.txt", FILE_READ);
          if (read_unsent_count) {
            char ptr_buf[16] = {0};
            int r =
                read_line_to_buf(read_unsent_count, ptr_buf, sizeof(ptr_buf));
            unsent_pointer_count = (r > 0) ? atoi(ptr_buf) : 0;
            read_unsent_count.close();
            ptr_loaded = true;
          }
        }

        // LTS-03 recovery: Check for tmp neighbor before defaulting to zero
        if (!ptr_loaded && SPIFFS.exists("/unsent_ptr.tmp")) {
          debugln("[Backlog] Recovering pointer from /unsent_ptr.tmp...");
          SPIFFS.remove("/unsent_pointer.txt");
          vTaskDelay(20 / portTICK_PERIOD_MS);
          if (SPIFFS.rename("/unsent_ptr.tmp", "/unsent_pointer.txt")) {
            File read_unsent_count =
                SPIFFS.open("/unsent_pointer.txt", FILE_READ);
            if (read_unsent_count) {
              char ptr_buf[16] = {0};
              int r =
                  read_line_to_buf(read_unsent_count, ptr_buf, sizeof(ptr_buf));
              unsent_pointer_count = (r > 0) ? atoi(ptr_buf) : 0;
              read_unsent_count.close();
              ptr_loaded = true;
            }
          }
        }

        if (!ptr_loaded) {
          debugln("[Backlog] No pointer found. Starting from 0.");
          unsent_pointer_count = 0;
          File fTmp = SPIFFS.open("/unsent_ptr.tmp", FILE_WRITE);
          if (fTmp) {
            fTmp.print(unsent_pointer_count);
            fTmp.close();
            SPIFFS.remove("/unsent_pointer.txt");
            vTaskDelay(20 / portTICK_PERIOD_MS);
            SPIFFS.rename("/unsent_ptr.tmp", "/unsent_pointer.txt");
          }
        }
        xSemaphoreGive(fsMutex);
      }

      // filesize logic decoupled
      debugln("Backlog session ready.");

      // v6.56: refresh the bearer only if nothing has gone through it this slot. The
      // backlog normally follows a delivered current record, so the connection is
      // proven; tearing it down cost ~8 s per slot and could fail on a weak network.
      if ((strstr(carrier, "Airtel") != nullptr ||
           strstr(carrier, "Jio") != nullptr) && !heal_slot_delivered) {
        debugln(
            "[Backlog] Airtel/Jio: proactive bearer refresh before backlog.");
        SerialSIT.println("AT+HTTPTERM");
        waitForResponse("OK", 2000);
        SerialSIT.println("AT+CGACT=0,1");
        waitForResponse("OK", 2000);
        vTaskDelay((isLTE ? 800 : 5000) /
                   portTICK_PERIOD_MS); // v5.85: Carrier breather
        verify_bearer_or_recover();     // rebuilds APN + IP
        SerialSIT.println("AT+CGEREP=0");
        waitForResponse("OK", 1000);
        http_stack_prepare(); // v6.56 M-3 (the URL used to be sent as bare text)
        debugln("[Backlog] Session rebuilt and configured. Starting backlog "
                "sends.");
      }

      int backlog_processed_count = 0;
      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
        File f_size = SPIFFS.open(unsent_file, FILE_READ);
        if (f_size) {
          fileSize = f_size.size();
          f_size.close();
        }
        xSemaphoreGive(fsMutex);
      }

      size_t backlogFileSize = (size_t)fileSize;
      long last_start_pos = -1; // v7.06
      while (true) {
        // v7.70+: Granular Lock Pulse per record fetch
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
          debugln("[Backlog] Mutex Timeout: Skipping record fetch.");
          break;
        }

        // v6.56 H-4: the pointer and size are read again for every record: a trim
        // (pruneFile) may have rewritten the file since the last one.
        unsent_pointer_count = (int)load_unsent_pointer_locked();
        const long cut_at_fetch = backlog_cut_total;
        long record_start_pos = unsent_pointer_count;
        long next_record_pos = unsent_pointer_count;
        // v7.06: the place did not move on after the last record: it could not be saved. Going on would send the
        // same record again up to the slot's limit (or never end, on a blank line).
        if (record_start_pos == last_start_pos) {
          xSemaphoreGive(fsMutex);
          debugln("[Backlog] Pointer did not move on (not saved). Stopping until the next slot.");
          break;
        }
        last_start_pos = record_start_pos;

        File file_backlog = SPIFFS.open(unsent_file, FILE_READ);
        if (file_backlog && (size_t)unsent_pointer_count >= file_backlog.size()) {
          backlogFileSize = file_backlog.size();
          file_backlog.close();
          xSemaphoreGive(fsMutex);
          break;    // Everything sent
        }
        if (file_backlog) {
          file_backlog.seek(unsent_pointer_count);

          // Read record into gprs_payload without readStringUntil
          int i = 0;
          while (file_backlog.available() &&
                 i < (int)sizeof(gprs_payload) - 1) {
            char c = file_backlog.read();
            if (c == '\r')
              continue;
            if (c == '\n')
              break;
            gprs_payload[i++] = c;
          }
          gprs_payload[i] = '\0';

          next_record_pos =
              file_backlog.position(); // Capture next pointer location
          file_backlog.close();
        } else {
          xSemaphoreGive(fsMutex);
          debugln("[Backlog] Failed to reopen file. Stopping loop.");
          break;
        }
        xSemaphoreGive(fsMutex); // Unlock BEFORE long HTTP handshake

        // v6.56: counted down from the total read once at the start (the file was
        // scanned twice per record just for this number)
        int current_remaining = total_unsent - backlog_processed_count;
        if (current_remaining < 1) current_remaining = 1;

        debugf("[Backlog] Processing Record #%d (Remaining in queue: %d, "
               "Pointer: %d)\n",
               backlog_processed_count + 1, current_remaining,
               (int)record_start_pos);

        vTaskDelay(100 / portTICK_PERIOD_MS); // iter10

        if (strlen(gprs_payload) < 10) {
          debugln("Skipping blank/invalid line in unsent backlog.");
          advance_backlog_pointer(next_record_pos, cut_at_fetch);
          continue;
        }

        // v7.02: a record cut by a power loss while it was appended, merged with the next one
        // ("45,2026-11-25,20:146,2026-11-25,20:30,..."): send the whole record at its end.
        {
          const size_t L = strlen(gprs_payload);
          if (!lr_record_ok(gprs_payload, gprs_payload + L, RECORD_COMMAS)) {
            const char *t = lr_tail_record(gprs_payload, gprs_payload + L, RECORD_COMMAS);
            if (t && t != gprs_payload) {
              debugf("[Backlog] Merged line: sending its last whole record: %s\n", t);
              memmove(gprs_payload, t, strlen(t) + 1);
            }
          }
        }

        backlog_processed_count++;

        // v7.04: the record as read, kept for a set-aside (the send uses gprs_payload)
        static char bk_rec[256]; // a record is under 100 bytes; a longer line is cut here only
        snprintf(bk_rec, sizeof(bk_rec), "%s", gprs_payload);

        // Set the data mode
        data_mode = eUnsentData;
        char bk_buf[17];
        snprintf(bk_buf, 17, "BKLOG(%d) B:%d", backlog_processed_count,
                 current_remaining);
        set_sys_status(bk_buf);
        prepare_data_and_send();

        // v5.82 LTS: Atomic update MUST happen after the send attempt ONLY IF
        // SUCCESSFUL.
        // v7.04: what to do with the record (bk_answer_action, above)
        const int bk_act = bk_answer_action(success_count, heal_slot_delivered, bk_record_key(bk_rec),
                                                    &bk_strike_key, &bk_strike_n);
        if (bk_act == BK_SENT) {
          advance_backlog_pointer(next_record_pos, cut_at_fetch);

          int updated_remaining = current_remaining - 1;
          diag_backlog_total = updated_remaining;
          snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
                   sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:%d",
                   diag_http_present_fails, diag_http_cum_fails,
                   updated_remaining);
          draw_current_page();
          debugf("[Backlog] Record #%d sent OK! Remaining backlog: %d\n",
                 backlog_processed_count, updated_remaining);
        } else if (bk_act == BK_SKIP) {
          // v7.02: the line is not a record (cut/garbled in flash). It used to stop the loop
          // here as if the network had failed, at the same line every slot: the whole backlog
          // behind it was never sent. Skip it.
          debugf("[Backlog] Record #%d is not a valid record. Skipping it.\n",
                 backlog_processed_count);
          advance_backlog_pointer(next_record_pos, cut_at_fetch);
        } else if (bk_act == BK_SET_ASIDE) {
          // v6.56 H-2: The server answered and rejected this record. The current record was accepted
          // this session (the backlog only runs after that), so the endpoint and key are good: this
          // record itself is refused. Move past it so one refused record can't block the whole queue.
          // v7.04: also a record answered without being accepted BACKLOG_STRIKES_MAX slots running
          // (it used to stop the backlog at the same record in every slot, for good). Kept in
          // /rejected.txt: none is deleted.
          debugf("[Backlog] Record #%d %s: moved to /rejected.txt, the queue goes on.\n", backlog_processed_count,
                 success_count == 3 ? "REJECTED by the server" : "not accepted by the server in 3 slots");
          if (!backlog_set_aside(bk_rec, next_record_pos, cut_at_fetch)) {
            break; // fsMutex busy: read again next slot
          }
          bk_strike_key = 0;
          bk_strike_n = 0;
        } else if (success_count == 4) {
          if (heal_slot_delivered) {
            debugf("[Backlog] Record #%d not accepted by the server (%s): strike %d of %d, retried next slot.\n",
                   backlog_processed_count, diag_http_fail_reason, bk_strike_n, BACKLOG_STRIKES_MAX);
          } else {
            debugf("[Backlog] Record #%d not accepted (%s) and nothing reached the server this slot: retried "
                   "next slot (no strike).\n", backlog_processed_count, diag_http_fail_reason);
          }
          break;
        } else {
          debugf("[Backlog] Record #%d FAILED! Halting backlog loop for retry "
                 "next cycle.\n",
                 backlog_processed_count);
          break;
        }

        // v6.56: a time budget instead of a fixed 15 records: send while there is
        // a safe margin before the next slot (one long session costs less than
        // starting the modem, registering and attaching again in each slot). On a
        // weak battery the old 15-record limit still applies.
        const bool backlog_limit = backlog_session_over(backlog_processed_count);
        if (backlog_limit || pending_manual_status ||
            pending_manual_gps) {
          if (backlog_limit)
            debugf("[Power] Backlog stop after %d records (time/battery budget).\n",
                   backlog_processed_count);
          else
            debugln("[GPRS] Manual interrupt during backlog.");
          break;
        }

        if (success_count != 2) { // 2 = skip sentinel (P2 fix v5.65)
          vTaskDelay((isLTE ? 300 : 3000) /
                     portTICK_PERIOD_MS); // v5.85: P11 Carrier-aware breather
        }

      } // while loop

      // Post-loop completion check
      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        File f_sz = SPIFFS.open(unsent_file, FILE_READ);
        if (f_sz) {
          backlogFileSize = f_sz.size();
          f_sz.close();
        }

        if (unsent_pointer_count >= backlogFileSize) {
          debugln(
              "Unsent data fully sent .. Removing unsent file and pointer ...");
          SPIFFS.remove(unsent_file);
          SPIFFS.remove("/unsent_pointer.txt");
          unsent_pointer_count = 0;
          diag_backlog_total = 0; // v7.04: no recount here (it took fsMutex, held already: a 5 s wait)
          snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
                   sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:0",
                   diag_http_present_fails, diag_http_cum_fails);
          draw_current_page();
          debugln("[FS] Waiting 1s for Storage Commit...");
          vTaskDelay(1000 / portTICK_PERIOD_MS);
        }
        xSemaphoreGive(fsMutex);
      }
    } else {
      debugln("No unsent file found ...");
    }
    // v6.56: old FTP leftovers are moved by send_unsent_data() before the backlog above.
    // (was: the Independent FTP Trigger. Not called here again inside the HTTP-success
    // block to avoid double-upload and wasted power.

  } else { // Handle failure to send current data
    debugln("*** Current data couldn't be sent. Backlog will be handled "
            "independently.");

    // v5.49 Build 5: NDM tracking is now handled EXCLUSIVELY by the scheduler
    // on successful record write to SPIFFS. This prevents double-counting
    // and ensures NDM represents "Processed Night Data" volume accurately.
    // diag_daily_http_fails is already incremented inside send_at_cmd_data().
  }

  // v5.64: Pruned buffers & Selective SMS
  SerialSIT.println("AT+HTTPTERM");
  if (waitForResponse("OK", 3000)) {
    debugln("[HTTP] Session Terminated.");
  }
  vTaskDelay(1000 / portTICK_PERIOD_MS);

  // v5.50: Restore URCs BEFORE releasing mutex (Modem sequence finishing)
  SerialSIT.println("AT+CGEREP=2");
  waitForResponse("OK", 1000);

  xSemaphoreGive(
      modemMutex); // v5.55: Release modem early to allow sub-calls to take it

  // v6.56: the independent FTP trigger is gone (FTP removed: the backlog goes by HTTP above)

  // v6.57: the SIM is read every slot (was once an hour): VARSHA commands, as the LPC unit
  portENTER_CRITICAL(&syncMux);
  sync_mode = eSMSStart;
  portEXIT_CRITICAL(&syncMux);
  send_sms(); // takes modemMutex itself


  if (is_server2_override && http_no >= 0) {
    httpSet[http_no] = primary_backup;
  }
} // end of send_http_data

// v6.56: FTP removed. Every system sends its backlog by HTTP from /unsent.txt. This only
// moves what an older FTP build may have left in flash into that queue:
//   /ftpremain.txt  remainder of an interrupted FTP chunking  -> back into /ftpunsent.txt
//   /ftpunsent.txt  the FTP backlog                            -> appended to /unsent.txt
//   /TWS*_*.kwd|swd a chunk file of an interrupted FTP send    -> appended to /unsent.txt
//   /dailyftp_*.txt the daily FTP staging copy (records already in the day file) -> deleted
// The HTTP sender reads both record formats ("NN,date,..." and "STN;date;...").
void send_unsent_data() {
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
    debugln("[Backlog] fsMutex busy: legacy FTP files left for the next slot");
    return;
  }
  if (!SPIFFS.exists("/ftpunsent.txt") && SPIFFS.exists("/ftpremain.txt")) {
    SPIFFS.rename("/ftpremain.txt", "/ftpunsent.txt");
  }
  // Interrupted chunk files: renamed onto /ftpunsent.txt one at a time and migrated
  for (int pass = 0; pass < 8; pass++) {
    char found[48] = "";
    bool daily_left = false;
    File root = SPIFFS.open("/");
    for (File f = root.openNextFile(); f; f = root.openNextFile()) {
      const char *n = f.name();
      if (n[0] == '/') n++;
      const size_t len = strlen(n);
      const bool chunk = (strncmp(n, "TWS", 3) == 0) && len > 4 &&
                         (strcmp(n + len - 4, ".kwd") == 0 || strcmp(n + len - 4, ".swd") == 0);
      if (chunk && found[0] == '\0') {
        snprintf(found, sizeof(found), "/%s", n);
      }
      if (strncmp(n, "dailyftp_", 9) == 0) daily_left = true;
      f.close();
    }
    root.close();
    if (daily_left) {
      // Collected first, deleted after the walk (no delete while iterating)
      char names[8][48];
      int cnt = 0;
      root = SPIFFS.open("/");
      for (File f = root.openNextFile(); f && cnt < 8; f = root.openNextFile()) {
        const char *n = f.name();
        if (n[0] == '/') n++;
        if (strncmp(n, "dailyftp_", 9) == 0) snprintf(names[cnt++], 48, "/%s", n);
        f.close();
      }
      root.close();
      for (int i = 0; i < cnt; i++) SPIFFS.remove(names[i]);
    }
    if (SPIFFS.exists("/ftpunsent.txt")) {
      migrate_ftp_backlog_locked();
      if (SPIFFS.exists("/ftpunsent.txt")) break;   // No room: tried again next slot
    }
    if (found[0] == '\0') break;
    debugf("[Backlog] Old FTP chunk %s moved to the HTTP backlog\n", found);
    SPIFFS.rename(found, "/ftpunsent.txt");
    esp_task_wdt_reset();
  }
  xSemaphoreGive(fsMutex);
}

// v6.56 M-3: sets up the modem's own HTTP stack for one POST to httpSet[http_no]:
// HTTPTERM, HTTPINIT, URL, CONTENT, ACCEPT. Method 2 used to send AT+HTTPDATA with no
// HTTPINIT and no URL, and the retry paths sent the bare "http://..." text of
// httpPostRequest to the modem as if it were a command, so none of them could succeed.
// Returns false if HTTPINIT or the URL is refused.
static bool http_stack_prepare() {
  char url[200];
  const char *base = httpPostRequest;
  if (strncmp(base, "http://", 7) != 0) {
    // Not built for this send (e.g. a session rebuilt before any send): build it here
    const bool port80 = (strcmp(httpSet[http_no].Port, "80") == 0 || httpSet[http_no].Port[0] == '\0');
    if (port80) {
      snprintf(url, sizeof(url), "http://%s%s", httpSet[http_no].serverName, httpSet[http_no].Link);
    } else {
      snprintf(url, sizeof(url), "http://%s:%s%s", httpSet[http_no].serverName, httpSet[http_no].Port,
               httpSet[http_no].Link);
    }
  } else {
    snprintf(url, sizeof(url), "%s", base);
  }
  SerialSIT.println("AT+HTTPTERM");
  waitForResponse("OK", 2000);
  flushSerialSIT();
  SerialSIT.println("AT+HTTPINIT");
  if (!waitForResponse("OK", 5000)) {
    http_ready = false;
    return false;
  }
  http_ready = true;
  char cmd[240];
  snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", url);
  SerialSIT.println(cmd);
  if (!waitForResponse("OK", 2000)) {
    return false;
  }
  if (!strcmp(httpSet[http_no].Format, "json")) {
    SerialSIT.println("AT+HTTPPARA=\"CONTENT\",\"application/json\"");
  } else {
    SerialSIT.println("AT+HTTPPARA=\"CONTENT\",\"application/x-www-form-urlencoded\"");
  }
  waitForResponse("OK", 1000);
  SerialSIT.println("AT+HTTPPARA=\"ACCEPT\",\"*/*\"");
  waitForResponse("OK", 1000);
  return true;
}

// The text from "+CIPOPEN: 0," on: connected only when the number after the comma is 0
static bool cipopen_ok(const char *r) {
  const char *p = r + strlen("+CIPOPEN: 0,");
  return p[0] == '0' && !(p[1] >= '0' && p[1] <= '9');
}

// v7.06: the result of AT+CIPOPEN ("+CIPOPEN: 0,<err>", 0 = connected). A refused connection used to wait the
// whole timeout, as only "0,0" was looked for: up to 15 s awake with the modem on for each try.
static bool tcp_open_result(uint32_t timeout_ms) {
  if (!waitForResponse("+CIPOPEN: 0,", timeout_ms)) return false;
  const uint32_t t = millis();
  const char *r = strstr(modem_response_buf, "+CIPOPEN: 0,");
  while (r && !strchr(r, '\n') && millis() - t < 500) { // the digits after the comma may still be on the way
    waitForResponseNoFlush("\n", 50);
    r = strstr(modem_response_buf, "+CIPOPEN: 0,");
  }
  return r && cipopen_ok(r);
}

// The modem's answer in modem_response_buf on one line, for the log
#if DEBUG == 1
static const char *modem_answer_line() {
  static char line[72];
  size_t n = 0;
  for (const char *p = modem_response_buf; *p && n < sizeof(line) - 1; p++) {
    if (*p > ' ') line[n++] = *p;
    else if (n && line[n - 1] != ' ') line[n++] = ' ';
  }
  line[n] = '\0';
  return line;
}
#endif

// v7.06: opens the modem's socket service. "OK" only says the command was taken: the service is open when
// "+NETOPEN: 0" comes (AT+CIPOPEN used to follow the OK at once). The question AT+NETOPEN? is answered
// "+NETOPEN: 0" while it is closed, so that answer must not be taken for the other.
static bool tcp_net_open() {
  SerialSIT.println("AT+NETOPEN?");
  waitForResponse("OK", 2000);
  if (strstr(modem_response_buf, "+NETOPEN: 1") != NULL) return true;
  const uint32_t t = millis();
  SerialSIT.println("AT+NETOPEN");
  bool open = false;
  if (waitForResponse("+NETOPEN: ", 10000)) {   // empties the buffer first
    const char *r = strstr(modem_response_buf, "+NETOPEN: ");
    const uint32_t t2 = millis();
    while (r && !strchr(r, '\n') && millis() - t2 < 500) {
      waitForResponseNoFlush("\n", 50);
      r = strstr(modem_response_buf, "+NETOPEN: ");
    }
    open = r && atoi(r + 10) == 0 && r[10] == '0';
  }
  debugf("[NET] Socket service %s after %lu ms: %s\n", open ? "open" : "NOT open", (unsigned long)(millis() - t),
         modem_answer_line());
  if (!open) {   // refused ("already opened"), or the line was missed: the state decides
    SerialSIT.println("AT+NETOPEN?");
    waitForResponse("OK", 2000);
    open = strstr(modem_response_buf, "+NETOPEN: 1") != NULL;
  }
  return open;
}

// v7.06: waits for the server's answer to a request just sent. True: it has begun ("HTTP/1."). False: none came in
// timeout_ms, or the server closed the connection without one (*closed). The Bihar server does that at random to about
// half of all connections (17 Dec 2026: 13 of 24 from an office line too), and the unit then waited the 15 s out
// with the modem on: a third of its time awake.
#define SEND_CLOSED_TRIES 3   // tries at one address when the server closes without an answer
static bool tcp_answer_wait(uint32_t timeout_ms, bool *closed) {
  *closed = false;
  const uint32_t t = millis();
  while (millis() - t < timeout_ms) {
    if (waitForResponseNoFlush("HTTP/1.", 100)) return true;
    if (strstr(modem_response_buf, "+IPCLOSE") != NULL) {
      if (waitForResponseNoFlush("HTTP/1.", 200)) return true;   // what was still on its way from the modem
      *closed = true;
      return false;
    }
  }
  return false;
}

int send_at_cmd_data(char *payload, bool robust) {
  uint32_t start_time = millis();
  strcpy(diag_http_fail_reason, "NONE"); // Clear stale context
  int plen = strlen(payload);

  debugf("Payload is %s\n", payload);

  // --- METHOD 1: DIRECT TCP SOCKET HTTP POST (100% System A & B / Airtel & BSNL Compatible) ---
  const bool net_open = tcp_net_open();   // v7.06

  const char *srvDomain = httpSet[http_no].serverName;
  const char *srvIp = httpSet[http_no].IP;
  const char *linkPath = httpSet[http_no].Link;
  const char *portStr = httpSet[http_no].Port;
  uint16_t portNum = (uint16_t)atoi(portStr);
  if (portNum == 0) portNum = 80;

  const char *contentType = !strcmp(httpSet[http_no].Format, "json") ? "application/json" : "application/x-www-form-urlencoded";

  // IP Direct First for ultra-fast connection, Domain Fallback second
  // v7.06 (user, 16 Dec 2026): the Bihar server by name first. It moved, its old address still answered, and
  // records went there instead.
  const char *ipHost = (srvIp[0] != '\0' && strcmp(srvIp, "0.0.0.0") != 0) ? srvIp : srvDomain;
  const bool name_first = !strcmp(srvDomain, BIHAR_ACTIVE_DOMAIN);
  const char *hosts[2] = { name_first ? srvDomain : ipHost, name_first ? ipHost : srvDomain };

  int closed_tries = 0;     // v7.06: at this address, closed by the server without an answer
  bool m1_answered = false; // v7.04: the server answered (not accepted) on the IP route
  for (int h = 0; h < 2 && net_open; h++) { // v7.06: no socket can open without it: Method 2 at once
    const char *connHost = hosts[h];
    if (connHost == NULL || connHost[0] == '\0') continue;
    if (h == 1 && strcmp(hosts[0], hosts[1]) == 0) continue; // Skip redundant trial

    char rawHttp[512];
    snprintf(rawHttp, sizeof(rawHttp),
      "POST %s HTTP/1.1\r\n"
      "Host: %s\r\n"
      "Content-Type: %s\r\n"
      "Content-Length: %d\r\n"
      "Connection: close\r\n\r\n"
      "%s", linkPath, srvDomain, contentType, plen, payload);

    int rawLen = strlen(rawHttp);

    SerialSIT.println("AT+CIPCLOSE=0");
    waitForResponse("OK", 1000);

    char openCmd[128];
    snprintf(openCmd, sizeof(openCmd), "AT+CIPOPEN=0,\"TCP\",\"%s\",%d", connHost, portNum);
    SerialSIT.println(openCmd);

    bool closed = false;
    const uint32_t conn_t = millis();
    const bool connected = tcp_open_result(15000);
    debugf("[NET] %s: %s after %lu ms%s%s\n", h ? "Second address" : "First address", connected ? "connected" : "NOT connected",
           (unsigned long)(millis() - conn_t), connected ? "" : ": ", connected ? "" : modem_answer_line());
    if (connected) {
      SerialSIT.println("ATE0");
      waitForResponse("OK", 1000);
      char sendCmd[32];
      snprintf(sendCmd, sizeof(sendCmd), "AT+CIPSEND=0,%d", rawLen);
      SerialSIT.println(sendCmd);

      if (waitForResponse(">", 5000)) {
        vTaskDelay(10 / portTICK_PERIOD_MS);
        SerialSIT.write((const uint8_t *)rawHttp, rawLen);

        // v6.56 H-2: Decide on the server's real HTTP status line and body.
        // Before, any "200" or "Success" anywhere in the buffer counted as delivered,
        // so an "HTTP/1.1 200" reply with a "Rejected" body (the Spatika slot rule) or
        // a 500 page with "Content-Length: 1200" was taken as success and the record
        // was dropped from the backlog.
        modem_response_buf[0] = '\0'; // drop the "> " prompt text so nothing stale can match
        const uint32_t sent_t = millis();
        const bool answered = tcp_answer_wait(15000, &closed); // v7.06
        debugf("[NET] %s after %lu ms\n", answered ? "Answer" : closed ? "Closed by the server, no answer," : "No answer",
               (unsigned long)(millis() - sent_t));
        uint32_t respStart = millis();
        // The server closes the connection (Connection: close) after the body.
        while (answered && strstr(modem_response_buf, "+IPCLOSE") == NULL &&
               (millis() - respStart < 5000)) {
          while (SerialSIT.available()) {
            int len = strlen(modem_response_buf);
            if (len < 2047) {
              char c = SerialSIT.read();
              modem_response_buf[len] = (c == '\0') ? ' ' : c;
              modem_response_buf[len + 1] = '\0';
            } else {
              SerialSIT.read();
            }
          }
          vTaskDelay(20 / portTICK_PERIOD_MS);
        }
        const char *status_line = strstr(modem_response_buf, "HTTP/1.");
        int http_status = status_line ? atoi(status_line + 9) : 0;
        const char *body = status_line ? strstr(status_line, "\r\n\r\n") : NULL;
        body = body ? body + 4 : "";
        bool srv_rejected = (strstr(body, "Rejected") || strstr(body, "rejected") ||
                             strstr(body, "REJECTED") || strstr(body, "Invalid") ||
                             strstr(body, "invalid"));
        const bool foreign = !srv_rejected && (body_is_foreign_page(body, page_check_host()) || (srv1_trying && !srv1_says_stored(body))); // v7.06

        if (http_status >= 200 && http_status <= 202 && !srv_rejected && !foreign) {
          debugf("[HTTP] Direct TCP Socket POST delivered (HTTP %d).\n", http_status);
          diag_rejected_count = 0;
          // v6.56 H-3: This path never synced the clock, so in builds without the
          // health report nothing corrected DS1307 drift. Once a day: the body's
          // "tm" field if the server sends one, else the HTTP Date header.
          if (!rtc_daily_sync_done) {
            sync_rtc_from_server_tm(body, false);
          }
          if (!rtc_daily_sync_done) {
            sync_rtc_from_http_header(modem_response_buf);
          }
          diag_http_time_total += (millis() - start_time);
          strcpy(diag_http_fail_reason, "NONE");
          SerialSIT.println("AT+CIPCLOSE=0");
          waitForResponse("OK", 2000);
          return 1;
        }
        if (http_status > 0) {
          // The server answered "no". Another route or a radio reset won't change that.
          if (srv_rejected && srv1_trying) { // v7.06: the clock is not set by a server that has not proved itself
            debugf("[HTTP] The new server REJECTED the record (HTTP %d): %.60s\n", http_status, body);
            strncpy(diag_http_fail_reason, "REJECTED", sizeof(diag_http_fail_reason) - 1);
          } else if (srv_rejected) {
            diag_rejected_count++;
            debugf("[HTTP] Server REJECTED the record (HTTP %d): %.60s\n", http_status, body);
            // A rejection is most often the clock: correct it now.
            sync_rtc_from_server_tm(body, true);
            sync_rtc_from_http_header(modem_response_buf);
            strncpy(diag_http_fail_reason, "REJECTED", sizeof(diag_http_fail_reason) - 1);
          } else {
            if (foreign) snprintf(diag_http_fail_reason, sizeof(diag_http_fail_reason), "WEB_PAGE"); // v7.06
            else snprintf(diag_http_fail_reason, sizeof(diag_http_fail_reason), "HTTP_%d", http_status);
            debugf("[HTTP] Server answered HTTP %d%s.\n", http_status, foreign ? " with a web page" : "");
          }
          SerialSIT.println("AT+CIPCLOSE=0");
          waitForResponse("OK", 2000);
          if (srv_rejected) return 3; // 3 = rejected by the server (see prepare_data_and_send)
          // v7.04: 4 = answered but not accepted (an HTTP error page, a duplicate page). It used to be
          // 0, a network failure: the record was posted again and again, and a backlog record that
          // got this answer stopped the backlog at the same place every slot. An answer on the IP
          // route gets one try by name first (an old IP may now be another server).
          // v7.06: not after an answer by name: the address is the same server
          if (h == 0 && !name_first && strcmp(hosts[0], hosts[1]) != 0 && hosts[1][0] != '\0') {
            m1_answered = true;
            continue;
          }
          return 4;
        }
      }
      SerialSIT.println("AT+CIPCLOSE=0");
      waitForResponse("OK", 2000);
    }
    // v7.06: closed without an answer: the same address again at once, it answers the next time as often as not.
    // The record is the same, character for character, should the server have taken it after all.
    if (closed && ++closed_tries < SEND_CLOSED_TRIES) h--;
    else closed_tries = 0;
  }

  // v7.04: the IP route answered and the name could not be reached: that answer stands (Method 2
  // would only post the record once more)
  if (m1_answered) return 4;

  if (srv1_trying) {       // v7.06: the old server is next; the modem's own HTTP is not tried for a server on trial
    if (!net_open) srv1_tried = false; // no socket at all: not the new server's fault
    return 0;
  }

  // --- METHOD 2: FALLBACK TO HIGH-LEVEL AT+HTTPINIT STACK ---
  debugln("[HTTP] TCP Socket POST unconfirmed. Trying High-Level AT+HTTPINIT fallback...");
  char cmd_buf[80];
  if (!http_stack_prepare()) {
    strncpy(diag_http_fail_reason, "HTTPINIT_ERR", sizeof(diag_http_fail_reason) - 1);
    debugln("[HTTP] HTTPINIT/URL refused: Method 2 not possible.");
    return 0;
  }

  if (robust) {
    flushSerialSIT();
    vTaskDelay(500 / portTICK_PERIOD_MS);

    snprintf(cmd_buf, sizeof(cmd_buf), "AT+HTTPDATA=%d,5000", plen);
    debugln("[HTTP] Using Robust Handshake (Wait for DOWNLOAD)...");
    SerialSIT.println(cmd_buf);
    if (!waitForResponse("DOWNLOAD", 10000)) {
      strncpy(diag_http_fail_reason, "HTTPDATA_ERR", sizeof(diag_http_fail_reason) - 1);
      debugln("[HTTP] AT+HTTPDATA failed (Missing DOWNLOAD).");
      flushSerialSIT();
      return 0;
    }
    vTaskDelay(200 / portTICK_PERIOD_MS);

    int sentBytes = 0;
    while (sentBytes < plen) {
      int toWrite = min(128, plen - sentBytes);
      SerialSIT.write(payload + sentBytes, toWrite);
      sentBytes += toWrite;
      esp_task_wdt_reset();
      vTaskDelay(10 / portTICK_PERIOD_MS);
    }

    if (!waitForResponse("OK", 15000)) {
      strncpy(diag_http_fail_reason, "HTTPDATA_ERR", sizeof(diag_http_fail_reason) - 1);
      debugln("[HTTP] AT+HTTPDATA confirmation timeout.");
      SerialSIT.println("AT+HTTPTERM");
      waitForResponse("OK", 2000);
      return 0;
    }
  } else {
    snprintf(cmd_buf, sizeof(cmd_buf), "AT+HTTPDATA=%d,5000", plen);
    debugln("[HTTP] Using Fast v3.0 Handshake...");
    SerialSIT.println(cmd_buf);

    if (waitForResponse("DOWNLOAD", 5000)) {
      vTaskDelay(10 / portTICK_PERIOD_MS);
      SerialSIT.write((const uint8_t *)payload, plen);
      if (!waitForResponse("OK", 5000)) {
        strncpy(diag_http_fail_reason, "HTTPDATA_ERR", sizeof(diag_http_fail_reason) - 1);
        debugln("[HTTP] Fast HTTPDATA payload confirmation timeout.");
        return 0;
      }
    } else {
      strncpy(diag_http_fail_reason, "HTTPDATA_ERR", sizeof(diag_http_fail_reason) - 1);
      return 0;
    }
  }

  // Fire Action
  SerialSIT.println("AT+HTTPACTION=1");
  if (!waitForResponse("+HTTPACTION:", 25000)) {
    strncpy(diag_http_fail_reason, "TIMEOUT", sizeof(diag_http_fail_reason) - 1);
    return 0;
  }

  // v7.04: the wait above returns as soon as "+HTTPACTION:" is in; the status and length after it may
  // still be on the way. Read on until that line has ended (1 s at most), or a 200 that came in two
  // pieces is taken for a failure and the record is posted again.
  {
    const uint32_t t_line = millis();
    while (millis() - t_line < 1000) {
      const char *ha = strstr(modem_response_buf, "+HTTPACTION:");
      if (ha && strchr(ha, '\n')) break;
      waitForResponseNoFlush("\n", 50);
    }
  }
  const char *response = strstr(modem_response_buf, "+HTTPACTION:");
  if (response == NULL) {
    return 0;
  }
  debugf("[HTTP] Response of AT+HTTPACTION=1 is: %s\n", response);

  // v7.04: the status is the field after the first comma ("+HTTPACTION: 1,500,1200": the old
  // search for "200" anywhere took this 500 for a 200 because of the length 1200)
  int action_status = -1;
  {
    const char *c1 = strchr(response, ',');
    if (c1) action_status = atoi(c1 + 1);
  }
  if (action_status < 200 || action_status > 202) {
    // v5.45: Extract error code from +HTTPACTION: prefix ONLY.
    // Old method searched the whole buffer from comma1[INFO]comma2, which
    // picked up commas inside +CGEV: ME PDN ACT 8,0 URCs that rode in on the
    // same buffer, producing corrupt strings like "0\n\n+CGEV: ME PDN ACT 8" as
    // the code.
    const char *ha_ptr = strstr(response, "+HTTPACTION:");
    if (ha_ptr != NULL) {
      const char *c1 = strchr(ha_ptr, ',');
      const char *c2 = (c1 != NULL) ? strchr(c1 + 1, ',') : NULL;
      if (c1 != NULL && c2 != NULL) {
        int len = c2 - (c1 + 1);
        if (len > 0 && len < (int)sizeof(diag_http_fail_reason)) {
          strncpy(diag_http_fail_reason, c1 + 1, len);
          diag_http_fail_reason[len] = '\0';
        }
      }
    }

    // v7.07: the status field only (a 1706-byte error page matched "706" in the length field)
    if (action_status == 706 || action_status == 713 || action_status == 714 || action_status == 601) {

      int current_zombies =
          __atomic_add_fetch(&diag_http_zombie_count, 1, __ATOMIC_SEQ_CST);
      debugf("HTTP Zombie Error (%s). Count: %d/3. Clean stack requested.\n",
             diag_http_fail_reason, current_zombies);

      SerialSIT.println("AT+HTTPTERM");
      waitForResponse("OK", 2000);

      // v5.82 Surgical Hardening (Phase 4):
      // On legacy boards, a 706 TCP Zombie often requires an immediate stack
      // reset rather than waiting for 3 fails.
      debugln("[CRIT] TCP Zombie detected. Nuking bearer for fresh IP...");
      SerialSIT.println("AT+CGACT=0,1");
      waitForResponse("OK", 2000);
      http_ready = false; // Housekeeping: State follows destroyed stack
      vTaskDelay(2000 / portTICK_PERIOD_MS);

      if (current_zombies >= 3) {
        debugln(
            "[CRIT] Persistent Zombie detected. Triggering Radio Refresh...");
        __atomic_store_n(&diag_http_zombie_count, 0, __ATOMIC_SEQ_CST);
        verify_bearer_or_recover(); // Triggers radio refresh internally if APN
                                    // fails
      }
    } else {
      __atomic_store_n(&diag_http_zombie_count, 0,
                       __ATOMIC_SEQ_CST); // Reset on other errors
    }
    // v7.04: an HTTP status from the server (not the modem's own 6xx/7xx network codes): the server
    // answered and did not accept the record (4, see Method 1)
    if (action_status >= 100 && action_status < 600) {
      debugf("[HTTP] Server answered HTTP %d (Method 2).\n", action_status);
      SerialSIT.println("AT+HTTPTERM");
      waitForResponse("OK", 1000);
      return 4;
    }
    // ISSUE-M3 fix v5.65: Do NOT increment diag_daily_http_fails here.
    // prepare_data_and_send() (the caller) increments it at line ~1155.
    // Incrementing here too caused every failure to be counted twice,
    // showing 2x the real HTTP fail count on the health report dashboard.
    return 0;
  }

  char captured_http_headers[256] = {0};
  flushSerialSIT();
  SerialSIT.println("AT+HTTPHEAD");
  if (waitForResponse("OK", 5000)) {
    strncpy(captured_http_headers, modem_response_buf,
            sizeof(captured_http_headers) - 1);
  }

  bool body_read = true; // v7.04
  SerialSIT.println("AT+HTTPREAD=0,512");
  if (!waitForResponse("+HTTPREAD:", 10000)) {
    debugln("[GPRS] Param-READ failed. Retrying with breather...");
    vTaskDelay(200 / portTICK_PERIOD_MS);
    SerialSIT.println("AT+HTTPREAD");
    if (!waitForResponse("+HTTPREAD:", 10000)) {
      debugln("[GPRS] Final RAW READ failed.");
      body_read = false;
    }
  }

  const char *final_resp = modem_response_buf;
  debugf("[HTTP] Final Response Body snippet: %s\n", final_resp);

  // v6.75: Advanced Response Parsing
  // SerialSIT says: OK\r\n\r\n+HTTPREAD: <size>\r\n<PAYLOAD>\r\nOK
  // We must find the payload start after '+HTTPREAD:'
  const char *payload_ptr = strstr(modem_response_buf, "+HTTPREAD:");
  if (payload_ptr) {
    // Find the end of (+HTTPREAD: <size>) line
    payload_ptr = strchr(payload_ptr, '\n');
    if (payload_ptr)
      payload_ptr++; // Move to start of actual content
  } else {
    // If +HTTPREAD marker not found (e.g. raw read), check the whole response
    // but avoid the initial 'OK' if possible.
    payload_ptr = modem_response_buf;
  }

  bool is_rejected = (strstr(payload_ptr, "Rejected") != NULL ||
                      strstr(payload_ptr, "rejected") != NULL ||
                      strstr(payload_ptr, "REJECTED") != NULL);   // v7.07: as Method 1
  bool is_invalid = (strstr(payload_ptr, "Invalid") != NULL ||
                     strstr(payload_ptr, "invalid") != NULL);
  bool is_success = (strstr(payload_ptr, "Success") != NULL ||
                     strstr(payload_ptr, "success") != NULL ||
                     strstr(payload_ptr, "stored") != NULL ||
                     strstr(payload_ptr, "\"status\":\"OK\"") != NULL ||
                     strstr(payload_ptr, "\"status\":200") != NULL);

  // v7.04: the same rule as Method 1: HTTP 2xx (checked above) with no rejection in the body is
  // delivered. A success word was required here too, so a 2xx with any other body counted as "not
  // accepted" and the record could be set aside although the server had stored it. A body that
  // could not be read at all is left unknown (0: sent again; a duplicate at worst, never a loss).
  (void)is_success;
  bool success = body_read && !is_rejected && !is_invalid && !body_is_foreign_page(payload_ptr, page_check_host()); // v7.06: page

  if (success) {
    debugln("GPRS SEND : It is a Success");
    diag_rejected_count = 0; // Reset on success

    // v5.46: Daily silent RTC sync from server time (force=false: once/day,
    // drift>90s)
    sync_rtc_from_server_tm(payload_ptr, false);

    // v5.85: P9 - Proactive DNS Caching (Only on healthy known networks)
    bool is_domain = false;
    const char *srv = httpSet[http_no].serverName;
    for (int i = 0; srv[i] != '\0'; i++) {
      if (isalpha(srv[i])) {
        is_domain = true;
        break;
      }
    }

    if (!dns_fallback_active && is_domain) {
      // Successful domain resolution! Cache the IP for next slot.
      const char *domain = httpSet[http_no].serverName;
      const char *ip = httpSet[http_no].IP;
      if (domain && ip && strlen(ip) > 5) {
        strncpy(cached_server_domain, domain, sizeof(cached_server_domain) - 1);
        strncpy(cached_server_ip, ip, sizeof(cached_server_ip) - 1);

        // v5.75 FIX: [H-01] Disable Proactive IP Routing
        // HTTP Virtual Hosts (SNI) reject raw IP requests with 706 TCP Zombie.
        // We keep the cache variables updated for emergency fallback but NEVER
        // voluntarily activate the raw IP route on a healthy system.
        // dns_fallback_active = true;

        debugf("[DNS] Proactive cache updated (Raw IP Fallback DISABLED): %s "
               "-> %s\n",
               domain, ip);
      }
    }

    // v5.49 Build 5: STRICT DATE VERIFICATION for HTTP Success Tracking
    if (temp_sampleNo >= 0 && temp_sampleNo <= MAX_SAMPLE_NO) {
      // Calculate 'NOW' meteorological close date
      int cur_dd = current_day, cur_mm = current_month, cur_yy = current_year;
      int curr_h = (current_hour < 24) ? current_hour : 0;
      int curr_m = (current_min < 60) ? current_min : 0;
      int curr_sNum = (curr_h * 4 + curr_m / 15 + 61) % 96;
      if (curr_sNum <= 60) {
        next_date(&cur_dd, &cur_mm, &cur_yy);
      }

      // Calculate 'RECORD' meteorological close date
      int rec_dd = temp_day, rec_mm = temp_month, rec_yy = temp_year;
      if (temp_sampleNo <= 60) {
        next_date(&rec_dd, &rec_mm, &rec_yy);
      }

      bool isToday = (cur_yy == rec_yy && cur_mm == rec_mm && cur_dd == rec_dd);
      uint32_t bit = (1UL << (temp_sampleNo % 32));
      bool alreadySent = isToday
                             ? (diag_sent_mask_cur[temp_sampleNo / 32] & bit)
                             : (diag_sent_mask_prev[temp_sampleNo / 32] & bit);

      if (!alreadySent) {
        if (isToday) {
          diag_sent_mask_cur[temp_sampleNo / 32] |= bit;
          diag_http_success_count++; // v5.65 P4: Track successful slots per day
          if (data_mode == eUnsentData)
            diag_http_retry_count++; // v5.65 P4: Track live recovery
        } else {
          diag_sent_mask_prev[temp_sampleNo / 32] |= bit;
          diag_http_success_count_prev++; // v5.65 P4: FIXED Yesterday counter
                                          // drift
          if (data_mode == eUnsentData)
            diag_http_retry_count_prev++;
        }
      }
    }

    // v5.55: Use RTC_DATA_ATTR guard so SPIFFS write survives deep sleep.
    // 'static' local resets on every wakeup, causing a write every boot.
    if (!apn_saved_this_sim && cached_iccid[0] != '\0' && apn_str[0] != '\0') {
      save_apn_config(apn_str, cached_iccid);
      apn_saved_this_sim = true;
    }

    diag_http_time_total += (millis() - start_time);
    strcpy(diag_http_fail_reason, "NONE");

    // v7.70: Ensure clean session close after success to prevent crosstalk
    // v5.66: CRITICAL BACKLOG FIX - Do NOT destroy the HTTP session
    // mid-backlog! Keeping it open allows records 2-15 to flow instantly
    // without rebuild penalties.
    if (data_mode != eUnsentData) {
      SerialSIT.println("AT+HTTPTERM");
      waitForResponse("OK", 1000);
    }

    return 1;
  } else {
    debugln("GPRS SEND : It is a Failure");
    // diag_daily_http_fails++; // This is now handled outside this function

    // v6.85: Trigger RTC resync on rejection
    if (strstr(payload_ptr, "Rejected") || strstr(payload_ptr, "rejected")) {
      diag_rejected_count++;
      debugf1("[TIME] Server Rejected Data. Count: %d\n", diag_rejected_count);

      // Attempt 1: Try payload-based sync (if server included tm field)
      sync_rtc_from_server_tm(payload_ptr, true);

      // Attempt 2: Use pre-captured headers (IST sync)
      sync_rtc_from_http_header(captured_http_headers);

      if (diag_rejected_count > 2) {
        debugln("[TIME] Rejection count cap reached. Resetting count.");
        diag_rejected_count = 0;
      }
    } else {
      // v5.75 Hardening [H-01]: Reset rejection count on non-rejection failures
      diag_rejected_count = 0;
    }

    // v5.88: Ensure HTTP session is closed on failure
    SerialSIT.println("AT+HTTPTERM");
    waitForResponse("OK", 1000);

    strncpy(diag_http_fail_reason, "SRV_ERR",
            sizeof(diag_http_fail_reason) - 1);
    diag_http_fail_reason[sizeof(diag_http_fail_reason) - 1] = '\0';
    // v7.04: as Method 1: 3 = rejected outright, 4 = answered but not accepted, 0 = the answer could
    // not be read (it may not have arrived)
    if (is_rejected || is_invalid) {
      strncpy(diag_http_fail_reason, "REJECTED", sizeof(diag_http_fail_reason) - 1);
      return 3;
    }
    return body_read ? 4 : 0;
  }
}

// v7.04: this slot's own record queued for the backlog, read back from the day file and checked to be
// THIS slot's (v7.02: /lastrecorded_<stn>.txt could hold yesterday's 08:30 filler or the previous slot).
// Nothing if it is queued already (last_unsent_sampleNo). True when it is in the backlog. Takes fsMutex
// once for the read and the write. Used by the weak-signal store and by send_http_data whenever the
// slot's record was not delivered and not queued (modem busy, no bearer, a failed queue write).
static bool queue_slot_record() {
  // v5.75 FIX: [H-02] Torn sampleNo Dedup Guard: one snapshot of the slot
  int snap_sampleNo;
  portENTER_CRITICAL(&syncMux);
  snap_sampleNo = sampleNo;
  portEXIT_CRITICAL(&syncMux);
  if (last_unsent_sampleNo == snap_sampleNo) {
    debugln("[STORE] Slot record already in the backlog.");
    live_mark_clear(snap_sampleNo); // v7.06
    return true;
  }
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    debugln("[STORE] [ERR] fsMutex busy: slot record not queued.");
    return false;
  }
  char line[164] = {0};
  File f = SPIFFS.open(cur_file, FILE_READ);
  if (f) {
    char buf[256];
    const size_t fs = f.size(), ra = 3 * (size_t)record_length;
    const size_t off = fs > ra ? fs - ra : 0;
    f.seek(off);
    const int n = f.readBytes(buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    f.close();
    if (pick_last_record(buf, off == 0, RECORD_COMMAS) && atoi(buf) == snap_sampleNo) {
      strncpy(line, buf, sizeof(line) - 3);
    }
  }
  trim_whitespace(line);
  bool queued = false;
  if (line[0] == '\0') {
    debugf("[STORE] No record of slot %d in the day file: nothing queued.\n", snap_sampleNo);
  } else {
    strcat(line, "\r\n");
    snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
    queued = backlog_append_locked(line);
    if (queued) {
      last_unsent_sampleNo = snap_sampleNo;
      debugf("[STORE] Slot %d queued for the backlog.\n", snap_sampleNo);
    }
  }
  xSemaphoreGive(fsMutex);
  if (queued) live_mark_clear(snap_sampleNo); // v7.06
  return queued;
}

// v7.04: the slot's record was not delivered: queued (if it was not), and counted as a failed live send
static void live_record_not_delivered(const char *why) {
  if (!queue_slot_record()) {
    debugln("[STORE] [ERR] Slot record is in the day file only (not in the backlog).");
  }
  health_note_failed(why);
}

void store_current_unsent_data() {
  queue_slot_record(); // v7.04: one reader/writer (was inline here; marked queued even when nothing was written)

  // v5.50: Update HTTP fail counters
  if (current_month > 0 && diag_cum_fail_reset_month != current_month) {
    diag_http_cum_fails = 0;
    diag_cum_fail_reset_month = current_month;
    debugln("[STORE] Monthly cum fail counter reset (New Month detected).");
  }
  diag_http_present_fails++;
  diag_http_cum_fails++;
  snprintf(ui_data[FLD_HTTP_FAILS].bottomRow,
           sizeof(ui_data[FLD_HTTP_FAILS].bottomRow), "P:%d C:%d B:%d",
           diag_http_present_fails, diag_http_cum_fails,
           get_total_backlogs(false));

#if DEBUG == 1
  // v5.72 Core Hardening: Protect debug reads with Mutex Pulse
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
    if (SPIFFS.exists("/unsent.txt")) {
      File file4 = SPIFFS.open("/unsent.txt", FILE_READ);
      if (file4) {
        if (file4.size() > 0) {
          int seekPos = (file4.size() > 500) ? file4.size() - 500 : 0;
          file4.seek(seekPos);
          char tail_buf[512];
          int r = file4.readBytes(tail_buf, sizeof(tail_buf) - 1);
          tail_buf[r] = '\0';
          debugln("   ... [Tail Unsent] ...");
          debug(tail_buf);
        }
        file4.close();
      }
    }
    xSemaphoreGive(fsMutex);
  }
#endif

  portENTER_CRITICAL(&syncMux);
  sync_mode = eHttpStop;
  portEXIT_CRITICAL(&syncMux);
  vTaskDelay(300 / portTICK_PERIOD_MS);
}

/*
 *  SIM Network Registration and Setup
 *  - get_signal_strength();//2024 iter3
 *  - get_network();
 *  - get_registration();
 *  - get_a7672s();
 */
