#include "globals.h"

/*
 * LCD - I2C based SCL,SDA,VCC,GND
 * KEYPAD
 */
char *key_name[7] = {"NOKEY", "CLEAR", "UP", "SET", "LEFT", "DOWN", "RIGHT"};
int calib_initial = 0;

#if USE_NUVOTON_UI == 1
  #ifndef NO_KEY
  #define NO_KEY '\0'
  #endif
  
  void NuvotonLCD::init() {
      // Handled in task setup
  }
  void NuvotonLCD::clear() {
      Serial1.write(0x01);
      vTaskDelay(10 / portTICK_PERIOD_MS);
  }
  void NuvotonLCD::setCursor(uint8_t col, uint8_t row) {
      uint8_t addr = (uint8_t)(row * 64 + col + 128);
      Serial1.write(addr);
      vTaskDelay(5 / portTICK_PERIOD_MS);
  }
  void NuvotonLCD::print(const char* str) {
      if (!str) return;
      size_t len = strlen(str);
      if (len > 0) {
          Serial1.write((const uint8_t*)str, len);
      }
  }
  void NuvotonLCD::print(String str) { print(str.c_str()); }
  void NuvotonLCD::print(char c) {
      if (c >= 0x20 && c <= 0x7E) {
          Serial1.write(c);
      }
  }
  void NuvotonLCD::print(int num) {
      char buf[16];
      itoa(num, buf, 10);
      print(buf);
  }
  void NuvotonLCD::print(float val, int decimals) {
      char buf[16];
      dtostrf(val, 4, decimals, buf);
      print(buf);
  }
  void NuvotonLCD::blink() {
      Serial1.write(0x0F);
  }
  void NuvotonLCD::noBlink() {
      Serial1.write(0x0C);
  }
  void NuvotonLCD::cursor() {
      Serial1.write(0x0E);
  }
  void NuvotonLCD::noCursor() {
      Serial1.write(0x0C);
  }
  void NuvotonLCD::backlight() {
      Serial1.write(0x0C);
  }
  void NuvotonLCD::noBacklight() {
      Serial1.write(0x08);
  }

  char translate_nuvoton_key(char n_key) {
    // Nuvoton UART output → ESP32 internal key action
    // Nuvoton '1' (CLR)   → '1' (CLEAR)
    // Nuvoton '2' (LEFT)  → '4' (LEFT)
    // Nuvoton '3' (UP)    → '2' (UP)
    // Nuvoton '4' (DOWN)  → '5' (DOWN)
    // Nuvoton '5' (RIGHT) → '6' (RIGHT)
    // Nuvoton '6' (SET)   → '3' (SET)  ← also the GPIO27 wakeup key (KEY_5)
    switch(n_key) {
      case '1': return '1'; // CLR   → CLEAR
      case '2': return '4'; // LEFT  → LEFT
      case '3': return '2'; // UP    → UP
      case '4': return '5'; // DOWN  → DOWN
      case '5': return '6'; // RIGHT → RIGHT
      case '6': return '3'; // SET   → SET (also wakeup key via GPIO27)
      default: return '0';
    }
  }
  
  void configure_keypad() {
    rtc_gpio_hold_dis(GPIO_NUM_4);
    rtc_gpio_deinit(GPIO_NUM_4);
    rtc_gpio_hold_dis(GPIO_NUM_32);
    rtc_gpio_deinit(GPIO_NUM_32);
    Serial1.begin(9600, SERIAL_8N1, 14, 4);
  }
#else
  #define ROW_NUM 2    // four rows
  #define COLUMN_NUM 3 // four columns
  char keys[ROW_NUM][COLUMN_NUM] = {{'1', '2', '3'}, {'4', '5', '6'}};
  byte pin_rows[ROW_NUM] = {4, 12};           // R1,R2
  byte pin_column[COLUMN_NUM] = {13, 14, 15}; // C1,C2,C3
  Keypad keypad = Keypad(makeKeymap(keys), pin_rows, pin_column, ROW_NUM, COLUMN_NUM);

  // Keypad timing configuration for better responsiveness
  void configure_keypad() {
    keypad.setDebounceTime(50); // 50ms debounce - prevents false triggers
    keypad.setHoldTime(500);    // 500ms hold time
  }
#endif

/*
 * UI related
 */
extern int cur_fld_no, cur_mode;
int cur_char_no, cur_pos_no, disp_fld_no, cursor_type;

char inpCharSet[2][49] = {"ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ",
                          "0123456789./-,: "};
char key, input_buf[17];

// v7.06: OFFICE SETTINGS. Sending stopped by the office: SET, SET resumes it. Otherwise, what the office changed
// (servers, office address, office numbers): SET, SET puts it back to what is built in. One thing at a time.
static uint8_t office_item_ask = 0;        // 1: "are you sure" is shown
static unsigned long office_item_until = 0; // a result stays on the screen until then
static void office_item_show() {
  static unsigned long read_at = 0;
  static bool changed = false;
  if (office_item_ask || (long)(office_item_until - millis()) > 0) return;
  if (read_at == 0 || millis() - read_at > 3000) {
    changed = office_settings_changed();
    read_at = millis() | 1;
  }
  strcpy(ui_data[FLD_OFFICE].topRow, live_post_muted ? "SENDING STOPPED" : "OFFICE SETTINGS");
  strcpy(ui_data[FLD_OFFICE].bottomRow, live_post_muted ? "SET TO RESUME" : changed ? "CHANGED: SET" : "BUILT-IN");
}
static void office_item_set() {
  static bool resume = false;
  if (!office_item_ask) {
    resume = live_post_muted;
    if (!resume && !office_settings_changed()) return;
    office_item_ask = 1;
    strcpy(ui_data[FLD_OFFICE].topRow, resume ? "RESUME SENDING?" : "USE BUILT-IN?");
    strcpy(ui_data[FLD_OFFICE].bottomRow, "PRESS SET: YES");
    return;
  }
  office_item_ask = 0;
  const char *said;
  if (resume) {
    said = sending_set_stopped(false) ? "SENDING AGAIN" : "FAILED:TRY AGAIN";
    debugln("[UI] Sending resumed on the keypad.");
  } else if (xSemaphoreTake(modemMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {   // a send uses these settings
    said = office_settings_reset() ? "DONE: BUILT-IN" : "FAILED:TRY AGAIN";
    xSemaphoreGive(modemMutex);
  } else {
    said = "BUSY, TRY AGAIN";
  }
  strcpy(ui_data[FLD_OFFICE].topRow, "OFFICE SETTINGS");
  snprintf(ui_data[FLD_OFFICE].bottomRow, 17, "%s", said);
  office_item_until = millis() + 3000;
}

// Returns true if the field should be shown for the current SYSTEM
bool isFieldVisible(int fld_id) {
#if ENABLE_WEBSERVER == 0
  if (fld_id == FLD_WIFI_ENABLE)
    return false;
#endif

  if (fld_id == FLD_ALTITUDE)
    return false;

#if ENABLE_PRESSURE_SENSOR == 1
  if (fld_id == FLD_PRESSURE) {
    if (SYSTEM == 3 || strstr(UNIT, "SPATIKA") != NULL || (SYSTEM == 1 && strstr(UNIT, "KSNDMC_TWS-AP") != NULL))
      return true;
    return false;
  }
#else
  if (fld_id == FLD_PRESSURE)
    return false;
#endif

#if SYSTEM == 0 // TRG ONLY
  if (fld_id == FLD_WIND_DIR || fld_id == FLD_INST_WS || fld_id == FLD_AVG_WS ||
      fld_id == FLD_TEMP || fld_id == FLD_HUMIDITY || fld_id == FLD_PRESSURE ||
      fld_id == FLD_ALTITUDE)
    return false;
#elif SYSTEM == 1 // TWS ONLY (Weather)
  if (fld_id == FLD_RF_ML || fld_id == FLD_RF_CALIB || fld_id == FLD_RF_RES)
    return false;
  // #1: Hide altitude field if BME280 is not installed
  if (fld_id == FLD_ALTITUDE && bmeType == BME_UNKNOWN)
    return false;
#elif SYSTEM == 2 // TWS-RF
  // #1: Hide altitude field if BME280 is not installed
  if (fld_id == FLD_ALTITUDE && bmeType == BME_UNKNOWN)
    return false;
#elif SYSTEM == 3 // TWSRP (TWS-RF + Pressure)
  if (fld_id == FLD_ALTITUDE && bmeType == BME_UNKNOWN)
    return false;
#endif
  return true;
}

// Define timer variables
hw_timer_t *lcd_timer = NULL;

uint64_t get_lcd_timeout_val() {
  bool current_gprs_active = gprs_started || (sync_mode != eSyncModeInitial && sync_mode != eHttpStop && sync_mode != eSMSStop && sync_mode != eExceptionHandled);
  return current_gprs_active ? 180000000ULL : 60000000ULL;
}

unsigned long calib_start_time = 0;

DRAM_ATTR volatile bool lcd_power_cut_pending = false;
// v6.56b: TURN OFF LCD shows "GOING TO SLEEP" until the unit sleeps; if it is still awake after
// LCD_SLEEP_MSG_MS (sleep held back by a slot or a send), the screen is blanked as before.
#define LCD_SLEEP_MSG_MS 60000UL
static volatile unsigned long lcd_sleep_msg_until = 0;

// LCD Timer ISR callback function
void IRAM_ATTR lcdTimer() {
  portENTER_CRITICAL_ISR(&timerMux2);
  lcdkeypad_start = 0; // Set the flag when the timer interrupts
  // Phase 7 Fix: Defer physical 5V rail cut to the thread context to avoid corrupting I2C mid-transaction
  lcd_power_cut_pending = true;
  portEXIT_CRITICAL_ISR(&timerMux2);
}



// v5.60: Central drawing function - differential to eliminate flicker
#if USE_NUVOTON_UI == 0
static bool lcd_cursor_blinking = false; // v7.06: the edit cursor is on
#endif
bool draw_current_page() {
  if (sd_ota_lcd_active) {
    return false; // Skip UI drawing while SD firmware update controls LCD
  }
  if (lcdkeypad_start == 0) {
    return false; // Display powered off/inactive. Do NOT attempt I2C LCD access!
  }
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (cur_mode == eEditOff) {
      char line0[17], line1[17];
      memset(line0, ' ', 16); line0[16] = '\0';
      memset(line1, ' ', 16); line1[16] = '\0';

      // Special handling for legacy fields with dynamic logic
      if (cur_fld_no == FLD_WIFI_ENABLE) {
        strcpy(line0, wifi_active ? "DISABLE WIFI    " : "ENABLE WIFI     ");
        strcpy(line1, wifi_active ? "ACTIVE          " : "PRESS SET       ");
      } else if (cur_fld_no == FLD_LCD_OFF) {
        strcpy(line0, "TURN OFF LCD    ");
        strcpy(line1, "PRESS SET       ");
      } else {
        if (!initial_boot_complete && cur_fld_no == FLD_STATION) {
          strcpy(line0, "INITIALIZING... ");
          strcpy(line1, "PLEASE WAIT...  ");
        } else {
          snprintf(line0, 17, "%-16s", ui_data[cur_fld_no].topRow);
          snprintf(line1, 17, "%-16s", ui_data[cur_fld_no].bottomRow);
        }

        // Blink active manual states so the user knows it hasn't crashed
        portENTER_CRITICAL(&syncMux);
        int mode_snap = sync_mode;
        portEXIT_CRITICAL(&syncMux);

#if USE_NUVOTON_UI == 1
        bool is_pending = (!initial_boot_complete && cur_fld_no == FLD_STATION) ||
                          (pending_manual_status && cur_fld_no == FLD_SEND_STATUS) ||
                          (pending_manual_gps && cur_fld_no == FLD_SEND_GPS) ||
                          (mode_snap == eGPSStart && cur_fld_no == FLD_SEND_GPS) ||
                          (mode_snap == eSMSStart && cur_fld_no == FLD_SEND_STATUS) ||
                          (mode_snap == eStartupGPS && cur_fld_no == FLD_SEND_GPS);
        if (is_pending && (millis() / 500) % 2 == 0) {
          memset(line1, ' ', 16);
          line1[16] = '\0';
        }
#else
        // v7.06 (user, 16 Dec 2026): no blinking here: the second row going blank twice a second looked like a
        // flickering screen while the unit was sending. The dot at the end of the top row shows it is alive.
        (void)mode_snap;
#endif
      }

      // --- LCD Heartbeat (Restore Original Bonus) ---
#if USE_NUVOTON_UI == 0
      static bool heartState = false;
      static unsigned long lastHeartbeat = 0;
      if (millis() - lastHeartbeat > 1000) {
        lastHeartbeat = millis();
        heartState = !heartState;
        line0[15] = heartState ? '.' : ' '; 
      }
#endif

      // Differential Drawing: Only write if something changed
#if USE_NUVOTON_UI == 1
      if (strcmp(line0, present_topRow) != 0) {
        // Top row changed. Must clear to reset cursor.
        lcd.clear(); 
        delay(10);
        lcd.print(line0);
        lcd.setCursor(0, 1);
        lcd.print(line1);
        strcpy(present_topRow, line0);
        strcpy(present_bottomRow, line1);
      } else if (strcmp(line1, present_bottomRow) != 0) {
        // Only bottom row changed. Use 0xC0 directly.
        lcd.setCursor(0, 1);
        lcd.print(line1);
        strcpy(present_bottomRow, line1);
      }
#else
      if (lcd_cursor_blinking) { // v7.06: left on after an edit, it went on blinking on every page
        lcd.noBlink();
        lcd_cursor_blinking = false;
      }
      if (strcmp(line0, present_topRow) != 0) {
        lcd.setCursor(0, 0);
        lcd.print(line0);
        strcpy(present_topRow, line0);
      }
      if (strcmp(line1, present_bottomRow) != 0) {
        lcd.setCursor(0, 1);
        lcd.print(line1);
        strcpy(present_bottomRow, line1);
      }
#endif

    } else if (cur_mode == eEditOn) {
      char line0[17], line1[17];
      snprintf(line0, sizeof(line0), "%-16s", ui_data[cur_fld_no].topRow);
      snprintf(line1, sizeof(line1), "%-16s", input_buf);

#if USE_NUVOTON_UI == 1
      static char last_edit_line0[17] = "";
      static char last_edit_line1[17] = "";
      static int last_cur_pos = -1;
      
      bool redraw_cursor = false;

      if (strcmp(line0, last_edit_line0) != 0) {
          // Top row changed (e.g. entering edit mode). Must clear.
          lcd.clear();
          delay(10);
          lcd.print(line0);
          lcd.setCursor(0, 1);
          lcd.print(line1);
          strcpy(last_edit_line0, line0);
          strcpy(last_edit_line1, line1);
          redraw_cursor = true;
      } else if (strcmp(line1, last_edit_line1) != 0) {
          // Only bottom row changed (e.g. typing a value).
          lcd.setCursor(0, 1);
          lcd.print(line1);
          strcpy(last_edit_line1, line1);
          redraw_cursor = true;
      }
      
      if (redraw_cursor || cur_pos_no != last_cur_pos) {
          lcd.setCursor(cur_pos_no, 1);
          last_cur_pos = cur_pos_no;
      }
      lcd.blink();
#else
      lcd.setCursor(0, 0);
      lcd.print(line0);
      lcd.setCursor(0, 1);
      lcd.print(line1);
      lcd.setCursor(cur_pos_no, 1);
      lcd.blink();
      lcd_cursor_blinking = true;
#endif
      // Invalidate cache for transition back to EditOff
      present_topRow[0] = 0; present_bottomRow[0] = 0;
    }
    xSemaphoreGive(i2cMutex);
    return true;
  }
  return false;
}

// v5.60: Background data refresh - exact original formatting
void refresh_sensor_data() {
  int d, m, y, hr, mi;
  portENTER_CRITICAL(&rtcTimeMux);
  d = current_day; m = current_month; y = current_year;
  hr = current_hour; mi = current_min;
  portEXIT_CRITICAL(&rtcTimeMux);

  // Update static fields
  strcpy(ui_data[FLD_STATION].topRow, "STATION ID");
  const char *lcd_id = station_name;
  if (strlen(station_name) == 6 && strncmp(station_name, "00", 2) == 0 && isDigitStr(station_name)) {
      lcd_id = station_name + 2;
  }
  snprintf(ui_data[FLD_STATION].bottomRow, 17, "%-16s", lcd_id);
  char display_ver[17];
  if (strlen(UNIT_VER) <= 16) {
    strcpy(display_ver, UNIT_VER);
  } else {
    String temp = String(UNIT_VER);
    temp.replace("-DMC-", "-D-");
    temp.replace("-BIH-", "-B-");
    temp.replace("-GEN-", "-G-");
    strncpy(display_ver, temp.c_str(), 16);
    display_ver[16] = '\0';
  }
  snprintf(ui_data[FLD_VERSION].bottomRow, 17, "%-16s", display_ver);
  snprintf(ui_data[FLD_DATE].bottomRow, 17, "%02d-%02d-%04d", d, m, y);
  snprintf(ui_data[FLD_TIME].bottomRow, 17, "%02d:%02d", hr, mi);
  if (strlen(last_logged) == 0) {
    snprintf(ui_data[FLD_LAST_LOGGED].bottomRow, 17, "%-16s", "NA");
  } else {
    snprintf(ui_data[FLD_LAST_LOGGED].bottomRow, 17, "%-16s", last_logged);
  }

  // Dynamic SYS STATUS Top Row Issue reporting with marquee scrolling for issues
#if USE_NUVOTON_UI == 1
  const char* active_issues[20];   // v7.06: was 16, one less than can be true at once
  int issue_count = 0;
  char http_err_buf[17] = "";

  if (live_post_muted) active_issues[issue_count++] = "SENDING STOPPED";   // v7.06
  if (low_bat_mode_active) active_issues[issue_count++] = "LOW BAT MODE";
  if (!diag_rtc_battery_ok) active_issues[issue_count++] = "RTC FAULT";
  // v7.03: below 2.5 V no divider on the pin (not a real LFP reading); GPRS: believed readings only
  if (bat_3v3_val >= GPRS_BAT_MIN_REAL_V && bat_3v3_val < 3.0) active_issues[issue_count++] = "MCU BATTERY LOW";
  if (gprs_bat_low_known(3.6f)) active_issues[issue_count++] = "GPRS BATTERY LOW";
  
  if (solar_val < 2.0) {
    active_issues[issue_count++] = "SOL DISCONNECT";
  } else if (solar_val < 11.0) {
    active_issues[issue_count++] = "SOLAR LOW";
  }

  bool is_charging = (solar_val > li_bat_val + 0.3f && solar_val >= 4.0f);
  if (is_charging) {
    active_issues[issue_count++] = "BAT CHRG";
  } else {
    active_issues[issue_count++] = "BAT NOT CHRG";
  }

  if (diag_consecutive_sim_fails > 0 || strcmp(reg_status, "REG FAIL") == 0) active_issues[issue_count++] = "SIM ERROR";
  if (diag_consecutive_reg_fails > 0) active_issues[issue_count++] = "REG FAIL";
  if (diag_gprs_fails > 0) active_issues[issue_count++] = "GPRS FAIL";
  if (sd_card_ok == 0) active_issues[issue_count++] = "SD CARD ERROR";
  if (strcmp(diag_cdm_status, "FAIL") == 0) active_issues[issue_count++] = "CDM FAULT";
  if (diag_rain_jump) active_issues[issue_count++] = "ESJ (RAIN JUMP)";
  
  if (SYSTEM != 0) {
    if (diag_temp_erv || diag_hum_erv || diag_ws_erv) active_issues[issue_count++] = "ERV (RANGE ERR)";
    if (diag_temp_erz || diag_hum_erz) active_issues[issue_count++] = "ERZ (ZERO ERR)";
    if (diag_temp_cv || diag_hum_cv || diag_ws_cv) active_issues[issue_count++] = "CV (FREEZE ERR)";
    if (bmeType == BME_UNKNOWN && hdcType == HDC_UNKNOWN) active_issues[issue_count++] = "SENSOR ERROR";
  }

  if (diag_http_present_fails > 0) {
    if (strlen(diag_http_fail_reason) > 0 && strcmp(diag_http_fail_reason, "NONE") != 0) {
      snprintf(http_err_buf, 17, "HTTP ERR: %s", diag_http_fail_reason);
    } else {
      snprintf(http_err_buf, 17, "HTTP FAIL: %d", diag_http_present_fails);
    }
    active_issues[issue_count++] = http_err_buf;
  }

  char issue_msg[17] = "SYS STATUS";
  if (issue_count > 0) {
    // Rotate through each issue, showing one in full every 3 seconds.
    // Single issue: displayed statically (no rotation needed).
    // This avoids character-level marquee which causes lcd.clear() blink on Nuvoton.
    static int  issue_idx          = 0;
    static unsigned long last_issue_time = 0;

    if (issue_count == 1) {
      // Only one issue — always show it, no rotation
      issue_idx = 0;
    } else {
      // Multiple issues — rotate every 3 seconds
      if (millis() - last_issue_time > 3000) {
        last_issue_time = millis();
        issue_idx = (issue_idx + 1) % issue_count;
      }
    }

    // Guard against stale index if issue_count suddenly drops
    if (issue_idx >= issue_count) issue_idx = 0;

    snprintf(issue_msg, 17, "%-16s", active_issues[issue_idx]);
  } else {
    // Reset index so it starts from first issue next time
    strncpy(issue_msg, "SYS STATUS", 16);
    issue_msg[16] = '\0';
  }

  snprintf(ui_data[FLD_SYS_STATUS].topRow, 17, "%-16s", issue_msg);
  snprintf(ui_data[FLD_SYS_STATUS].bottomRow, 17, "%-16s", sys_status);
#endif

  // Battery, Solar, 3.3V
  static unsigned long last_bat = 0;
  if (millis() - last_bat > 5000) {
    last_bat = millis();
    li_bat_val = get_calibrated_battery_voltage(); // Phase 8 Fix: eFuse-calibrated ADC + Zener correction
    bat_val = li_bat_val;
    bool is_charging_now = (solar_val > li_bat_val + 0.3f && solar_val >= 4.0f);
    snprintf(ui_data[FLD_BATTERY].bottomRow, 17, "%0.2fV %s", li_bat_val, is_charging_now ? "CHRG" : "NOT CHRG");
    snprintf(ui_data[FLD_SOLAR].bottomRow, 17, "%0.2f V", solar_val);
#if USE_NUVOTON_UI == 1
    snprintf(ui_data[FLD_BATTERY_3V3].bottomRow, 17, "%0.2fV %s", bat_3v3_val, is_charging_now ? "CHRG" : "NOT CHRG");
#endif
  }

  // Live fields
  // v5.76: Protected sensor read (Consistency Fix)
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (cur_fld_no == FLD_TEMP) snprintf(ui_data[FLD_TEMP].bottomRow, 17, "%0.1f", temperature);
    else if (cur_fld_no == FLD_HUMIDITY) snprintf(ui_data[FLD_HUMIDITY].bottomRow, 17, "%0.1f", humidity);
    xSemaphoreGive(i2cMutex);
  }
  
  if (cur_fld_no == FLD_OFFICE) office_item_show();   // v7.06
  if (cur_fld_no == FLD_INST_WS) snprintf(ui_data[FLD_INST_WS].bottomRow, 17, "%0.2f", cur_wind_speed);
  else if (cur_fld_no == FLD_AVG_WS) snprintf(ui_data[FLD_AVG_WS].bottomRow, 17, "%0.2f", cur_avg_wind_speed);
  else if (cur_fld_no == FLD_WIND_DIR) snprintf(ui_data[FLD_WIND_DIR].bottomRow, 17, "%03d", (int)windDir);
  else if (cur_fld_no == FLD_PRESSURE) snprintf(ui_data[FLD_PRESSURE].bottomRow, 17, "%0.1f hPa", pressure);
  else if (cur_fld_no == FLD_RF_RES) {
    snprintf(ui_data[FLD_RF_RES].bottomRow, 17, "%0.2f", RF_RESOLUTION);
  }
  else if (cur_fld_no == FLD_RF_ML) {
    float live_rf = (float)rf_pulses_since_slot() * RF_RESOLUTION; // v6.56 H-1
    snprintf(ui_data[FLD_RF_ML].bottomRow, 17, "%06.2f", live_rf);
  }
  else if (cur_fld_no == FLD_SIM_STATUS) {
    int rssi = signal_strength;
    bool sigValid = (rssi < 0 && rssi > -110 && rssi != SIGNAL_STRENGTH_MISSING_DATA);
    if (strlen(carrier) == 0 || strcmp(carrier, "NA") == 0 || !sigValid) {
      strcpy(ui_data[FLD_SIM_STATUS].topRow, "SIGNAL          ");
      strcpy(ui_data[FLD_SIM_STATUS].bottomRow, "FETCHING...     ");
    } else {
      snprintf(ui_data[FLD_SIM_STATUS].topRow, 17, "SIM:%s", carrier);
      if (rssi > 0) strcpy(ui_data[FLD_SIM_STATUS].bottomRow, "SIGNAL: WEAK    ");
      else snprintf(ui_data[FLD_SIM_STATUS].bottomRow, 17, "%d dBm         ", rssi);
    }
  }
  else if (cur_fld_no == FLD_REGISTRATION) {
    if (strcmp(reg_status, "NA") == 0) strcpy(ui_data[FLD_REGISTRATION].bottomRow, "FETCHING...     ");
    else snprintf(ui_data[FLD_REGISTRATION].bottomRow, 17, "%-16s", reg_status);
  }
  else if (cur_fld_no == FLD_HTTP_FAILS && pcb_clear_state == 0) {
    static unsigned long last_bl = 0;
    static int bl_cur = 0;
    if (millis() - last_bl > 2000) {
      last_bl = millis();
      bl_cur = get_total_backlogs(false);
    }
    snprintf(ui_data[FLD_HTTP_FAILS].bottomRow, 17, "P:%-2d C:%-4d B:%-4d", 
             diag_http_present_fails, diag_http_cum_fails, bl_cur);
  }
  else if (cur_fld_no == FLD_RF_RES && rf_res_edit_state == 0) {
    snprintf(ui_data[FLD_RF_RES].bottomRow, 17, "%.2f", RF_RESOLUTION);
  }
  else if (cur_fld_no == FLD_LOG) {
    if (last_recorded_yy > 0) {
      snprintf(ui_data[FLD_LOG].bottomRow, 17, "%04d%02d%02d %02d:%02d", 
               last_recorded_yy, last_recorded_mm, last_recorded_dd, 
               last_recorded_hr, last_recorded_min);
    } else {
      int p_min = (current_min / 15) * 15;
      snprintf(ui_data[FLD_LOG].bottomRow, 17, "%04d%02d%02d %02d:%02d", 
               current_year, current_month, current_day, current_hour, p_min);
    }
  }
  else if (cur_fld_no == FLD_RF_CALIB) {
    // Show persisted result from calib_text (loaded from /calib.txt on boot).
    // Fallback: if calib_text not yet populated but RTC vars are parsed, rebuild from them.
    // Only show "PRESS SET" if there is genuinely no calibration data at all.
    if (strlen(calib_text) > 0) {
      snprintf(ui_data[FLD_RF_CALIB].bottomRow, 17, "%-16s", calib_text);
    } else if (calib_year > 2000) {
      // calib.txt was parsed but calib_text may not have been copied yet — rebuild it
      snprintf(calib_text, sizeof(calib_text), "%04d-%02d-%02d %s",
               calib_year, calib_month, calib_day,
               (calib_sts == 1 ? "PASS" : "FAIL"));
      snprintf(ui_data[FLD_RF_CALIB].bottomRow, 17, "%-16s", calib_text);
    } else {
      strcpy(ui_data[FLD_RF_CALIB].bottomRow, "PRESS SET       ");
    }
  }
}

void lcdkeypad(void *pvParameters) {
  esp_task_wdt_add(NULL);
  static int calib_mode = 0; // 0=Field, 1=Test
  static char savedWakeupKey = NO_KEY;
  static int delete_confirm_state = 0; // v5.60: For two-step factory reset
  // v7.07: an edit or an "ARE YOU SURE?" left open is forgotten when the field is left or the screen times
  // out: one SET later (or the key that wakes the screen) no longer wipes or saves what was typed before
  auto ui_forget_pending = [&]() {
    if (cur_fld_no == FLD_SD_FW) sd_fw_keypad_reset();
    office_item_ask = 0;
    cur_mode = eEditOff;
    if (rf_res_edit_state) { rf_res_edit_state = 0; strcpy(ui_data[FLD_RF_RES].topRow, "RF RESOLUTION"); }
    if (delete_confirm_state) {
      delete_confirm_state = 0;
      snprintf(ui_data[FLD_DELETE_DATA].topRow, 17, "DELETE DATA?   %c", hw_tag);
      strcpy(ui_data[FLD_DELETE_DATA].bottomRow, "YES?");
    }
    pcb_clear_state = 0;
  };

  configure_keypad();

  lcdkeypad_start = 0;
  calib_flag = 0;
  vTaskDelay(200 / portTICK_PERIOD_MS); // Reduced from 1000ms
  disp_fld_no = -1;
  cur_fld_no = 0;
  input_buf[0] = 0;
  input_buf[16] = 0; 
  show_now = 1;

  { // v7.04: "wired" (always 1) removed
    if (wakeup_reason_is != timer) {
      digitalWrite(32, HIGH); 
      portENTER_CRITICAL(&syncMux);
      lcdkeypad_start = 1;
      portEXIT_CRITICAL(&syncMux);
    } else {
#if USE_NUVOTON_UI == 1
      digitalWrite(32, LOW);
      Serial1.end();
      last_nuvoton_power_off_time = millis();
#else
      digitalWrite(32, LOW);
#endif
      portENTER_CRITICAL(&syncMux);
      lcdkeypad_start = 0;
      portEXIT_CRITICAL(&syncMux);
    }
  }
  vTaskDelay(100 / portTICK_PERIOD_MS);

  // Load Calibration string for UI display
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
  // v7.07: after the flash is mounted (on a power-on this task can start first; it read during a format)
  for (int w = 0; w < 600 && !spiffs_ready; w++) vTaskDelay(100 / portTICK_PERIOD_MS);
  // v5.70: Protect calibration load with fsMutex
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
    if (SPIFFS.exists("/calib.txt")) {
      File f8 = SPIFFS.open("/calib.txt", FILE_READ);
      if (f8) {
        String c = f8.readStringUntil('\n');
        f8.close();
        strncpy(ui_data[FLD_RF_CALIB].bottomRow, c.c_str(), 16);
        ui_data[FLD_RF_CALIB].bottomRow[16] = '\0';
        snprintf(calib_text, sizeof(calib_text), "%s", c.c_str()); // v7.06: a damaged file can hold a longer line

        // v5.61: Parse historical calibration data into RTC variables for SMS/Status reports
        int yr, mo, dy;
        char st[8];
        if (sscanf(calib_text, "%04d-%02d-%02d %7s", &yr, &mo, &dy, st) >= 3) {
          calib_year = yr;
          calib_month = mo;
          calib_day = dy;
          if (strstr(st, "PASS"))
            calib_sts = 1;
          else
            calib_sts = 0;
          debugf("[CALIB] Loaded: %04d-%02d-%02d Status: %d\n", calib_year,
                 calib_month, calib_day, calib_sts);
        }
      }
    }
    xSemaphoreGive(fsMutex);
  } else {
    debugln("[UI] Mutex Timeout: Skipping calib.txt load.");
  }
#endif

  for (;;) {
    esp_task_wdt_reset();

    if (sd_ota_lcd_active) {
      vTaskDelay(100 / portTICK_PERIOD_MS);
      continue;
    }
    // v7.04: a sleep called off after it began may have cleared the screen and turned its light off
    if (lcd_reassert) {
      lcd_reassert = false;
      if (lcdkeypad_start == 1 && xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
#if USE_NUVOTON_UI == 0
        digitalWrite(32, HIGH);
#endif
        lcd.backlight();
        lcd.clear();
        xSemaphoreGive(i2cMutex);
        present_topRow[0] = 0; present_bottomRow[0] = 0;   // redraw the whole page
        show_now = 1;
      }
    }

    // Dynamic LCD Timeout Extension when GPRS status changes
    static bool last_gprs_active_state = false;
    bool current_gprs_active_state = gprs_started || (sync_mode != eSyncModeInitial && sync_mode != eHttpStop && sync_mode != eSMSStop && sync_mode != eExceptionHandled);
    if (lcdkeypad_start == 1 && lcd_timer != NULL) {
      if (current_gprs_active_state && !last_gprs_active_state) {
        timerAlarm(lcd_timer, 180000000ULL, false, 0); // extend to 3 mins
        timerWrite(lcd_timer, 0); // restart count
        debugln("[UI] GPRS task active - extended LCD timeout to 3 mins.");
      } else if (!current_gprs_active_state && last_gprs_active_state) {
        timerAlarm(lcd_timer, 60000000ULL, false, 0); // reset to 1 min
        timerWrite(lcd_timer, 0); // restart count
        debugln("[UI] GPRS task finished - reset LCD timeout to 1 min.");
      }
    }
    last_gprs_active_state = current_gprs_active_state;

#if USE_NUVOTON_UI == 1
    if (lcd_sleep_msg_until && lcdkeypad_start == 0 && (long)(millis() - lcd_sleep_msg_until) >= 0) {
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
        lcd.clear();
        lcd.noBacklight();
        xSemaphoreGive(i2cMutex);
        lcd_sleep_msg_until = 0;
        debugln("[UI] Still awake: 'GOING TO SLEEP' message blanked.");
      }
    }
#endif
    // Phase 7 Fix: Safely execute the deferred LCD power cut with I2C Mutex protection
    if (lcd_power_cut_pending) {
      debugln("[UI] Deferred LCD power cut pending...");
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
#if USE_NUVOTON_UI == 1
        debugln("[UI] Blanking Nuvoton LCD screen (idle)...");
        lcd.clear();
        lcd.noBacklight();
        digitalWrite(32, HIGH); // Maintain power to Nuvoton to prevent cold boot reset
        last_nuvoton_power_off_time = millis();
        debugln("[UI] Nuvoton screen blank complete.");
#else
        digitalWrite(32, LOW); // Turn OFF power to LCD (5V) safely
        // Reset the I2C peripheral purely to re-float the pins and avoid diode drops
        Wire.end();
        Wire.begin(I2C_SDA, I2C_SCL, 100000); // Phase 9 Fix: Force exactly 100kHz for DS1307 stability
        Wire.setTimeOut(I2C_TIMEOUT_MS);
#endif
        xSemaphoreGive(i2cMutex);
        lcd_power_cut_pending = false; // Successfully cleared
      }
      // If we failed to get Mutex, leave lcd_power_cut_pending = true. It will retry next loop!
    }

    if (lcdkeypad_start == 1 && (wifi_active || calib_flag == 1)) {
      timerWrite(lcd_timer, 0);
    }

    if (lcdkeypad_start == 0) {
#if USE_NUVOTON_UI == 1
      char wakeupKey = '\0';
      if (is_physical_button_pressed()) {
        // User pressed physical button (KEY_5 / EXT0 wakeup)
        wakeupKey = '5'; 
        vTaskDelay(200 / portTICK_PERIOD_MS); // Debounce
      } else if (!__atomic_load_n(&sleep_sequence_active, __ATOMIC_ACQUIRE) && Serial1.available()) {
        int c = Serial1.read();
        while (Serial1.available()) Serial1.read(); // Drain duplicate boot/wakeup bytes
        if (c >= '1' && c <= '6') wakeupKey = translate_nuvoton_key((char)c);
      }
      bool verified_press = (wakeupKey != '\0');
      
      if (verified_press) {
         key_press_ms = millis() | 1;   // v7.04: a real key, for the sleep sequence
         wakeup_reason_is = ext0;
         savedWakeupKey = wakeupKey;
         lcd_sleep_msg_until = 0;   // v6.56b: woken again, no pending blank
         debugf("[UI] Verified Key: %c\n", (wakeupKey != '\0' ? wakeupKey : 'P'));
      }
#else
      char wakeupKey = keypad.getKey();
      bool verified_press = (wakeupKey != NO_KEY);
      
      // Hardware Ghosting Check: Only ping LCD expander if LCD 5V power (pin 32) is HIGH.
      // When LCD power is OFF (pin 32 LOW), pinging 0x27/0x3F will always NACK and incorrectly drop real keys.
      if (wakeupKey != NO_KEY && digitalRead(32) == HIGH) {
        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
#ifndef LCD_I2C_ADDR
#define LCD_I2C_ADDR 0x27
#endif
          Wire.beginTransmission(LCD_I2C_ADDR);
          if (Wire.endTransmission() != 0) {
            uint8_t alt_addr = (LCD_I2C_ADDR == 0x27) ? 0x3F : 0x27;
            Wire.beginTransmission(alt_addr);
            if (Wire.endTransmission() != 0) {
              // No ACK from LCD at 0x27 or 0x3F while powered. Ignore ghost key.
              wakeupKey = NO_KEY;
              verified_press = false;
            }
          }
          xSemaphoreGive(i2cMutex);
        }
      }

      if (verified_press) {
         key_press_ms = millis() | 1;   // v7.04: a real key, for the sleep sequence
         wakeup_reason_is = ext0;
         savedWakeupKey = wakeupKey;
         lcd_sleep_msg_until = 0;   // v6.56b: woken again, no pending blank
         debugf("[UI] Verified Key: %c\n", (wakeupKey != NO_KEY ? wakeupKey : 'P'));
      }
#endif
    }

    bool should_activate = (wakeup_reason_is == ext0) || (wakeup_reason_is == 0 && lcd_timer == NULL);

    if (last_lcd_state == 1 && lcdkeypad_start == 0) {
      // Intentionally empty. No longer breaking the I2C peripheral connection.
    }
    last_lcd_state = lcdkeypad_start;

    if (should_activate) {
      if (lcdkeypad_start == 0 || lcd_timer == NULL) {
        lcdkeypad_start = 1; // v5.77: Claim UI priority immediately before power-up delays
        digitalWrite(32, HIGH);
        vTaskDelay(200 / portTICK_PERIOD_MS); // Reduced from 1000ms since LCD was powered early at boot
        ui_forget_pending();   // v7.07: before the field changes (SD FW is reset on its own field)
        cur_fld_no = 0; // v5.60: Ensure we always start at Station ID on wakeup

        if (lcd_timer == NULL) {
          lcd_timer = timerBegin(1000000);
          if (lcd_timer) timerAttachInterrupt(lcd_timer, &lcdTimer);
        }
        
        #if USE_NUVOTON_UI == 0
        pinMode(4, INPUT_PULLUP);
        pinMode(12, INPUT_PULLUP);
        pinMode(13, OUTPUT);
        pinMode(14, OUTPUT);
        pinMode(15, OUTPUT);
#endif

        if (lcd_timer) {
          timerAlarm(lcd_timer, get_lcd_timeout_val(), false, 0); // Dynamic timeout default
          timerWrite(lcd_timer, 0);
        }
        // cur_fld_no = 0 already handled in wakeup block
        vTaskDelay(100 / portTICK_PERIOD_MS); // Reduced from 200ms

        // v5.85: Increased timeout to 3s and added retry logic to prevent LCD activation failures 
        // when RTC or Temp/Hum tasks are busy on the I2C bus.
#if USE_NUVOTON_UI == 1
        Serial1.begin(9600, SERIAL_8N1, 14, 4);

        vTaskDelay(600 / portTICK_PERIOD_MS); // Allow Nuvoton MCU boot & internal splash stabilization
        while (Serial1.available()) Serial1.read(); // Clear boot noise
        lcd.backlight();
        lcd.clear();
        vTaskDelay(50 / portTICK_PERIOD_MS);
        lcd.print("INITIALIZING.");
        lcd.setCursor(0, 1);
        lcd.print("PLEASE WAIT...  ");
        for (int dot = 0; dot < 3; dot++) {
          vTaskDelay(300 / portTICK_PERIOD_MS);
          esp_task_wdt_reset();
          lcd.setCursor(12 + dot, 0);
          lcd.print(".");
        }
        while (Serial1.available()) Serial1.read(); // Drain any key taps during splash
        present_topRow[0] = 0; present_bottomRow[0] = 0; // Invalidate display cache for next redraw
        show_now = 1;
#else
        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
#ifndef LCD_I2C_ADDR
#define LCD_I2C_ADDR 0x27
#endif
          uint8_t target_addr = LCD_I2C_ADDR;
          Wire.beginTransmission(target_addr);
          if (Wire.endTransmission() != 0) {
            uint8_t alt_addr = (target_addr == 0x27) ? 0x3F : 0x27;
            Wire.beginTransmission(alt_addr);
            if (Wire.endTransmission() == 0) {
              target_addr = alt_addr;
            }
          }
          lcd = LiquidCrystal_I2C(target_addr, 16, 2);
          lcd.init();
          lcd.display();
          lcd.backlight();
          lcd.clear();
          lcd.noCursor();
          lcd.noBlink();
          present_topRow[0] = 0; present_bottomRow[0] = 0; // Invalidate display cache to force full redraw
          show_now = 1;
          xSemaphoreGive(i2cMutex);
        } else {
          debugln("[UI] I2C Mutex Timeout on LCD Init - Will retry render on next pass...");
          show_now = 1;
        }
#endif
      } else {
        timerWrite(lcd_timer, 0);
        timerAlarm(lcd_timer, get_lcd_timeout_val(), false, 0); // Dynamic timeout
      }
      wakeup_reason_is = timer;
    }

    if (lcdkeypad_start == 1) {
      // Background Data Preparation
      if (calib_flag == 1) {
        // Calibration Running logic
        if (millis() - calib_start_time > 300000) { // 5 min timeout
          calib_flag = 2; // Auto stop
        }
        static int last_calib_cnt = -1;
        static unsigned long last_calib_render = 0;
        int cur_cnt = (int)calib_count.val;
        if (cur_cnt != last_calib_cnt || (millis() - last_calib_render > 300)) {
          last_calib_cnt = cur_cnt;
          last_calib_render = millis();
          float live_c_rf = (float)cur_cnt * RF_RESOLUTION;
          if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (!calib_header_drawn) {
              lcd.clear();
              vTaskDelay(5 / portTICK_PERIOD_MS);
              lcd.setCursor(0, 0);
              lcd.print("Count     RF(mm)");
              calib_header_drawn = 1;
            }
            lcd.setCursor(0, 1);
            char b[17];
            snprintf(b, 17, "%-5d     %-6.2f", cur_cnt, live_c_rf);
            lcd.print(b);
            xSemaphoreGive(i2cMutex);
          }
        }
      } else if (calib_flag == 2) {
        // Calibration Result logic
        calib_mode_flag.val = 0; 
        calib_flag = 0;
        int count = calib_count.val;
        bool pass = (count == 10);
        snprintf(calib_text, sizeof(calib_text), "%04d-%02d-%02d %s", 
                 current_year, current_month, current_day, (pass ? "PASS" : "FAIL"));
        
        // v5.61: Update global status variables immediately (Survive Sleep for SMS/Health)
        calib_sts = pass ? 1 : 0;
        calib_year = current_year;
        calib_month = current_month;
        calib_day = current_day;

        // v5.70: Protect calibration save with fsMutex
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
          File f = SPIFFS.open("/calib.txt", FILE_WRITE);
          if (f) { f.print(calib_text); f.close(); }
          xSemaphoreGive(fsMutex);
        }

        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
          lcd.clear();
          lcd.setCursor(0, 0);
          lcd.print("FIELD CALIB:");
          lcd.setCursor(0, 1);
          lcd.print(calib_text);
          xSemaphoreGive(i2cMutex);
          
          // Persistence: Store in UI data so it stays after navigation
          strncpy(ui_data[FLD_RF_CALIB].bottomRow, calib_text, 16);
          ui_data[FLD_RF_CALIB].bottomRow[16] = '\0';
          
          vTaskDelay(3000 / portTICK_PERIOD_MS);
          present_topRow[0] = 0; present_bottomRow[0] = 0;
          show_now = 1;
        }
      } else {
        // Periodic Refresh
        static unsigned long refresh_timer = 0;
        if (show_now || (millis() - refresh_timer > 500)) {
          refresh_timer = millis();
          refresh_sensor_data();
          draw_current_page();
          show_now = 0;
        }
      }

      // --- KEYPAD PROCESSING ---
#if USE_NUVOTON_UI == 1
      #ifndef NO_KEY
      #define NO_KEY '\0'
      #endif
      key = NO_KEY;
      if (!__atomic_load_n(&sleep_sequence_active, __ATOMIC_ACQUIRE) && Serial1.available()) {
        int c = Serial1.read();
        if (c >= '1' && c <= '6') {
          key = translate_nuvoton_key((char)c);
        }
      }
      if (key == NO_KEY && savedWakeupKey != NO_KEY) {
        key = savedWakeupKey;
        savedWakeupKey = NO_KEY;
      }
#else
      key = keypad.getKey();
      if (key == NO_KEY && savedWakeupKey != NO_KEY) {
        key = savedWakeupKey;
        savedWakeupKey = NO_KEY;
      }
#endif

      static unsigned long last_key_press_time = 0;
      if (key != NO_KEY) {
        if (millis() - last_key_press_time < 90) {
          key = NO_KEY; // Refractory lockout: filter duplicate UART frames & contact bounce within 90ms
        } else {
          last_key_press_time = millis();
#if USE_NUVOTON_UI == 1
          while (Serial1.available()) Serial1.read(); // Clear trailing duplicate UART bytes from multi-tap
#endif
        }
      }

      if (key != NO_KEY) {
        initial_boot_complete = true;
        extern unsigned long last_key_time;
        last_key_time = millis();
        key_press_ms = millis() | 1;   // v7.04: a real key, for the sleep sequence
        if (lcd_timer) {
          timerWrite(lcd_timer, 0);
          timerAlarm(lcd_timer, get_lcd_timeout_val(), false, 0);
        }

        int i = (int)key - 48;
        if (i < 0 || i > 6) i = 0;

        int len = 0;
        if (ui_data[cur_fld_no].fieldType == eNumeric || ui_data[cur_fld_no].fieldType == eAlphaNum) {
          len = strlen(inpCharSet[ui_data[cur_fld_no].fieldType]);
        }

        switch (i) {
        case 1: // CLEAR
          if (cur_fld_no == FLD_SD_FW) sd_fw_keypad_reset();   // v7.01
          if (cur_fld_no == FLD_OFFICE) { office_item_ask = 0; show_now = 1; }   // v7.06
          if (cur_mode == eEditOn) {
            if (cur_fld_no == FLD_RF_RES) {
              rf_res_edit_state = 0;
              strcpy(ui_data[FLD_RF_RES].topRow, "RF RESOLUTION");
            } else if (cur_fld_no == FLD_DELETE_DATA) {
              snprintf(ui_data[FLD_DELETE_DATA].topRow, 17, "DELETE DATA?   %c", hw_tag);
            }
            cur_mode = eEditOff;
            show_now = 1;
          } else if (pcb_clear_state == 1) {
            pcb_clear_state = 0;
            show_now = 1;
          } else if (calib_flag == 1) {
            calib_flag = 0;
            calib_mode_flag.val = 0;
            show_now = 1;
          } else if (delete_confirm_state == 1) {
            delete_confirm_state = 0;
            snprintf(ui_data[FLD_DELETE_DATA].topRow, 17, "DELETE DATA?   %c", hw_tag);
            show_now = 1;
          } else if (rf_res_edit_state > 0) {
            rf_res_edit_state = 0;
            strcpy(ui_data[FLD_RF_RES].topRow, "RF RESOLUTION");
            cur_mode = eEditOff;
            show_now = 1;
          }
          break;

        case 2: // UP
          if (cur_mode == eEditOn) {
            cur_char_no = (cur_char_no + 1 + len) % len;
            if (cur_pos_no < 16) input_buf[cur_pos_no] = inpCharSet[ui_data[cur_fld_no].fieldType][cur_char_no];
          } else {
            ui_forget_pending();   // v7.07 (v7.01 SD FW, v7.06 OFFICE SETTINGS): leaving a field changes nothing
            int start_fld = cur_fld_no;
            do {
              cur_fld_no = (cur_fld_no + 1) % FLD_COUNT;
            } while (!isFieldVisible(cur_fld_no) && cur_fld_no != start_fld);

            if (cur_fld_no == FLD_LOG && last_recorded_yy > 0) {
               snprintf(ui_data[FLD_LOG].bottomRow, 17, "%04d%02d%02d %02d:%02d", 
                        last_recorded_yy, last_recorded_mm, last_recorded_dd, 
                        last_recorded_hr, last_recorded_min);
            }
          }
          show_now = 1;
          break;

        case 3: // SET
          if (cur_fld_no == FLD_WIFI_ENABLE) {
#if ENABLE_WEBSERVER == 1
            if (!wifi_active) {
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                lcd.clear(); lcd.print("WIFI STARTING...");
                xSemaphoreGive(i2cMutex);
              }
              set_sys_status("WIFI ACTIVE");
              // v5.79: Hardened WiFi startup sequence
              setCpuFrequencyMhz(160); // Set frequency BEFORE task starts on Core 0
              xTaskCreatePinnedToCore(webServer, "webServerTask", 8192, NULL, 2, &webServer_h, 0); // Pin to Core 0
            } else {
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                lcd.clear(); lcd.print("WIFI STOPPING...");
                xSemaphoreGive(i2cMutex);
              }
              // Signal graceful Watchdog teardown; webServerTask murders itself safely
              wifi_active = false; 
              set_sys_status("IDLE");
            }
            vTaskDelay(2000 / portTICK_PERIOD_MS);
            present_topRow[0] = 0; present_bottomRow[0] = 0;
            show_now = 1;
#else
            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
              lcd.clear(); lcd.print("WIFI DISABLED");
              xSemaphoreGive(i2cMutex);
            }
            vTaskDelay(1500 / portTICK_PERIOD_MS);
            present_topRow[0] = 0; present_bottomRow[0] = 0;
            show_now = 1;
#endif
          } else if (cur_fld_no == FLD_LCD_OFF) {
            debugln("[UI] TURN OFF LCD selected and SET pressed. Cutting Nuvoton power...");
            lcdkeypad_start = 0; 
#if USE_NUVOTON_UI == 1
            // v6.56b: the unit sleeps only when the modem has finished (up to ~30 s): say so on the
            // screen instead of leaving a lit blank screen. Sleep blanks it; so does lcd_sleep_msg_until.
            {
              portENTER_CRITICAL(&syncMux);
              const bool modem_busy = gprs_started || __atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE) ||
                                      (sync_mode != eHttpStop && sync_mode != eSMSStop &&
                                       sync_mode != eExceptionHandled && sync_mode != eSyncModeInitial);
              portEXIT_CRITICAL(&syncMux);
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                lcd.clear();
                lcd.setCursor(0, 0);
                lcd.print("GOING TO SLEEP  ");
                lcd.setCursor(0, 1);
                lcd.print(modem_busy ? "MODEM OFF..WAIT " : "PLEASE WAIT...  ");
                xSemaphoreGive(i2cMutex);
              }
              unsigned long until = millis() + LCD_SLEEP_MSG_MS;
              lcd_sleep_msg_until = until ? until : 1;
            }
            digitalWrite(32, HIGH);
            last_nuvoton_power_off_time = millis();
            debugln("[UI] Nuvoton: 'GOING TO SLEEP' shown until sleep.");
#else
            lcd_power_cut_pending = true;   // v7.07: was a direct cut: no bus lock, no I2C reset (RTC reads failed)
#endif
          } else if (cur_fld_no == FLD_OFFICE) {   // v7.06
            office_item_set();
            show_now = 1;
          } else if (cur_fld_no == FLD_SEND_STATUS) {
            portENTER_CRITICAL(&syncMux);
            if (sync_mode == eSyncModeInitial || sync_mode == eSMSStop || sync_mode == eHttpStop || sync_mode == eExceptionHandled) {
              send_status = 1; sync_mode = eSMSStart;
              portEXIT_CRITICAL(&syncMux);
              strcpy(ui_data[FLD_SEND_STATUS].bottomRow, "SENDING STATUS..");
              show_now = 1;
            } else {
              send_status = 1;
              pending_manual_status = true;
              portEXIT_CRITICAL(&syncMux);
              strcpy(ui_data[FLD_SEND_STATUS].bottomRow, "PLEASE WAIT..  ");
              show_now = 1;
            }
          } else if (cur_fld_no == FLD_SEND_GPS) {
            portENTER_CRITICAL(&syncMux);
            if (sync_mode == eSyncModeInitial || sync_mode == eSMSStop || sync_mode == eHttpStop || sync_mode == eExceptionHandled) {
              sync_mode = eGPSStart;
              portEXIT_CRITICAL(&syncMux);
              strcpy(ui_data[FLD_SEND_GPS].bottomRow, "SENDING...     ");
            } else {
              pending_manual_gps = true;
              portEXIT_CRITICAL(&syncMux);
              strcpy(ui_data[FLD_SEND_GPS].bottomRow, "PLEASE WAIT..  ");
            }
          } else if (cur_fld_no == FLD_HTTP_FAILS) {
            if (pcb_clear_state == 0) {
              pcb_clear_state = 1;
              strcpy(ui_data[FLD_HTTP_FAILS].bottomRow, "CLEAR BACKLOG? ");
            } else {
              // WIPE BACKLOG
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                 lcd.clear(); lcd.print("Wiping Backlog");
                 xSemaphoreGive(i2cMutex); // Safely release immediately
                 
                 // v5.70: Protect backlog wipe with fsMutex
                 bool wiped = false;   // v7.07: "BACKLOG CLEARED" was shown when the file lock was busy
                 if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                    debugln("[LCD] User confirmed CLEAR BACKLOG.");
                    backlog_wipe_locked(); // v7.04 (removes the backlog, its pointer files and ftpunsent.txt)
                    xSemaphoreGive(fsMutex);
                    wiped = true;
                 }
                 if (wiped) { diag_http_present_fails = 0; diag_http_cum_fails = 0; }
                 pcb_clear_state = 0; 
                 get_total_backlogs(true); // v5.85: Force UI refresh of backlog count immediately
                 
                 vTaskDelay(1000 / portTICK_PERIOD_MS);
                 
                 if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                    lcd.clear(); lcd.print(wiped ? "BACKLOG CLEARED" : "BUSY: TRY AGAIN");
                    vTaskDelay(1000 / portTICK_PERIOD_MS); // allow humans to read it
                    xSemaphoreGive(i2cMutex);
                 }
              } else {
                 debugln("[LCD] ERROR: Failed to acquire i2cMutex for CLEAR BACKLOG!");
                 pcb_clear_state = 0;
                 strcpy(ui_data[FLD_HTTP_FAILS].bottomRow, "MUTEX TIMEOUT  ");
              }
              present_topRow[0] = 0; present_bottomRow[0] = 0;
            }
          } else if (cur_fld_no == FLD_RF_CALIB) {
            if (calib_flag == 0) {
              calib_start_time = millis();
              calib_count.val = 0; calib_mode_flag.val = 1; calib_flag = 1;
              calib_header_drawn = 0;
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                lcd.clear(); xSemaphoreGive(i2cMutex);
              }
            } else if (calib_flag == 1) {
              calib_flag = 2; // Stop
            }
          } else if (cur_fld_no == FLD_RF_RES) {
            if (rf_res_edit_state == 0) {
              rf_res_edit_state = 1; // Password entry mode
              strcpy(ui_data[FLD_RF_RES].topRow, "ENTER PASSWORD");
              strcpy(input_buf, "    ");
              cur_mode = eEditOn; cur_pos_no = 0; cur_char_no = 0;
            } else if (rf_res_edit_state == 1) {
              if (strcmp(input_buf, "2000") == 0) {
                rf_res_edit_state = 2; // Value entry mode
                strcpy(ui_data[FLD_RF_RES].topRow, "EDIT RF RES");
                snprintf(input_buf, 17, "%.2f", RF_RESOLUTION);
                cur_pos_no = 0; cur_char_no = 0;
              } else {
                rf_res_edit_state = 0;
                strcpy(ui_data[FLD_RF_RES].topRow, "RF RESOLUTION");
                cur_mode = eEditOff;
              }
            } else if (rf_res_edit_state == 2) {
              // v5.88 Fix: Use tolerance-based comparison instead of exact float equality.
              // atof() returns double; converting to float can cause a bit-mismatch with
              // 0.25f/0.50f literals even though both are exactly representable in IEEE 754.
              // fabs() check is immune to this truncation issue.
              float new_res = (float)atof(input_buf);
              bool valid_res = (fabsf(new_res - 0.25f) < 0.01f) || (fabsf(new_res - 0.50f) < 0.01f);
              const bool same_res = valid_res && fabsf(((fabsf(new_res - 0.25f) < 0.01f) ? 0.25f : 0.50f) - RF_RESOLUTION) < 0.01f;
              if (same_res) {   // v7.07: the value it has: nothing written, nothing wiped
                debugln("[RF_RES] Same resolution: nothing changed.");
                valid_res = false;
              } else if (valid_res) {
                // Snap to exact value to avoid any residual imprecision
                new_res = (fabsf(new_res - 0.25f) < 0.01f) ? 0.25f : 0.50f;
                RF_RESOLUTION = new_res;
                debugf("[RF_RES] Applying new resolution: %.2f\n", new_res);
                // Save to SPIFFS
                if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                  File f = SPIFFS.open("/rf_res.txt", FILE_WRITE);
                  if (f) { f.print(new_res, 2); f.close(); debugln("[RF_RES] Saved to SPIFFS"); }
                  else { debugln("[RF_RES] ERROR: Failed to open rf_res.txt for writing!"); }
                  xSemaphoreGive(fsMutex);
                } else {
                  debugln("[RF_RES] ERROR: fsMutex timeout during save!");
                }
                // Also save to NVS as a bulletproof backup
                Preferences rfPrefs;
                rfPrefs.begin("sys-config", false);
                rfPrefs.putFloat("rf_res", new_res);
                rfPrefs.end();
                debugln("[RF_RES] Saved to NVS");
              } else {
                debugf("[RF_RES] Rejected invalid input: '%s' (parsed: %.4f)\n", input_buf, new_res);
              }
              // Wipe + reboot: only run if value was valid
              // v7.07: the wipe and restart no longer need the LCD lock (without it the new resolution stayed
              // with the old resolution's records, and no restart)
              if (valid_res) {
                 if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
                   lcd.clear(); lcd.print("RES CHANGED!");
                   vTaskDelay(1000/portTICK_PERIOD_MS);
                   lcd.clear(); lcd.print("WIPING DATA...");
                   xSemaphoreGive(i2cMutex); // Release before doing massive flash wipes
                 }
                 
                 // v5.70: Protect factory wipe with fsMutex
                 if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
                    debugln("[LCD] Resolution changed. Factory wiping SPIFFS...");
                    day_cum_wipe(); // v7.02: the day's records are wiped on purpose: its total starts at 0
                    backlog_wipe_locked(); // v7.04
                    spiffs_wipe_locked(spiffs_keep_identity); // v7.04: collect, then delete (all of it)
                    xSemaphoreGive(fsMutex);
                 }
                 
                 if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                    lcd.clear(); lcd.print("DONE! REBOOTING");
                    xSemaphoreGive(i2cMutex);
                 }
                 debugln("[LCD] Wipe complete. Rebooting...");
                 vTaskDelay(2000 / portTICK_PERIOD_MS);
                 slot_done_save();    // v7.06
                 fault_guard_asked(); // v7.06: asked for, not a fault
                 ESP.restart();
              }
            }
          } else if (cur_fld_no == FLD_DELETE_DATA) {
            if (delete_confirm_state == 0) {
              delete_confirm_state = 1;
              snprintf(ui_data[FLD_DELETE_DATA].topRow, 17, "ARE YOU SURE?  %c", hw_tag);
              strcpy(ui_data[FLD_DELETE_DATA].bottomRow, "PRESS SET: YES");
              debugln("[LCD] User selected DELETE_DATA. Awaiting confirmation...");
            } else {
              debugln("[LCD] User confirmed Factory Reset via Keypad! Initiating...");
              // Perform deletion
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
                 lcd.clear(); 
                 if (hw_tag == '!') {
                    lcd.print("Repairing FS...");
                    debugln("[LCD] HW Tag is '!', triggered FULL FORMAT (REPAIR)...");
                 } else {
                    lcd.print("Deleting...");
                    debugln("[LCD] Factory Reset (Healthy FS). Wiping local logs...");
                 }
                 xSemaphoreGive(i2cMutex); 
                 
                 // v5.70: Protect manual wipe with fsMutex
                 if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) == pdTRUE) {
                    if (hw_tag == '!') {
                       // v5.75 Golden: Hard repair — formats the underlying SPIFFS
                       SPIFFS.format(); // v5.75 Golden: Guaranteed re-init
                       SPIFFS.begin(true, "/spiffs", 10, "spiffs"); 
                       debugln("[LCD] SPIFFS REPAIR COMPLETE. System reboot required.");
                    } else {
                       // Standard File Wipe
                       day_cum_wipe(); // v7.02: DELETE DATA: the day's total starts at 0
                       backlog_wipe_locked(); // v7.04
                       spiffs_wipe_locked(spiffs_keep_identity); // v7.04: collect, then delete (all of it)
                       debugln("[LCD] LOG WIPE COMPLETE. System reboot required.");
                    }
                    xSemaphoreGive(fsMutex);
                 }
                 
                 if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                    lcd.clear(); lcd.print("DONE! REBOOTING");
                    xSemaphoreGive(i2cMutex);
                 }
                 vTaskDelay(2000 / portTICK_PERIOD_MS);
                 slot_done_save();    // v7.06
                 fault_guard_asked(); // v7.06: asked for, not a fault
                 ESP.restart();
              } else {
                 debugln("[LCD] ERROR: Failed to acquire i2cMutex during DELETE_DATA!");
                 delete_confirm_state = 0;
                 snprintf(ui_data[FLD_DELETE_DATA].topRow, 17, "DELETE DATA?   %c", hw_tag);
                 strcpy(ui_data[FLD_DELETE_DATA].bottomRow, "MUTEX TIMEOUT");
              }
            }
          } else if (cur_fld_no == FLD_SD_FW) {
            // v7.01: firmware from the SD card, only from here (sd_fw_update.ino). 1st SET reads the card,
            // 2nd SET installs what it showed.
            sd_fw_keypad_set();
            present_topRow[0] = 0; present_bottomRow[0] = 0;
            show_now = 1;
          } else if (cur_fld_no == FLD_SD_COPY) {
            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
              lcd.clear(); lcd.print("COPYING TO SD...");
              xSemaphoreGive(i2cMutex); // Release lock BEFORE massive file copy sequence

              // v5.89: [FIXED DEADLOCK] copyFilesFromSPIFFSToSD handles its own internal locking in two phases.
              // Taking it here caused a nested lock timeout              
              debugln("[LCD] User initiated bulk copy from SPIFFS to SD Card...");
              bool copy_ok = copyFilesFromSPIFFSToSD("/"); 
              
              if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
                 if (copy_ok) {
                    lcd.clear(); lcd.print("SD COPY DONE");
                    vTaskDelay(2000 / portTICK_PERIOD_MS);
                 } else {
                    lcd.clear(); lcd.print("SD COPY FAIL");
                    vTaskDelay(3000 / portTICK_PERIOD_MS);
                 }
                 present_topRow[0] = 0; present_bottomRow[0] = 0;
                 xSemaphoreGive(i2cMutex);
              }
              show_now = 1;
            } else {
              debugln("[LCD] ERROR: Failed to acquire i2cMutex for SD Copy!");
            }
          } else if (cur_fld_no == FLD_LOG) {
             if (cur_mode == eEditOff) {
                cur_mode = eEditOn;
                strcpy(input_buf, ui_data[FLD_LOG].bottomRow);
                cur_pos_no = 0; cur_char_no = 0;
             } else {
                if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                   lcd.clear(); lcd.setCursor(0, 0); lcd.print("SEARCHING...");
                   xSemaphoreGive(i2cMutex);
                }

                char dt[17]; strcpy(dt, input_buf);
                int yr = atoi(String(dt).substring(0,4).c_str());
                int mo = atoi(String(dt).substring(4,6).c_str());
                int dy = atoi(String(dt).substring(6,8).c_str());
                int hr = atoi(String(dt).substring(9,11).c_str());
                int mn = atoi(String(dt).substring(12,14).c_str());
                int sNo = (hr * 4 + mn / 15 + 61) % 96;

                if (sNo <= 60) {
                   int daysInMonth[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
                   if ((yr%4==0 && yr%100!=0) || (yr%400==0)) daysInMonth[2]=29;
                   dy++; 
                   if (mo >= 1 && mo <= 12 && dy > daysInMonth[mo]) { dy=1; mo++; if(mo>12){mo=1; yr++;} }
                }

                char fn[50]; snprintf(fn, 50, "/%s_%04d%02d%02d.txt", station_name, yr, mo, dy);
                
                if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                   lcd.clear(); lcd.setCursor(0, 0); lcd.print("SCANNING...");
                   xSemaphoreGive(i2cMutex);
                }                

                // v5.70: DEADLOCK PREVENTION - Release i2cMutex BEFORE taking fsMutex (Issue 32 Cleanup)
                if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                    // Fallback check for legacy/normalized prefix mismatch (v5.56 standard)
                    if (!SPIFFS.exists(fn)) {
                       char fallback[50];
                       if (strlen(station_name) == 4 && isDigitStr(station_name)) {
                          snprintf(fallback, sizeof(fallback), "/00%s_%04d%02d%02d.txt", station_name, yr, mo, dy);
                       } else if (strlen(station_name) == 6 && strncmp(station_name, "00", 2) == 0) {
                          snprintf(fallback, sizeof(fallback), "/%s_%04d%02d%02d.txt", station_name + 2, yr, mo, dy);
                       } else {
                          strcpy(fallback, "");
                       }
                       if (strlen(fallback) > 0 && SPIFFS.exists(fallback)) {
                          strcpy(fn, fallback);
                       }
                    }

                    if (SPIFFS.exists(fn)) {
                      File f = SPIFFS.open(fn, FILE_READ);
                      bool found = false;
                      char line[160] = "";
                      while(f && f.available()) {
                         String l = f.readStringUntil('\n');
                         if (l.substring(0,2).toInt() == sNo) { snprintf(line, sizeof(line), "%s", l.c_str()); found = true; break; } // v7.06: a merged line can be longer
                      }
                      if (f) f.close();
                      // v7.06: given back before the result is shown (5 s): held, a slot starting just then
                      // could not read its day file and lost its record and rain
                      xSemaphoreGive(fsMutex);

                      if (found) {
                         float tf=0, hf=0, af=0, rf=0; int wf=0;
                         if (SYSTEM == 0) {
                            float irf = 0, crf = 0; sscanf(line, "%*d,%*[^,],%*[^,],%f,%f", &irf, &crf);
                            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                               lcd.clear();
                               lcd.setCursor(0,0); lcd.print("CUM_RF:"); lcd.setCursor(0,1); lcd.print(crf,2);
                               xSemaphoreGive(i2cMutex);
                            }
                         } else if (SYSTEM == 1) {
                            sscanf(line, "%*d,%*[^,],%*[^,],%f,%f,%f,%d", &tf, &hf, &af, &wf);
                            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                               lcd.clear();
                               lcd.setCursor(0,0); char b1[17]; snprintf(b1,17,"T:%-4.1f H:%-4.1f",tf,hf); lcd.print(b1);
                               lcd.setCursor(0,1); char b2[17]; snprintf(b2,17,"AWS:%-4.1f WD:%-d",af,wf); lcd.print(b2);
                               xSemaphoreGive(i2cMutex);
                            }
                         } else if (SYSTEM == 2) {
                            sscanf(line, "%*d,%*[^,],%*[^,],%f,%f,%f,%f,%d", &rf, &tf, &hf, &af, &wf);
                            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                               lcd.clear();
                               lcd.setCursor(0,0); char b1[17]; snprintf(b1,17,"R:%-3.1f T:%-4.1f",rf,tf); lcd.print(b1);
                               lcd.setCursor(0,1); char b2[17]; snprintf(b2,17,"H:%-2.0f AWS:%-4.1f",hf,af); lcd.print(b2);
                               xSemaphoreGive(i2cMutex);
                            }
                         } else if (SYSTEM == 3) {
                            float pf = 0.0;
                            sscanf(line, "%*d,%*[^,],%*[^,],%f,%f,%f,%f,%d,%f", &rf, &tf, &hf, &af, &wf, &pf);
                            if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                               lcd.clear();
                               lcd.setCursor(0,0); char b1[17]; snprintf(b1,17,"R:%-3.1f T:%-4.1f",rf,tf); lcd.print(b1);
                               lcd.setCursor(0,1); char b2[17]; snprintf(b2,17,"H:%-2.0f P:%-5.1f",hf,pf); lcd.print(b2);
                               xSemaphoreGive(i2cMutex);
                            }
                         }
                         vTaskDelay(5000 / portTICK_PERIOD_MS);
                      } else { 
                        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                            lcd.clear(); lcd.print("NOT IN FILE"); xSemaphoreGive(i2cMutex);
                        }
                        vTaskDelay(2000/portTICK_PERIOD_MS); 
                      }
                    } else { 
                       xSemaphoreGive(fsMutex); // v7.06
                       if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
                          lcd.clear(); lcd.print("FILE NOT FOUND"); xSemaphoreGive(i2cMutex);
                       }
                       vTaskDelay(2000/portTICK_PERIOD_MS); 
                    }
                } else {
                   debugln("[UI] Mutex Timeout: Skipping search.");
                }
                present_topRow[0] = 0; present_bottomRow[0] = 0;
                cur_mode = eEditOff;
             }
          } else {
             // Generic Edit
             if (cur_mode == eEditOff) {
                if (ui_data[cur_fld_no].fieldType != eDisplayOnly && ui_data[cur_fld_no].fieldType != eLive) {
                   cur_mode = eEditOn;
                   if (cur_fld_no == FLD_STATION) {
                      // v5.78 Hardening: Reverted to v5.74 "Blank Slate" behavior. 
                      // Field is cleared on entry to ensure intentional ID assignment.
                      memset(input_buf, ' ', 16);
                      input_buf[16] = '\0';
                   } else {
                      strcpy(input_buf, ui_data[cur_fld_no].bottomRow);
                   }
                   cur_pos_no = 0; cur_char_no = 0;
                }
             } else {
                if (cur_fld_no == FLD_STATION) {
                    String trimmed = String(input_buf);
                    trimmed.trim();

                    // Fallback: If user accidentally hit SET on a completely blank screen
                    if (trimmed.length() == 0) {
                        trimmed = String(station_name);
                    }

                    // v5.77 Hardened [UI-PAD]: Correct Padding Hierarchy
                    if (trimmed.length() == 4 && isDigitStr(trimmed.c_str())) {
                        char p_buf[16];
                        snprintf(p_buf, sizeof(p_buf), "00%s", trimmed.c_str());
                        trimmed = String(p_buf);
                    }

                    // v7.07: the boot rule (2-14 letters, digits or '_') before anything is wiped: a space or
                    // 15-16 characters wiped all records, and the unit then refused the ID at its next start
                    bool id_ok = trimmed.length() >= 2 && trimmed.length() <= 14;
                    bool all_zero = true;
                    for (size_t k = 0; id_ok && k < trimmed.length(); k++) {
                      const char ch = trimmed[k];
                      if (!isalnum((unsigned char)ch) && ch != '_') id_ok = false;
                      if (ch != '0') all_zero = false;
                    }
                    if (!id_ok || all_zero) {
                      debugf("[UI] Station ID '%s' refused\n", trimmed.c_str());
                      strcpy(ui_data[FLD_STATION].bottomRow, "INVALID ID      ");
                      draw_current_page();
                      vTaskDelay(2000 / portTICK_PERIOD_MS);
                      trimmed = String(station_name);
                      snprintf(input_buf, sizeof(input_buf), "%s", station_name);
                    }

                    // v5.78 Hardening: Detect ID change and trigger mandatory data wipe
                    if (trimmed != String(station_name)) {
                        debugln("[UI] Station ID Change Detected. Initiating Mandatory Data Wipe...");
                        if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(3000)) == pdTRUE) {
                            lcd.clear(); lcd.setCursor(0,0); lcd.print("ID CHANGED!");
                            lcd.setCursor(0,1); lcd.print("WIPING DATA...");
                            xSemaphoreGive(i2cMutex);
                        }

                        // Surgical Wipe & New ID persistence: Block the scheduler once
                        // v5.70 pattern: Protect with fsMutex
                        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
                            day_cum_wipe(); // v7.02: records wiped with the ID change: the day's total starts at 0
                            backlog_wipe_locked(); // v7.04
                            // The old station's .txt files (v7.04: collect, then delete: all of them)
                            spiffs_wipe_locked([](const char *p) {
                              const size_t L = strlen(p);
                              return spiffs_keep_identity(p) || L < 4 || strcmp(p + L - 4, ".txt") != 0;
                            });

                            // v5.70: Save new identity while still holding the mutex for atomicity
                            File f1 = SPIFFS.open("/station.txt", FILE_WRITE);
                            if (f1) { f1.print(trimmed); f1.close(); }
                            File f2 = SPIFFS.open("/station.doc", FILE_WRITE);
                            if (f2) { f2.print(trimmed); f2.close(); }
                            
                            xSemaphoreGive(fsMutex);
                        }
                    }

                    strncpy(station_name, trimmed.c_str(), 15);
                    station_name[15] = '\0';
                    strcpy(ftp_station, station_name);
                   // NVS Save (Internal Flash)
                   Preferences prefs; prefs.begin("sys-config", false); 
                   prefs.putString("station", station_name); prefs.end();
                   portENTER_CRITICAL(&syncMux);
                   if (sync_mode == eSyncModeInitial || sync_mode == eSMSStop || 
                       sync_mode == eHttpStop || sync_mode == eExceptionHandled) {
                      sync_mode = eGPSStart; // v7.04: was eHttpStop: "ACQUIRING GPS.." shown, nothing sent
                      portEXIT_CRITICAL(&syncMux);
                      strcpy(ui_data[FLD_SEND_GPS].bottomRow, "ACQUIRING GPS..");
                   } else {
                      portEXIT_CRITICAL(&syncMux);
                      portENTER_CRITICAL(&syncMux);
                      pending_manual_gps = true;
                      portEXIT_CRITICAL(&syncMux);
                   }
                } else if (cur_fld_no == FLD_DATE) {
                   int dd, mm, yy;
                   // v7.03 (audit M-1): a typo (45-13-2026, 31-02) went to the RTC unchecked; the
                   // RTC then read as invalid and a unit with no signal stopped logging
                   static const int dim[12] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
                   const bool ok = sscanf(input_buf, "%02d-%02d-%04d", &dd, &mm, &yy) == 3 &&
                                   yy >= 2025 && yy <= 2099 && mm >= 1 && mm <= 12 && dd >= 1 &&
                                   dd <= (mm == 2 && !((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0) ? 28 : dim[mm - 1]);
                   if (!ok) {
                      strcpy(ui_data[FLD_DATE].bottomRow, "INVALID DATE    ");
                      draw_current_page();   // v7.07: the pause came before any drawing: never seen
                      vTaskDelay(2000 / portTICK_PERIOD_MS); // keep the message up, as the other fields do
                   } else {
                      int hh, mi;
                      portENTER_CRITICAL(&rtcTimeMux);
                       current_day = dd; current_month = mm; current_year = yy;
                       hh = current_hour; mi = current_min;
                       portEXIT_CRITICAL(&rtcTimeMux);
                      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                         const DateTime to(yy, mm, dd, hh, mi, 0);
                         const long moved = (long)(to.unixtime() - rtc.now().unixtime());
                         rtc.adjust(to);   // v7.07: the values typed, not the globals read again
                         xSemaphoreGive(i2cMutex);
                         health_note_clock_change(moved);   // v7.07: as an SMS or network clock change
                      }
                   }
                } else if (cur_fld_no == FLD_TIME) {
                   int hh, mi;
                   if (!(sscanf(input_buf, "%02d:%02d", &hh, &mi) == 2 && hh >= 0 && hh <= 23 && mi >= 0 && mi <= 59)) {
                      strcpy(ui_data[FLD_TIME].bottomRow, "INVALID TIME    "); // v7.03 (audit M-1)
                      draw_current_page();   // v7.07: see INVALID DATE
                      vTaskDelay(2000 / portTICK_PERIOD_MS); // keep the message up, as the other fields do
                   } else {
                      int yy, mm, dd;
                      portENTER_CRITICAL(&rtcTimeMux);
                       current_hour = hh; current_min = mi;
                       yy = current_year; mm = current_month; dd = current_day;
                       portEXIT_CRITICAL(&rtcTimeMux);
                      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                         const DateTime to(yy, mm, dd, hh, mi, 0);
                         const long moved = (long)(to.unixtime() - rtc.now().unixtime());
                         rtc.adjust(to);   // v7.07: the values typed, not the globals read again
                         record_hr = hh;
                         record_min = (mi / 15) * 15;
                         xSemaphoreGive(i2cMutex);   // v7.07: the bus is not held while waiting for the file lock
                         health_note_clock_change(moved);
                         // v5.70: Protect signature update with fsMutex
                         if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                             File fileTemp4 = SPIFFS.open("/signature.txt", FILE_WRITE);
                             if (fileTemp4) {
                                snprintf(signature, 17, "%04d-%02d-%02d,%02d:%02d", yy, mm, dd, record_hr, record_min);
                                fileTemp4.print(signature);
                                fileTemp4.close();
                             }
                             xSemaphoreGive(fsMutex);
                         }
                      }
                   }
                }
                strcpy(ui_data[cur_fld_no].bottomRow, input_buf);
                cur_mode = eEditOff;
             }
          }
          show_now = 1;
          break;

        case 4: // LEFT
          if (cur_mode == eEditOn && cur_pos_no > 0) cur_pos_no--;
          show_now = 1;
          break;

        case 5: // DOWN
          if (cur_mode == eEditOn) {
            cur_char_no = (cur_char_no - 1 + len) % len;
            if (cur_pos_no < 16) input_buf[cur_pos_no] = inpCharSet[ui_data[cur_fld_no].fieldType][cur_char_no];
          } else {
            ui_forget_pending();   // v7.07 (v7.01 SD FW, v7.06 OFFICE SETTINGS): leaving a field changes nothing
            int start_fld = cur_fld_no;
            do {
              cur_fld_no = (cur_fld_no + FLD_COUNT - 1) % FLD_COUNT;
            } while (!isFieldVisible(cur_fld_no) && cur_fld_no != start_fld);

            if (cur_fld_no == FLD_LOG && last_recorded_yy > 0) {
               snprintf(ui_data[FLD_LOG].bottomRow, 17, "%04d%02d%02d %02d:%02d", 
                        last_recorded_yy, last_recorded_mm, last_recorded_dd, 
                        last_recorded_hr, last_recorded_min);
            } else if (cur_fld_no == FLD_LOG) {
               int p_min = (current_min / 15) * 15;
               snprintf(ui_data[FLD_LOG].bottomRow, 17, "%04d%02d%02d %02d:%02d", 
                        current_year, current_month, current_day, current_hour, p_min);
            }
          }
          show_now = 1;
          break;

        case 6: // RIGHT
          if (cur_mode == eEditOn && cur_pos_no < 15) cur_pos_no++;
          show_now = 1;
          break;
        }
      }
    }
    if (lcdkeypad_start && lcd_timer) {
      // v5.60: Stay awake during active manual triggers or startup tasks
      portENTER_CRITICAL(&syncMux);
      int mode_check = sync_mode;
      portEXIT_CRITICAL(&syncMux);

      if (mode_check == eSMSStart || mode_check == eGPSStart || 
          mode_check == eStartupGPS ||
          // v7.07: log view in edit only while keys are pressed (it kept the screen and the unit on until the 20-min restart)
          (cur_fld_no == FLD_LOG && cur_mode == eEditOn && millis() - last_key_time < 180000)) {
        timerWrite(lcd_timer, 0);
      }
    }
    esp_task_wdt_reset();
    vTaskDelay((lcdkeypad_start ? 10 : 50) / portTICK_PERIOD_MS);
  }
}
