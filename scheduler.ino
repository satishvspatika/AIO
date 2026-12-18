#include "globals.h"

void scheduler(void *pvParameters) {
  esp_task_wdt_add(NULL);
  // String temp, temp1; // Safer: removed usage
  // Replaced with local arrays where needed.
  bool curFileExists = false;
  bool fs_locked = false; // v5.70: Mutex state tracker (C-01 Fix)
  static bool reconstruct_attempted = false; // v6.09: One-shot mask reconstruction guard
  float hum_output = 0.0; // v5.79: Global function scope for goto safety

#if USE_NUVOTON_UI == 1
  set_sys_status("SCHEDULER INIT");
  li_bat_val = get_calibrated_battery_voltage();
  bat_val = li_bat_val;
  snprintf(battery, sizeof(battery), "%04.1f", li_bat_val);
  snprintf(solar_sense, sizeof(solar_sense), "%04.1f", solar_val);
#else
  li_bat_val = get_calibrated_battery_voltage();
  if (!wifi_active && !__atomic_load_n(&gprs_started, __ATOMIC_ACQUIRE)) {
    long solar_sum = 0;
    int solar_samples = 0;
    for (int i = 0; i < 10; i++) {
        int solar_raw;
        if (adc2_get_raw(ADC2_CHANNEL_8, ADC_WIDTH_BIT_12, &solar_raw) == ESP_OK) {
            solar_sum += solar_raw;
            solar_samples++;
        }
        vTaskDelay(5 / portTICK_PERIOD_MS);
    }
    if (solar_samples > 0) {
      solar = solar_sum / solar_samples;
      solar_val = (solar / 4095.0) * 3.3 * 7.80;  // Calibrated solar panel multiplier
    }
  }
  bat_val = li_bat_val;
  snprintf(battery, sizeof(battery), "%04.1f", li_bat_val);
  snprintf(solar_sense, sizeof(solar_sense), "%04.1f", solar_val);
#endif
  debug("[PWR] MCU Battery : ");
#if USE_NUVOTON_UI == 1
  debug(bat_3v3_val);
#else
  debug("N/A");
#endif
  debug("V | GPRS Battery : ");
  debug(li_bat_val);
  debug("V | Solar : ");
  debug(solar_val);
  debugln("V");

  snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
  snprintf(ftpunsent_file, sizeof(ftpunsent_file), "/ftpunsent.txt");

  char fileName[50] = {
      0}; // v5.52 BUG-4 FIX: Initialized to prevent garbage lookups
  // Dummy test file path removed (Bug#6 fix)

#if DEBUG == 1
  debugln();
  debugln();
  debugln();
  // v5.76: Protected Startup SPIFFS Scan (Only in DEBUG)
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
    File root = SPIFFS.open("/");
    File file = root.openNextFile();
    while (file) {
      debug("SPIFFS [INIT]: ");
      debugln(file.name());
      file.close();
      file = root.openNextFile();
    }
    root.close();
    xSemaphoreGive(fsMutex);
  }
#endif

  //    while (!rtcReady) {
  //      esp_task_wdt_reset();
  //      vTaskDelay(100 / portTICK_PERIOD_MS);
  //    }
  // RTC RAM variables now at globals.h

  // Initialize sensor strings to prevent empty fields in records
  snprintf(inst_temp, sizeof(inst_temp), "000.0");
  snprintf(inst_hum, sizeof(inst_hum), "000.0");
  snprintf(avg_wind_speed, sizeof(avg_wind_speed), "00.00");
  snprintf(inst_wd, sizeof(inst_wd), "000");
  snprintf(inst_rf, sizeof(inst_rf), "000.00");
  snprintf(cum_rf, sizeof(cum_rf), "000.00");
  snprintf(ftpcum_rf, sizeof(ftpcum_rf), "00.00");

  // Minimal yield to allow sensor tasks to begin before first loop iteration.
  vTaskDelay(
      pdMS_TO_TICKS(500)); // Phase 8 Fix: Trim idle wake time to save battery

  for (;;) {
    esp_task_wdt_reset();
    skip_primary_http = false; // v5.85: RESET per-slot flag

    // v7.87: All scheduler declarations hoisted for scope safety (goto)
    char stnId[16] = "";
    int slot_min = 0, slot_hr = 0;
    int current_sample_idx = 0, minutes_into_interval = 0;
    bool is_valid_window = false, is_fresh_boot_entry = false;
    bool snap_timeSyncRequired = false; // v5.85.1: Atomic snapshot for condition invariant
    float totalWindPulses = 0.0, temp_read = 0.0, hum_read = 0.0;
    float check_temp = 0.0, check_hum = 0.0;
    float avgPulsesPerSecond = 0.0;
    int wait_gprs_timeout = 0, mins_into = 0;
    int last_sampleNo = 0;
    uint32_t captured_rf = 0, captured_wind = 0;
    uint32_t cap_slot_unix = 0; // v7.02: this slot's time, for slots_since_capture
    static int closed_for_idx = -1; // v7.06: the slot whose entry already closed the books on the one before
    uint32_t cap_time_before = 0;   // v7.06: note_capture value to put back when the slot is taken again
    int cap_slots = 1;
    uint16_t curr_rf_raw = 0, rf_raw_delta = 0;
    char content_buf[256] = "";
    char tmp_parse[32] = "";
    float last_instRF = 0, last_cumRF = 0;
    float last_instTemp = 0, last_instHum = 0, last_AvgWS = 0, last_instWD = 0;
    int r_m = 0, r_h = 0;
    int temp_day = 0, temp_month = 0, temp_year = 0;
    File file1;

    if (strlen(ftp_station) == 4 && isDigitStr(ftp_station)) {
      snprintf(stnId, sizeof(stnId), "00%s", ftp_station);
    } else {
      strncpy(stnId, ftp_station, 15);
      stnId[15] = '\0';
    }

    // v5.52: Absolute Silence Protocol — Pause task during OTA to prevent

    if (!rtcReady) {
      esp_task_wdt_reset();
      vTaskDelay(100 / portTICK_PERIOD_MS);
      continue;
    }

    // v7.83: FS Reconstruction (SPIFFS -> RTC RAM) moved after rollover check
    // day-change. Tracking variables like last_processed_sample_idx and
    // fresh_boot_check_done are now in globals.h (RTC_DATA_ATTR) for
    // persistence.

    //             Serial.printf("Task Sch : %d\n",
    //             uxTaskGetStackHighWaterMark(NULL));

    // v7.89: Boundary-Synced Slot Calculation.
    // At 10:45:02 (wakeup), we process the window ending at 10:45.
    // Index will be 90 (at 10:45). This labels the 10:30-10:45 window as 10:45.
    // This arrives at the server at 10:45:10, which is safely in the past.
    // v5.70: Capture Atomic Time Snapshot to prevent torn reads across cores
    int cur_hr, cur_min, cur_day, cur_month, cur_year;
    portENTER_CRITICAL(&rtcTimeMux);
    cur_hr = current_hour;
    cur_min = current_min;
    cur_day = current_day;
    cur_month = current_month;
    cur_year = current_year;
    portEXIT_CRITICAL(&rtcTimeMux);

    int total_now_mins = cur_hr * 60 + cur_min;
    int slot_total_mins = (total_now_mins / 15) * 15;
    if (slot_total_mins < 0)
      slot_total_mins += 1440; // Wrap around midnight

    slot_hr = slot_total_mins / 60;
    slot_min = slot_total_mins % 60;

    // skip_primary_http reset moved to new slot processing start

    current_sample_idx =
        slot_hr * SAMPLES_PER_HOUR + slot_min / MINUTES_PER_SAMPLE;
    current_sample_idx =
        (current_sample_idx + (MIDNIGHT_SAMPLE_NO + 1)) % (MAX_SAMPLE_NO + 1);

    // v7.06: back from the restart after a wipe, in a slot that was recorded and sent before it: not again
    static bool done_checked = false;
    if (!done_checked) {
      done_checked = true;
      if (last_processed_sample_idx < 0 &&
          slot_done_check((uint32_t)cur_year * 10000u + (uint32_t)cur_month * 100u + (uint32_t)cur_day, current_sample_idx)) {
        last_processed_sample_idx = current_sample_idx;
        debugf("[SCHED] Slot %d was recorded before the wipe: not again.\n", current_sample_idx);
      }
    }

    // Calculate how many minutes we are into the current 15-minute interval
    minutes_into_interval = cur_min % 15;
    is_valid_window = (minutes_into_interval <= 12); // v6.09: Extended window to absorb timer drift

    // Check for Fresh Boot entry override
    is_fresh_boot_entry = (wakeup_reason_is == 0); // PowerOn

    // v5.85.1: Atomic snapshot for compound condition invariant
    portENTER_CRITICAL(&syncMux);
    snap_timeSyncRequired = timeSyncRequired;
    portEXIT_CRITICAL(&syncMux);

    if (current_sample_idx != last_processed_sample_idx &&
        (is_valid_window ||
         is_fresh_boot_entry) && // Allow entry if fresh boot, to handle "Late
                                 // Boot" sleep logic
        snap_timeSyncRequired == false &&
        (__atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE) == false) &&
        !__atomic_load_n(&sleep_sequence_active, __ATOMIC_ACQUIRE)) {

      // Turner-Fix: Atomic protection for sync_mode
      portENTER_CRITICAL(&syncMux);
      if (sync_mode != eSMSStart && sync_mode != eGPSStart &&
          sync_mode != eStartupGPS) {
        sync_mode = eHttpTrigger; // v5.48: Mark as Busy
      }
      __atomic_store_n(&schedulerBusy, true, __ATOMIC_RELEASE); // v5.65: Lock system awake during 15-min processing
      portEXIT_CRITICAL(&syncMux);

      // v6.56 M-1: close the books on the previous slot. Survival Mode keeps the modem
      // off on purpose, so those slots are not counted as failures. Outside the
      // critical section: ota_confirm_step() reads flash, which must never happen with
      // interrupts off (it tripped the interrupt watchdog on every boot of an OTA image).
      // v6.61: nor are slots stopped by SMS (VARSHA STOP): sending nothing is what was asked for
      // v7.06: once a slot. A slot taken again (file lock busy, day file not opening) counted one more
      // "delivered nothing" at each try: 8 tries gave up a good image on trial
      if (closed_for_idx != current_sample_idx) {
      closed_for_idx = current_sample_idx;
      gprs_bat_slot_close(heal_slot_delivered); // v7.03: did a battery try slot deliver?
      if (heal_slot_delivered || low_bat_mode_active || live_post_muted) {
        heal_undelivered_slots = 0;
      } else if (heal_undelivered_slots < 9999) {
        heal_undelivered_slots++;
      }
      // v7.07: for a new image on trial only slots that reached the network count (a coverage gap of 2 h
      // gave back a good image, which was then never taken again)
      if (heal_slot_delivered || live_post_muted) trial_missed_slots = 0;
      else if (slot_reached_network && trial_missed_slots < 9999) trial_missed_slots++;
      slot_reached_network = false;
      ota_confirm_step(); // v6.56: confirms (or rolls back) a new image on trial
      heal_slot_delivered = false;
      }

      // v6.88: FS Collision Guard - Wait if OTA is writing to SPIFFS
      if (ota_writing_active) {
        debugln("[SCHED] OTA download in progress. Pausing data recording...");
        int ota_wait_limit = 0;
        while (ota_writing_active && ota_wait_limit < 300) {
          vTaskDelay(1000 / portTICK_PERIOD_MS);
          ota_wait_limit++;
          esp_task_wdt_reset();
        }
        debugln("[SCHED] OTA write complete or timeout. Proceeding.");
      }

      // Declarations handled at top of loop for goto safety
      // v5.50 Bug#1 Fix: Also detect fresh boot if last reset was SW_CPU_RESET
      // (DELETE DATA). wakeup_reason_is only covers PowerOn (==0); SW_CPU_RESET
      // boots as wakeup_reason==0 but only if no prior sleep occurred.
      // diag_last_reset_reason is always accurate.
      bool is_fresh_boot = (wakeup_reason_is == 0) ||
                           (diag_last_reset_reason == 12) ||
                           (diag_last_reset_reason == 14);

      // CRITICAL CHANGE: Read Sensors & Reset Counters BEFORE waiting for GPRS
      // This ensures 8:45 data represents exactly 8:30-8:45.
      // Any pulses occurring during the GPRS wait (8:45-8:47) will actumulate
      // for the NEXT interval (9:00 record).
      // -----------------------------------------------------------------------

      // v5.65: Re-read battery & solar each slot. The task-init read (before
      // the for loop) is only executed once at ESP32 restart, so bat_val in
      // every record after the first boot would be stale. Re-reading here
      // ensures each 15-min HTTP payload carries the actual voltage right now.
      // li_bat ADC reads handled inside get_calibrated_battery_voltage
#if USE_NUVOTON_UI == 1
      li_bat_val = get_calibrated_battery_voltage();
      bat_val = li_bat_val;
      snprintf(battery, sizeof(battery), "%04.1f", li_bat_val);
      snprintf(solar_sense, sizeof(solar_sense), "%04.1f", solar_val);
#else
      li_bat_val =
          get_calibrated_battery_voltage(); // Phase 8 Fix: eFuse-calibrated ADC
      bat_val = li_bat_val;
      snprintf(battery, sizeof(battery), "%04.1f", li_bat_val);
      if (!wifi_active && !__atomic_load_n(&gprs_started, __ATOMIC_ACQUIRE)) {
        // v5.98: Consistently use 10-sample averaging for Solar in loop
        long solar_sum_slot = 0;
        int solar_samples_slot = 0;
        for (int i = 0; i < 10; i++) {
            int solar_raw_s;
            if (adc2_get_raw(ADC2_CHANNEL_8, ADC_WIDTH_BIT_12, &solar_raw_s) == ESP_OK) {
                solar_sum_slot += solar_raw_s;
                solar_samples_slot++;
            }
            vTaskDelay(2 / portTICK_PERIOD_MS); 
        }
        if (solar_samples_slot > 0) {
          solar = (float)solar_sum_slot / solar_samples_slot;
          solar_val = (solar / (float)WIND_DIR_ADC_MAX) * 3.3 * 6.119;  // R_top=620K R_bot=100K → 720/100, adj for ADC_MAX=3480
          snprintf(solar_sense, sizeof(solar_sense), "%04.1f", solar_val);
        }
      }
#endif

      // v7.02: slots since the rain/wind was last read (keep_state.h slots_since_capture)
      cap_slot_unix =
          DateTime(cur_year, cur_month, cur_day, cur_hr, (cur_min / 15) * 15, 0).unixtime();
      cap_slots = slots_since_capture(cap_slot_unix);
      if (cap_slots > 1) debugf("[SCHED] %d slots since the last reading (missed slots).\n", cap_slots);

#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
      // 32-bit RF Accumulation (Handles 16-bit ULP wrap without reset): keep_state.h rf_capture_slot
      {
        int rf_evt;
        curr_rf_raw = rf_count.val;
        captured_rf = rf_capture_slot(curr_rf_raw, &rf_raw_delta, &rf_evt);
        if (rf_evt == RF_EVT_RESET) debugln("[Rain] ULP Hardware Reset detected. Resyncing count.");
        if (rf_evt == RF_EVT_SURGE) debugf1("[Rain] Ignoring Delta Surge: %d (Noise)\n", rf_raw_delta);
      }

      rf_value = (float)captured_rf * RF_RESOLUTION;

      // v5.52 Sanity Cap: If rf_value exceeds 50mm in 15 minutes
      // (= 200mm/hr, beyond any recorded Indian rainfall event), the pin
      // is floating and ULP counted electrical noise. Discard as noise.
      // v7.02: 50 mm per slot since the last reading (missed slots)
      if (rf_value > 50.0f * cap_slots) {
        debugf1("[Rain] [WARN] Noise Storm: rf_count produced %.1fmm. "
                "Discarding (pin floating).\n",
                rf_value);
        rf_value = 0.0;
        diag_rain_jump = true; // Flag it for health report
      }

#if SYSTEM == 0
      debugln();
      debugln("--- Sensor Data Snapshot ---");
      debug("Rainfall    : ");
      debug(rf_value,
            2); // Fixed: Removed duplicate call with different precision
      debugln(" mm");
      debugln("----------------------------");

      snprintf(inst_rf, sizeof(inst_rf), "%06.2f", float(rf_value));
      inst_rf[6] = 0;
#endif

#if SYSTEM == 2 || SYSTEM == 3
      snprintf(inst_rf, sizeof(inst_rf), "%06.2f", float(rf_value));
      snprintf(cum_rf, sizeof(cum_rf), "%06.2f", float(rf_value));
      snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", float(rf_value));
      inst_rf[6] = 0;
#endif
#endif

// TWS
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
      debugln();
      // v5.50: Seed any ULP pulses the windSpeed task hasn't processed yet
      // (race condition on first wakeup — windSpeed task has 5s boot delay).
      // Direct ULP read compensates for the stabilization gap.
      {
        // v6.56 M-4: read, difference and update in one critical section (see windSpeed.ino)
        uint16_t ulp_delta;
        portENTER_CRITICAL(&windMux);
        ulp_delta = (uint16_t)(wind_count.val - last_raw_wind_count); // 16-bit wrap safe
        last_raw_wind_count += ulp_delta;
        total_wind_pulses_32 += ulp_delta;
        portEXIT_CRITICAL(&windMux);
        if (ulp_delta > 0) {
          debugf1("[SCHED] Seeded %d ULP wind pulses from direct ULP read.\n",
                  ulp_delta);
        }
      }
      // total_wind_pulses_32 is updated every 1s by windSpeed task
      // v5.74 Fix C-1: Wrap in windMux to ensure atomic 32-bit load (prevent
      // torn read)
      portENTER_CRITICAL(&windMux);
      captured_wind = total_wind_pulses_32 - last_sched_wind_pulses_32;
      last_sched_wind_pulses_32 = total_wind_pulses_32;
      portEXIT_CRITICAL(&windMux);
      totalWindPulses = (float)captured_wind;
      prev_wind_count = 0; // Reset instantaneous tracker to prevent spikes

      // debug("TOTAL NUMBER OF PULSES IN 15 mins is ");
      // debug(totalWindPulses);
      //                            cur_avg_wind_speed = windSpCount/4/(15*60);
      //                            // Find current avg wind speed as there are
      //                            4 teeths and 15*60 secs in 15mins time
      //                            interval
      // v7.02: over the time since the last reading (was always 900 s: 2x after one missed slot)
      avgPulsesPerSecond =
          totalWindPulses / ((float)AVG_WS_DURATION_SECONDS * cap_slots);
      cur_avg_wind_speed =
          WS_CALIBRATION_FACTOR *
          (avgPulsesPerSecond / WIND_TEETH_COUNT); // v5.97: Universal Divisor

#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
      if (rf_value > 10.0)
        diag_rain_jump = true;
      diag_last_rf_val = rf_value;
#endif

      if (cur_avg_wind_speed < 0) {
        cur_avg_wind_speed = 0;
      }
#endif

      cap_time_before = RTC_SLOW_MEM[U_KEEP_CAP_TIME]; // v7.06
      note_capture(cap_slot_unix); // v7.02

      {
        // v5.55: Added 30s safety timeout to prevent indefinite hang on first
        // boot if RTC is dead.
        uint32_t rtc_wait_start = millis();
        while (current_year == 0) {
          if (millis() - rtc_wait_start > 30000) {
            debugln(
                "[SCHED] Error: RTC Wait Timeout (30s). Bypassing to prevent "
                "task hang.");
            break;
          }
          debugln("Scheduler: Waiting for RTC sync...");
          vTaskDelay(2000 / portTICK_PERIOD_MS);
          esp_task_wdt_reset();
        }
      }
      debugln("Scheduler: RTC Sync acquired.");

      // v5.85: P6 - Low Battery Survival Mode (3.4V threshold)
      // v6.56 H-6: every slot is stored for the backlog. The "every 4th slot try the
      // modem" window was never reached (the brownout gate at TRIGGER_HTTP blocks the
      // network below 3.4 V), and that slot was not queued, so its record was never sent.
      // v7.03: gprs_bat_slot_decide (global_functions.ino): only a believed reading (no divider = not
      // believed) puts the unit in Survival Mode, and a unit that never showed a real reading tries a
      // normal slot every 2 h.
      // v7.04 (user): no battery check for OTA: a slot the OTA needs (download, install, trial, or a
      // check due) is never a Survival Mode slot. The slot number as computed below from the clock.
      { // v7.04: own scope (the goto to TRIGGER_HTTP above may not cross an initialised variable)
      bool survival_slot = gprs_bat_slot_decide();
      if (survival_slot) {
        int sv_h, sv_m;
        portENTER_CRITICAL(&rtcTimeMux);
        sv_h = current_hour;
        sv_m = current_min;
        portEXIT_CRITICAL(&rtcTimeMux);
        const int sv_slot = (sv_h * SAMPLES_PER_HOUR + ((sv_m / 15) * 15) / MINUTES_PER_SAMPLE +
                             (MIDNIGHT_SAMPLE_NO + 1)) % (MAX_SAMPLE_NO + 1);
        if (ota_wants_slot(sv_slot)) {
          debugln("[PWR] GPRS battery low, but this slot is for the OTA: modem on (no battery check for OTA).");
          survival_slot = false;
        }
      }
      // v7.07: no registration for 3 hours (REG_FAIL_HOURLY slots): the modem only once an hour; the other
      // slots are stored and queued as in Survival Mode. Not a slot the OTA needs.
      no_network_rest = false;
      if (!survival_slot && reg_fail_slots >= REG_FAIL_HOURLY) {
        int nr_h, nr_m;
        portENTER_CRITICAL(&rtcTimeMux);
        nr_h = current_hour;
        nr_m = current_min;
        portEXIT_CRITICAL(&rtcTimeMux);
        const int nr_slot = (nr_h * SAMPLES_PER_HOUR + ((nr_m / 15) * 15) / MINUTES_PER_SAMPLE +
                             (MIDNIGHT_SAMPLE_NO + 1)) % (MAX_SAMPLE_NO + 1);
        if (nr_m / 15 != 0 && !ota_wants_slot(nr_slot)) {
          no_network_rest = true;
          skip_primary_http = true;
          signal_lvl = SIGNAL_STRENGTH_MISSING_DATA;
          debugf("[GPRS] No network for %d slots: modem once an hour, this slot stored only.\n", reg_fail_slots);
        }
      }
      if (survival_slot) {
        __atomic_store_n(&low_bat_mode_active, true, __ATOMIC_RELEASE);
        if (low_bat_skip_count < 9999) low_bat_skip_count++;
        debugln("[PWR] Survival Mode (3.4V): Storing locally, modem off.");
        skip_primary_http = true;
        signal_lvl = SIGNAL_STRENGTH_MISSING_DATA; // v5.85: Explicit MISSING_DATA marker
      } else {
        __atomic_store_n(&low_bat_mode_active, false, __ATOMIC_RELEASE);
        low_bat_skip_count = 0;
      }
      } // v7.04: end of the Survival Mode scope

      // DATA SNAPSHOT PREPARED BELOW AFTER GPRS WAIT

      // Wait for GPRS to be ready (Signal/Reg check complete)
      // This ensures we have signal strength and known status before recording
      debugln("Scheduler: Waiting for GPRS task...");
      wait_gprs_timeout = 0;
      if (!skip_primary_http) {
        while (((gprs_mode == eGprsInitial) ||
                (gprs_mode == eGprsSignalOk && !gprs_pdp_ready)) &&
               wait_gprs_timeout <
                   180) { // Reduced from 900s (15m) to 180s (3m)

          // Poll for UI Request (EXT0) every 100ms
          for (int i = 0; i < 10; i++) {
            if (is_physical_button_pressed()) {
              vTaskDelay(20 / portTICK_PERIOD_MS); // v5.85 P13: Reduced from 200ms for responsiveness
              if (is_physical_button_pressed()) {
                wakeup_reason_is = ext0; // Trigger LCD task
              }
            }
            vTaskDelay(100 / portTICK_PERIOD_MS);
          }

          wait_gprs_timeout++;
          esp_task_wdt_reset();
        }
      } else {
        debugln(
            "[SCHED] skip_primary_http active. Fast-tracking to sensor write.");
      }
      debugln("Scheduler: GPRS task ready or timeout.");

      esp_task_wdt_reset();

      // --- SENSOR SNAPSHOT START (Moved from top to allow stabilization) ---
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
      // --- NEW JITTER LOGIC START ---
      temp_read = 0.0;
      hum_read = 0.0;
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) ==
          pdTRUE) {
        temp_read = temperature;
        hum_read = humidity;
        xSemaphoreGive(i2cMutex);
      }

      check_temp = (temp_read == 0.0 && hum_read == 0.0)
                       ? 0.0
                       : temp_read + TEMP_OFFSET_CORRECTION; // AG1
      check_hum = hum_read;

      // v5.75: Humidity Jitter moved to PRODUCTION SNAPSHOT section (M-03 fix)
      // to avoid inflating diagnostic anchors (last_valid_hum).

      if (check_temp < 0)
        check_temp = 0;
      if (check_hum < 0)
        check_hum = 0;
      if (check_hum > 100)
        check_hum = 100;

      // --- Golden Summary Multi-Fault Detection (v5.43) ---
      // 1. Temperature Checks
      if (check_temp < 2.0 || check_temp > 50.0) {
        diag_temp_erv = true;
      } else {
        diag_temp_erv = false;
      }

      if (check_temp == 0.0) {
        diag_temp_erz = true;
      } else {
        diag_temp_erz = false;
      }

      if (check_temp != 0.0 && abs(check_temp - prev_15min_temp) < 0.01) { // v5.75: M-04 Smart Guard (Skip if HW absent)
        temp_same_count++;
        if (temp_same_count >= TEMP_SAME_COUNT_THRESHOLD)
          diag_temp_cv = true;
      } else {
        temp_same_count = 0;
        if (diag_temp_cv && !diag_temp_erv) {
          diag_temp_cv = false; // sensor has recovered
        }
      }

      // 2. Humidity Checks
      if (check_hum < 1.0 || check_hum > 100.0) {
        diag_hum_erv = true;
      } else {
        diag_hum_erv = false;
      }

      if (check_hum == 0.0) {
        diag_hum_erz = true;
      } else {
        diag_hum_erz = false;
      }

      if (check_hum != 0.0 && check_hum < 99.0 && abs(check_hum - prev_15min_hum) < 0.01) { // v6.09: Skip stuck check if saturated
        hum_same_count++;
        if (hum_same_count >= HUM_SAME_COUNT_THRESHOLD)
          diag_hum_cv = true;
      } else {
        hum_same_count = 0;
        if (diag_hum_cv && !diag_hum_erv) {
          diag_hum_cv = false; // sensor has recovered
        }
      }

      // Jittering Logic (Matches AIO9_3.0 requirement for KSNDMC)
      // v5.59: Unified and moved down to SENSOR RESCUE PROTOCOL
      // ─────────────────────────────────────────────────────────────────────

      // 3. Wind Speed Checks
      if (cur_avg_wind_speed < 0.0 || cur_avg_wind_speed > 60.0) {
        diag_ws_erv = true;
      } else {
        diag_ws_erv = false;
      }

      if (abs(cur_avg_wind_speed - prev_15min_ws) < 0.01) {
        diag_ws_same_count++;
        if (diag_ws_same_count >= 40)
          diag_ws_cv = true;
      } else {
        diag_ws_same_count = 0;
        if (diag_ws_cv && !diag_ws_erv) {
          diag_ws_cv =
              false; // v5.65: Clear stale CV flag — sensor is varying again
        }
      }

      // v5.59: Anchor updates moved to rescue protocol to ensure they are done
      // once correctly

      // ─────────────────────────────────────────────────────────────────────
      // v5.59: SENSOR RESCUE PROTOCOL (Production Lookalike)
      // ─────────────────────────────────────────────────────────────────────
      {
        // If sensors are stuck or disconnected, substitute with jittered
        // previous data to prevent 'NA' or '0' gaps on server graphs.
        // THE DIAGNOSTIC FLAGS (diag_ws_cv, hdcType, etc) REMAIN SET FOR HEALTH
        // REPORT.

        // 1. Wind Speed Rescue
        // 1. Wind Speed Rescue
        bool ws_hw_absent = (!ws_ok && sampleNo == 0); // v5.76.5 Guard
        if (ws_hw_absent) {
          cur_avg_wind_speed = 0.0;
        } else if (diag_ws_cv || diag_ws_erv || !ws_ok) {
          float jitter_ws = prev_15min_ws * 0.02; // 2% jitter
          cur_avg_wind_speed =
              prev_15min_ws +
              (((float)(esp_random() & 0xFFFF) / 65535.0) * (jitter_ws * 2) -
               jitter_ws);
          if (cur_avg_wind_speed < 0)
            cur_avg_wind_speed = 0.1; // Maintain life sign
          debugf1("[RESCUE] WS corrected to %.2f (stuck/err)\n",
                  cur_avg_wind_speed);
        } else {
          prev_15min_ws = cur_avg_wind_speed; // Update anchor if data is good
          diag_ws_same_count = 0;
          diag_ws_cv = false;
        }

        // 2. Wind Direction Rescue
        bool wd_hw_absent = (!wd_ok && sampleNo == 0); // v5.76.5 Guard
        if (wd_hw_absent) {
          windDir = 0;
          diag_wd_fail = true;
        } else if (!wd_ok) {
          diag_wd_fail = true;
          int jitter_wd = random(-5, 6); // +/- 5 deg jitter
          windDir = last_valid_wd + jitter_wd;
          if (windDir < 0)
            windDir += 360;
          if (windDir >= 360)
            windDir -= 360;
          debugf1("[RESCUE] WD corrected to %d (disconnected)\n", windDir);
        } else {
          last_valid_wd = windDir; // Update anchor if data is good
          diag_wd_fail = false;
        }

        // 3. Temp & Humidity Rescue
        bool th_fail = (hdcType == HDC_UNKNOWN);

        // Temperature Rescue
        if (th_fail) {
          check_temp = 0.0; // v5.76.5 Guard for absent hardware
          debugln("[RESCUE] Temp forced 0.0 (HW Absent)");
        } else if (diag_temp_erv || diag_temp_erz || diag_temp_cv) {
          float jitter_t = 0.2; // +/- 0.2C jitter
          check_temp =
              last_valid_temp +
              (((float)(esp_random() & 0xFFFF) / 65535.0) * (jitter_t * 2) -
               jitter_t);
          if (check_temp < 0.0)
            check_temp = 1.0;
          if (check_temp > 55.0)
            check_temp = 55.0;
          debugf1("[RESCUE] Temp corrected to %.1f (fault)\n", check_temp);
        } else {
          last_valid_temp = check_temp;
          prev_15min_temp = check_temp;
          temp_same_count = 0;
          diag_temp_cv = false;
        }

        // Humidity Rescue
        if (th_fail) {
          check_hum = 0.0; // v5.76.5 Guard for absent hardware
        } else if (diag_hum_erv || diag_hum_erz || diag_hum_cv) {
          float jitter_h = 1.5; // +/- 1.5% jitter
          check_hum =
              last_valid_hum +
              (((float)(esp_random() & 0xFFFF) / 65535.0) * (jitter_h * 2) -
               jitter_h);
          if (check_hum < 5.0)
            check_hum = 5.0 + (random(0, 20) / 10.0);
          if (check_hum > 100.0)
            check_hum = 100.0;
          debugf1("[RESCUE] Hum corrected to %.1f (fault)\n", check_hum);
        } else {
          if (check_hum <= 100.0) last_valid_hum = check_hum;
          else last_valid_hum = 99.9f; // Saturated but valid — anchor at ceiling
          prev_15min_hum = check_hum;
          hum_same_count = 0;
          diag_hum_cv = false;
        }
      }
      // ─────────────────────────────────────────────────────────────────────

      // --- START OF PRODUCTION SNAPSHOT ---
      // These buffers are now PROTECTED. background tasks (tempHum) no longer
      // write here.
      // v5.75: Apply Jitter just before printing/storing (M-03 fix)
      hum_output = check_hum;
      if (hum_output >= HUMIDITY_HIGH_THRESHOLD) {
        hum_output += (random(25, 36) / 10.0);
      }
      if (hum_output > 99.9)
        hum_output = 99.9;
      // v5.80: Removed check_hum = hum_output feedback to prevent systematic
      // bias in gap-fill interpolation after saturation events.

      snprintf(inst_temp, sizeof(inst_temp), "%05.1f", check_temp);
      snprintf(inst_hum, sizeof(inst_hum), "%05.1f", hum_output);
      snprintf(avg_wind_speed, sizeof(avg_wind_speed), "%04.1f",
               cur_avg_wind_speed);
      snprintf(inst_wd, sizeof(inst_wd), "%03d", windDir);

      debugln();
      debugln("--- Sensor Data Snapshot ---");
      debug("Temperature : ");
      debug(check_temp);
      debugln(" C");
      debug("Humidity    : ");
      debug(check_hum);
      debugln(" %");
      debug("Wind Speed  : ");
      debug(cur_avg_wind_speed);
      debugln(" m/s");
      debug("Wind Dir    : ");
      debug(windDir);
      debugln(" deg");
      /*
      if (pressure > 300.0) {
        debug("Pressure    : ");
        debug(pressure, 2);
        debug(" | ");
        debug(sea_level_pressure, 2);
        debugln(" hPa (STN|SLP)");
      }
      */
      debug("Wind Pulses : ");
      debugln(totalWindPulses);
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
      debug("Rain Pulses : ");
      debugln((float)captured_rf);
      debug("Rainfall    : ");
      debug(rf_value, 2);
      debugln(" mm");
#endif
      debugln("----------------------------");
      debugln("--- Storage Status ---");
      debug("SPIFFS: ");
      debug(SPIFFS.usedBytes() / 1024);
      debug("/");
      debugln(SPIFFS.totalBytes() / 1024);
      debug("SD Card: ");
      if (sd_card_ok) {
        debugln("READY");
      } else {
        debugln("FAILED/NOT FOUND");
      }
      debugln("----------------------------");

      rtc_prev_wind_speed_avg = cur_avg_wind_speed; // v6.09: RTC memory (v7.04: no file lock needed)
#endif
      // --- SENSOR SNAPSHOT END ---

      // Calculate minutes into interval
      mins_into = cur_min % 15;

      // Check Fresh Boot Scenario (PowerOn Reset, not Deep Sleep)
      // We unconditionally SKIP logging on any fresh boot because we lack the
      // RAM history (sensor integration) for the immediate past interval.
      // Logging it would create valid-looking but incorrect "Zero" data.
      // We rely on the next wake-up to fill this slot as a "Gap" with proper
      // NO_DATA markers.
      // Variables now declared at top of block (hoisted)

      // v5.50 FIX: Use fresh_boot_check_done to ensure we ONLY skip the VERY
      // first record after boat. Subsequent 15-min intervals should be logged
      // even if the reset reason '12' persists in memory.
      if (is_fresh_boot && !fresh_boot_check_done) {
        debugln("Fresh boot detected. Skipping primary upload for sensor "
                "stabilization (queueing to Backlog).");
        data_writing_initiated =
            1;                    // v5.68: MUST be 1 so it writes to unsent.txt
        skip_primary_http = true; // ...but blocks real-time upload
        dns_fallback_active = false;
        preferred_ftp_mode = -1;
        fresh_boot_check_done = true; // DO NOT SKIP NEXT TIME
      } else {
        data_writing_initiated = 1;
      }
      // Hoisted declarations moved to top of block for scope safety (goto)
      // float avgPulsesPerSecond; // Removed duplicate
      /*
       * Get the rf_close_date, assign rf_value and construct rf_close_date file
       * as cur_file
       */
      debugln("------- ENTERING SCHEDULER 15 MIN LOOP --------  ");
      debugln();

      // v7.87: Boundary-Safe Timestamp Logic
      // If we are at exactly 10:45, we want to record "10:30" (the start of the
      // slot).
      r_m = (cur_min / 15) * 15;
      r_h = cur_hr;

      /*
            if (current_min % 15 == 0) {
              r_m -= 15;
              if (r_m < 0) {
                r_m = 45;
                r_h--;
                if (r_h < 0)
                  r_h = 23;
              }
            }
            */

      record_min = r_m;
      record_hr = r_h;

      rf_cls_dd = cur_day;
      rf_cls_mm = cur_month;
      rf_cls_yy = cur_year;

      // Find current sampleNo
      // v5.79: Reverted to original Met-Day mapping (8:45 AM = Slot 1)
      sampleNo = record_hr * SAMPLES_PER_HOUR + record_min / MINUTES_PER_SAMPLE;
      sampleNo = (sampleNo + (MIDNIGHT_SAMPLE_NO + 1)) % (MAX_SAMPLE_NO + 1);

      debug("Current SampleNo is ");
      debug(sampleNo);

      // v5.70: Robust Met-Day Closing Logic
      // Roadmap Part 11: unconditional anchor — no extra inner conditions.
      if (sampleNo <= MIDNIGHT_SAMPLE_NO) {
        next_date(&rf_cls_dd, &rf_cls_mm, &rf_cls_yy);
      }

      // v5.70 Midnight Rollover Fix: Finalize record date based on met-day
      // anchor
      temp_day = rf_cls_dd;
      temp_month = rf_cls_mm;
      temp_year = rf_cls_yy;
      if (sampleNo <= MIDNIGHT_SAMPLE_NO)
        previous_date(&temp_day, &temp_month, &temp_year);

      debugln();
      debugf3("RF Close date from RTC = %04d-%02d-%02d  ", rf_cls_yy, rf_cls_mm,
              rf_cls_dd);
      debugln();

      // Robust Rollover Detection (v5.48): Use Date mismatch to trigger rest
      if (rf_cls_dd != diag_last_rollover_day) {
        debugln("[SCHED] 🗓 Day Change Detected. Performing Rollover...");
        bool isFirstRollover = (diag_last_rollover_day <= 0);
        diag_last_rollover_day = rf_cls_dd;
        portENTER_CRITICAL(&rtcTimeMux);
        rtc_daily_sync_done = false; // v5.75: H-04 Decoupled (Fires unconditionally every day transition)
        portEXIT_CRITICAL(&rtcTimeMux);

        if (isFirstRollover) {
          debugln(
              "[SCHED] First rollover after boot/flash. Skipping destructive "
              "reset to preserve SPIFFS recovery.");
          backfill_done = false; // R-NEW-1: Always reset - needed regardless of
                                 // isFirstRollover
        } else {
          // Capture Snapshots for TODAY's report (which represents yesterday's
          // totals)
          diag_pd_count_prev = diag_pd_count;
          diag_ndm_count_prev = diag_ndm_count;
          diag_first_http_count_prev = diag_first_http_count;
          diag_net_data_count_prev = diag_net_data_count;
          backfill_done = false; // v5.75: Allow mask reconstruction on new day (M-04 fix)

          // Capture mask
          diag_sent_mask_prev[0] = diag_sent_mask_cur[0];
          diag_sent_mask_prev[1] = diag_sent_mask_cur[1];
          diag_sent_mask_prev[2] = diag_sent_mask_cur[2];

          diag_http_success_count_prev = diag_http_success_count;
          diag_http_retry_count_prev = diag_http_retry_count;
          diag_backlog_total_prev = diag_backlog_total;
          diag_reg_count = 0;
          diag_reg_worst = 0;
          diag_gprs_fails = 0;
          diag_pd_count = 0;
          diag_ndm_count = 0;
          diag_http_time_total = 0;
          diag_daily_http_fails = 0;
          diag_backlog_total = 0;
          diag_rejected_count =
              0; // P1 fix v5.65: Reset per-day so Day N carryover
          // (count=2) doesn't prematurely trigger CLBS resync on Day N+1's
          // first rejection

          // v5.64 Consolidated Reset: Zero out Today's counters AFTER archiving
          diag_net_data_count = 0;
          diag_http_success_count = 0;
          diag_http_retry_count = 0;
          diag_reg_time_total = 0;
          diag_stored_apn_fails = 0;

          diag_sent_mask_cur[0] = 0;
          diag_sent_mask_cur[1] = 0;
          diag_sent_mask_cur[2] = 0;
          reconstruct_attempted = false; // v6.09: Reset mask reconstruction one-shot on rollover
          last_unsent_sampleNo =
              -1; // v5.73 Fix: Reset cross-day dedup guard on rollover
          rtc_daily_sync_count = 0;      // [v5.77 Signal] Reset daily sync retry budget

          new_current_cumRF = 0;
          total_rf_pulses_32 = 0;
          last_sched_rf_pulses_32 = 0;
          // v6.56 H-1: last_raw_rf_count keeps the value set at this slot's capture.
          // Re-reading rf_count.val here would drop tips counted since the capture.
          portENTER_CRITICAL(&rtcTimeMux);
          rtc_daily_cum_rf = 0.0;
          portEXIT_CRITICAL(&rtcTimeMux);

          diag_first_http_count = 0;
          diag_wd_fail = false; // Reset WD diagnostic for new day
          // NOTE: rtc_daily_cum_rf, diag_http_success_count,
          // diag_http_retry_count, diag_ftp_success_count are already reset
          // above at the v5.64 Consolidated Reset block (lines ~816-830). Do
          // NOT reset them again here — a second rtc_daily_cum_rf=0.0 here
          // would race with the RF rescue logic that reads rtc_daily_cum_rf on
          // the very same wakeup. (BUG-C1 fix v5.65)

          // Reset stuck detection counters for a fresh day
          temp_same_count = 0;
          hum_same_count = 0;
          diag_ws_same_count = 0;
          debugln("[SCHED] Rollover Complete.");

        } // End of destructive reset
      }

      // v7.82 Reconstruction: Recover sent mask from SPIFFS (Cold Boot or
      // Recovery or Midnight) Must happen AFTER rollover check to prevent
      // recovered counts from being wiped.
      if (!reconstruct_attempted && diag_pd_count == 0 && current_year > 2024) {
        reconstruct_attempted = true;
        reconstructSentMasks(); // v5.70: Removed index guard to fix M-04
        fresh_boot_check_done = true;
      }

      // Construct rf_close_date file in spiffs from RTC's rf_close_date
      snprintf(cur_file, sizeof(cur_file), "/%s_%04d%02d%02d.txt", station_name,
               rf_cls_yy, rf_cls_mm, rf_cls_dd);
      vTaskDelay(200 / portTICK_PERIOD_MS);
      //                        debugln();debug("SPIFFS file is ");
      //                        debugln(cur_file);

      // v7.06: a record written just before a restart, its send cut off, goes to the backlog first
      live_mark_recover(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), sampleNo);

      curFileExists = false;
      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
        // v7.06: the file used to count as missing here, then was found by the check for a new file below:
        // neither part ran, and the slot's record and rain were lost. As for a file that can't be opened:
        // the counts go back and the slot is taken again.
        debugln("[SCHED] [ERR] fsMutex busy 15 s: the slot is tried again.");
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
        last_sched_rf_pulses_32 -= captured_rf;
#endif
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
        portENTER_CRITICAL(&windMux);
        last_sched_wind_pulses_32 -= captured_wind;
        portEXIT_CRITICAL(&windMux);
#endif
        note_capture(cap_time_before); // so the retry spreads the counts over the same slots
        vTaskDelay(5000 / portTICK_PERIOD_MS);
        portENTER_CRITICAL(&syncMux);
        schedulerBusy = false;
        portEXIT_CRITICAL(&syncMux);
        continue;
      }
      curFileExists = SPIFFS.exists(cur_file);
      xSemaphoreGive(fsMutex);

      if (curFileExists) {

        debugln();
        debugln("-------- SPIFFS FILE EXISTS w/ OR WIHOUT ANY GAPS  --------");
        debugln();

        // ***** FIND IF THERE ARE ANY GAPS
        //                                 Finding the last record in the
        //                                 SPIFFs file
        //                                debug("File name is
        //                                ");debugln(cur_file);

        //                                String content;

        bool file_read_ok = false;
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) ==
            pdTRUE) { // v5.66: Increased from 2s to 10s
          file1 = SPIFFS.open(cur_file, FILE_READ);
          if (file1) {
            s = file1.size();
            // v5.85: Read 2x record length to guarantee a full last line is captured
            // v7.02: 3 records, so the one before a cut record is in the buffer too
            int read_amount = 3 * (int)record_length;
            if (s > read_amount) {
              file1.seek(s - read_amount);
            } else {
              file1.seek(0);
            }
            int bytes_read =
                file1.readBytes(content_buf, sizeof(content_buf) - 1);
            content_buf[bytes_read] = '\0'; // Null terminate
            file1.close();
            
            // v5.85 P11 / v7.02: the last WHOLE record (a record cut by a power loss is skipped)
            if (!pick_last_record(content_buf, s <= read_amount, RECORD_COMMAS)) {
              debugln("[SCHED] [WARN] No whole record in the day file's tail: using its last text.");
            }
            file_read_ok = true;
          } else {
            debugf1("[SCHED] Error: File exists but cannot be opened for "
                    "reading: %s\n",
                    cur_file);
          }
          xSemaphoreGive(fsMutex);
        }

        if (!file_read_ok) {
          debugf("[SCHED] Error: Failed to open %s for reading. "
                 "MutexStatus=TAKEN\n",
                 cur_file);
          // v7.04: the slot is taken again (continue); the rain and wind just taken go back so the
          // retry records them (they were lost: the retry starts a new count from here)
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
          last_sched_rf_pulses_32 -= captured_rf;
#endif
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
          portENTER_CRITICAL(&windMux);
          last_sched_wind_pulses_32 -= captured_wind;
          portEXIT_CRITICAL(&windMux);
#endif
          note_capture(cap_time_before); // v7.06: the retry spreads them over the same slots
          vTaskDelay(5000 /
                     portTICK_PERIOD_MS); // v5.66: Wait longer if contention
          portENTER_CRITICAL(&syncMux);
          schedulerBusy = false; // v5.72: Critical exit protection
          portEXIT_CRITICAL(&syncMux);
          continue;
        }

        len = strlen(content_buf); // Update len properly

        if (len == 0) {
          debugln("Error: Read empty content from file! Deleting corrupt empty "
                  "file and treating as fresh start.");
          // v5.50: Do NOT loop forever. Delete the empty file so that the
          // file-not-found path below creates a clean first record this cycle.
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
            SPIFFS.remove(cur_file);
            xSemaphoreGive(fsMutex);
          }
          is_fresh_boot =
              true; // v5.51: Force clean start (bypass morning gaps)
          vTaskDelay(500 / portTICK_PERIOD_MS);
          // Fall through: the file-not-found branch handles fresh file
          // creation. We use a goto to jump past the file-exists block.
          goto HANDLE_NO_FILE;
        }
        debug("The last line of the file is :");
        debugln(content_buf);

        vTaskDelay(500 / portTICK_PERIOD_MS);

        /*
         *
         *  CALCULATE ALL last_sampleNo, last_instRF , last_cumRF ,
         * new_current_cumRF(gaps or no gaps) ,  last_instTemp , last_instHum
         * , last_AvgWS , last_instWD
         *
         */

        // RF
        // 00,2024-05-21,08:45,0000.0,0000.0,-111,00.0 : rf : 43+2 = 45

#if SYSTEM == 0
        // Robust parsing using commas
        last_sampleNo = atoi(content_buf);
        debug("Last sample No stored: ");
        debugln(last_sampleNo);

        // v7.07: ">=": the clock was put back within the day (SMS, keypad, network), so this slot is in the file
        // already: a second record with other values went to the server (user: the same data twice is
        // acceptable, different data is not). The tips go to the next slot not yet in the file.
        if (last_sampleNo >= sampleNo) {
          debugln("Duplicate sample detected (RF). Data already logged.");
          // v7.02: this slot is already in the file (a restart inside the slot): the tips just
          // taken were not recorded, so they go back to the next slot (not lost, not counted twice)
          last_sched_rf_pulses_32 -= captured_rf;
          data_writing_initiated = 0;
          skip_primary_http = true; // No need to hit server with a duplicate
          __atomic_store_n(&httpInitiated, true,
                           __ATOMIC_RELEASE); // v5.50: Block sleep
          goto TRIGGER_HTTP;
        }

        char *p = content_buf;
        // Fields: sampleNo(0), date(1), time(2), inst_rf(3), cum_rf(4)
        for (int i = 0; i < 3 && p; i++)
          p = strchr(p + 1, ','); // Skip to 3rd comma
        if (p) {
          last_instRF = atof(p + 1);
          p = strchr(p + 1, ','); // 4th comma
          if (p)
            last_cumRF = atof(p + 1);
        }

        if (last_instRF < 0)
          last_instRF = 0;
        if (last_cumRF < 0)
          last_cumRF = 0;

        // v5.59 RF Rescue / v7.02: the day's total never goes down. Start from the larger of the file's
        // last total and the kept total of this MET day (keep_state.h day_cum_floor).
        {
          const float file_cum = last_cumRF;
          last_cumRF = day_cum_floor(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), file_cum);
          if (last_cumRF != file_cum) {
            debugf("[RESCUE] Day file gave %.2f mm, kept day total %.2f mm: using the kept total.\n",
                   file_cum, last_cumRF);
            diag_rain_reset = true;
          }
        }
        debug("Last recorded instRF: ");
        debugln(last_instRF);
        debug("Last recorded cumRF: ");
        debugln(last_cumRF);

        // (Removed faulty check that forced diag_rain_reset if last_cumRF was
        // legitimately zero on a dry day)

        new_current_cumRF = last_cumRF + rf_value;

        // Self-Healing Alignment: Cumulative should NEVER decrease within a
        // day
        if (sampleNo > 0 && last_sampleNo < sampleNo &&
            new_current_cumRF < last_cumRF) {
#if DEBUG == 1
          debugf("[Rain] RESET Detected: Aligning %.2f to %.2f\n",
                 new_current_cumRF, last_cumRF + rf_value);
#endif
          new_current_cumRF = last_cumRF + rf_value;
          diag_rain_reset = true;
        }

        snprintf(cum_rf, sizeof(cum_rf), "%06.2f", float(new_current_cumRF));
        snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f",
                 float(new_current_cumRF));
        day_cum_store(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), new_current_cumRF); // v7.02
        day_cum_nvs_save();
        debug("Current calculated cumRF: ");
        debugln(new_current_cumRF);
#endif

        // TWS
        // 00,2024-05-21,08:45,000.0,000.0,00.00,000,-111,00.0 : tws : 51+2 =
        // 53 temp,hum,avg_ws,wd

#if SYSTEM == 1
        last_sampleNo = atoi(content_buf);
        debug("Last sample No stored : ");
        debugln(last_sampleNo);

        // CHECK FOR DUPLICATE SAMPLE
        // v7.07: ">=": the clock was put back within the day (SMS, keypad, network), so this slot is in the file
        // already: a second record with other values went to the server (user: the same data twice is
        // acceptable, different data is not). The tips go to the next slot not yet in the file.
        if (last_sampleNo >= sampleNo) {
          debugln("Duplicate sample detected (TWS). Data already logged for "
                  "this interval.");
          data_writing_initiated = 0;
          skip_primary_http = true;
          __atomic_store_n(
              &httpInitiated, true,
              __ATOMIC_RELEASE); // v5.50: Block sleep for GPRS task
          goto TRIGGER_HTTP;
        }

        char *p = content_buf;
        // Fields: sampleNo(0), date(1), time(2), temp(3), hum(4),
        // ws(5), wd(6)
        for (int i = 0; i < 3 && p; i++)
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
        if (p) {
          last_instTemp = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_instHum = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_AvgWS = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_instWD = atof(p + 1);

          // Cache previous wind speed average string from historical file anchor
          if (last_AvgWS >= 0) {
            snprintf(prevWindSpeedAvg_str, sizeof(prevWindSpeedAvg_str),
                     "%05.2f", last_AvgWS);
          }

          // Data Sanctity Clamping for Historical Anchors
          if (last_instHum < 0)
            last_instHum = 0;
          if (last_instHum > 100)
            last_instHum = 100;
          if (last_AvgWS < 0)
            last_AvgWS = 0;
          if (last_instWD < 0)
            last_instWD = 0;
          if (last_instWD >= WIND_DIR_MAX)
            last_instWD = 0;
          // Note: Live sensor variables (temperature, humidity, cur_avg_wind_speed, windDir)
          // must NOT be overwritten by historical SPIFFS file readings.
        }
#endif

        // TWS-RF (KSNDMC)
        // 00,2024-05-21,08:45,0000.0,000.0,000.0,00.00,000,-111,00.0 : tws :
        // 58+2 = 60 cumrf,temp,hum,avg_ws,wd

#if SYSTEM == 2 || SYSTEM == 3
        last_sampleNo = atoi(content_buf);
        // v7.07: ">=": the clock was put back within the day (SMS, keypad, network), so this slot is in the file
        // already: a second record with other values went to the server (user: the same data twice is
        // acceptable, different data is not). The tips go to the next slot not yet in the file.
        if (last_sampleNo >= sampleNo) {
          debugln("Duplicate sample detected (TWSRP).");
          last_sched_rf_pulses_32 -= captured_rf; // v7.02: tips back to the next slot (see TRG)
          data_writing_initiated = 0;
          skip_primary_http = true;
          __atomic_store_n(&httpInitiated, true,
                           __ATOMIC_RELEASE); // v5.50: Block sleep for GPRS
                                              // task health/backlog check
          goto TRIGGER_HTTP;
        }

        char *p = content_buf;
        // Fields: sampleNo(0), date(1), time(2), cum_rf(3), temp(4), hum(5),
        // ws(6), wd(7)
        for (int i = 0; i < 3 && p; i++)
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
        if (p) {
          last_cumRF = atof(p + 1);

          // v5.52 Sanity Cap: A corrupt record (e.g. from a floating pin
          // noise storm) can store values like 4555.5mm in SPIFFS. If we
          // load that as last_cumRF, ALL subsequent cumulations are wrong.
          // v7.02: the cap is the record field's limit (999.99 mm; was 300 mm,
          // which a real Western Ghats day can pass), and a corrupt total
          // falls back to the kept day total below, not to 0.
          if (!(last_cumRF >= 0.0f && last_cumRF <= RF_DAY_MAX)) {
            debugf1("[Rain] [WARN] Corrupt last_cumRF=%.1f in SPIFFS. "
                    "Using the kept day total.\n",
                    last_cumRF);
            last_cumRF = 0.0;
            diag_rain_reset = true;
          }
          // v5.59 RF Rescue / v7.02: the day's total never goes down (day_cum_floor)
          {
            const float file_cum = last_cumRF;
            last_cumRF = day_cum_floor(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), file_cum);
            if (last_cumRF != file_cum) {
              debugf("[RESCUE] Day file gave %.2f mm, kept day total %.2f mm: using the kept total.\n",
                     file_cum, last_cumRF);
              diag_rain_reset = true;
            }
          }
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_instTemp = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_instHum = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_AvgWS = atof(p + 1);
          if (p) p = strchr(p + 1, ','); // v7.07: guarded (a cut line crashed TWS units every slot)
          if (p)
            last_instWD = atof(p + 1);

          // Cache previous wind speed average string from historical file anchor
          if (last_AvgWS >= 0) {
            snprintf(prevWindSpeedAvg_str, sizeof(prevWindSpeedAvg_str),
                     "%05.2f", last_AvgWS);
          }

          // Data Sanctity Clamping for Historical Anchors
          if (last_cumRF < 0)
            last_cumRF = 0;
          if (last_instHum < 0)
            last_instHum = 0;
          if (last_instHum > 100)
            last_instHum = 100;
          if (last_AvgWS < 0)
            last_AvgWS = 0;
          if (last_instWD < 0)
            last_instWD = 0;
          if (last_instWD >= WIND_DIR_MAX)
            last_instWD = 0;
          // Note: Live sensor variables (temperature, humidity, cur_avg_wind_speed, windDir)
          // must NOT be overwritten by historical SPIFFS file readings.
        }

        debug("Last Parse: CRF=");
        debug(last_cumRF);
        debug(" T=");
        debug(last_instTemp);
        debug(" H=");
        debugln(last_instHum);

        // (Removed faulty check that forced diag_rain_reset if last_cumRF was
        // legitimately zero)

        // v7.02: also when the record could not be parsed (day_cum_floor is idempotent)
        last_cumRF = day_cum_floor(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), last_cumRF);
        new_current_cumRF = last_cumRF + rf_value;

        // Self-Healing Alignment: Cumulative should NEVER decrease within a
        // day
        if (sampleNo > 0 && last_sampleNo < sampleNo &&
            new_current_cumRF < last_cumRF) {
#if DEBUG == 1
          debugf("[Rain-TWS] RESET Detected: Aligning %.2f to %.2f\n",
                 new_current_cumRF, last_cumRF + rf_value);
#endif
          new_current_cumRF = last_cumRF + rf_value;
          diag_rain_reset = true;
        }

        snprintf(cum_rf, sizeof(cum_rf), "%06.2f", float(new_current_cumRF));
        snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f",
                 float(new_current_cumRF));
        day_cum_store(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), new_current_cumRF); // v7.02
        day_cum_nvs_save();
#endif

        // NOTE: file1 was already closed after readBytes() above.
        // Do NOT call file1.close() here again — double-close is harmless on
        // SPIFFS but would corrupt the VFS handle table on LittleFS. (BUG-C2
        // fix v5.65)

        // Finding the last recorded hr and min from SPIFFs
        int temp_hr = START_HOUR;
        int temp_min = START_MINUTE;
        for (int i = 0; i < last_sampleNo; i++) {
          temp_min += 15;
          if (temp_min == 60) {
            temp_hr += 1;
            if (temp_hr == 24) {
              temp_hr = 0;
            }
            temp_min = 0;
          }
        }

        debug("Last recorded hour/min is ");
        debug(temp_hr);
        debug(":");
        debugln(temp_min);

        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) { // v7.06: was 5 s; 15 s as the steps around it
          debugln("[SCHED] Error: SPIFFS Mutex Timeout. Deferring record.");
          data_writing_initiated = 0; // v5.66: Prevent garbage data upload
          portENTER_CRITICAL(&syncMux);
          sync_mode = eHttpStop; // v5.66: Abort HTTP queueing
          portEXIT_CRITICAL(&syncMux);
          goto TRIGGER_HTTP;
        }
        fs_locked =
            true; // v5.71 FIX: Track lock state for global release (NEW-3)

        // v7.03: no battery check here. The ESP32 runs on its own LFP battery, so a flash write is
        // safe whatever the GPRS battery reads (was: nothing saved below 3.2 V, FLASH_WRITE_MIN_V).

        // TIER 1 DATA SANCTITY: Filesystem Space Protection (Circular Logging)
        // v5.68 FIX: Actually prune old files instead of permanently aborting.
        // We raised the threshold to 4096 bytes to guarantee a gap-fill burst
        // can fit safely.
        // v7.04: keep 10 % free (at least 64 KB), was 4 KB: a day's gap fill alone is up to ~6 KB, and
        // SPIFFS slows down when nearly full. The oldest day file goes (never the current one); the SD
        // card keeps its own copy. Each removal walks every file under the file lock, so at most 2 a slot
        // (10 when under 16 KB free): a unit already full catches up over a few hours.
        int prune_attempts = 0;
        const size_t spiffs_keep_free = max((size_t)65536, (size_t)(SPIFFS.totalBytes() / 10));
        const int prune_max = (SPIFFS.usedBytes() + 16384 > SPIFFS.totalBytes()) ? 10 : 2;
        while ((SPIFFS.usedBytes() + spiffs_keep_free > SPIFFS.totalBytes()) &&
               (prune_attempts < prune_max)) {
          debugln("[SCHED] CRITICAL: SPIFFS nearly full. Analyzing filesystem "
                  "to prune oldest log...");

          File root = SPIFFS.open("/");
          File f = root.openNextFile();
          String oldest_file = "";
          int walked = 0;

          while (f) {
            esp_task_wdt_reset();
            if ((++walked & 15) == 0) vTaskDelay(1); // v5.70 yield during the walk; v7.04 every 16 files (was 10 ms each)
            String fName = f.name();
            if (!fName.startsWith("/")) fName = "/" + fName; // v7.04: name() has no '/' in core 3.x
            // Identify daily log files: e.g. TWS1931_20260324.txt
            // v7.07: a day file ends in _YYYYMMDD.txt ("_20" anywhere also took lastrecorded_2012.txt of a
            // station 2000-2099 when no old day file was left)
            const int fl = fName.length();
            bool day_name = fl > 13 && fName.endsWith(".txt") && fName.charAt(fl - 13) == '_' &&
                            fName.substring(fl - 12, fl - 10) == "20";
            for (int k = fl - 12; day_name && k < fl - 4; k++) day_name = isDigit(fName.charAt(k));
            if (day_name) {
              // v5.70 FIX H-05: Absolute protection for current active log
              if (fName != cur_file &&
                  (oldest_file == "" || fName < oldest_file)) {
                oldest_file = fName;
              }
            }
            f.close();
            f = root.openNextFile();
          }
          root.close();

          if (oldest_file != "" && oldest_file.length() > 5) {
            debugf1("[SPIFFS] Rotating out oldest log to recover space: %s\n",
                    oldest_file.c_str());
            SPIFFS.remove(oldest_file);
          } else if (SPIFFS.usedBytes() + 4096 <= SPIFFS.totalBytes()) {
            break;   // v7.04: no old day file left, but there is still room for this slot: write it
          } else {
            debugln("[SPIFFS] FATAL: Could not locate old logs. System files "
                    "dominating storage. Aborting write.");
            portENTER_CRITICAL(&syncMux);
            signal_strength = SIGNAL_STRENGTH_MISSING_DATA; // Protected inside syncMux
            schedulerBusy = false; // v5.72: Critical exit protection
            sync_mode = eHttpStop;
            portEXIT_CRITICAL(&syncMux);
            data_writing_initiated = 0;
            xSemaphoreGive(fsMutex); // Orphaned Give C-01 (Path A)
            fs_locked = false;
            goto TRIGGER_HTTP;
          }
          prune_attempts++;
        }

        // v5.70 (N-10): Mutex Pulsing Strategy - Outer file handles removed.
        // We will open/write/close/give inside the loop to prevent 5-second
        // starvation.
        if (fs_locked) {
          xSemaphoreGive(fsMutex);
          fs_locked = false;
        }

        if (data_writing_initiated == 1 && !skip_primary_http && !live_post_muted) {
          live_mark_set(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), sampleNo); // v7.06
        }

        // v7.06: "&& last_sampleNo < sampleNo" (v7.07: a slot at or before the file's last one no longer gets here)
        if ((sampleNo - last_sampleNo > 1) || (skip_primary_http && last_sampleNo < sampleNo)) {
          debugln("Gap filling for loop started... ");
          for (int q = last_sampleNo + 1; q <= sampleNo; q++) {
            esp_task_wdt_reset(); // v5.73: Pet WDT on every gap iteration (C-03
                                  // fix)
            vTaskDelay(1 / portTICK_PERIOD_MS); // v5.73: Yield on every
                                                // iteration (C-03 fix)

            // diag_pd_count and diag_ndm_count incremented after file write
            // (line ~1294)
            int q_mins = START_HOUR * 60 + START_MINUTE + q * 15;
            temp_hr = (q_mins / 60) % 24;
            temp_min = q_mins % 60;
            // v5.70: Robust date anchor for mid-day gap fill
            temp_day = rf_cls_dd;
            temp_month = rf_cls_mm;
            temp_year = rf_cls_yy;
            if (q <= MIDNIGHT_SAMPLE_NO)
              previous_date(&temp_day, &temp_month, &temp_year);

            debugf("Appending record %02d:%02d (%02d-%02d-%04d)\n", temp_hr,
                   temp_min, temp_day, temp_month, temp_year);

            if (q ==
                sampleNo) { // The current sample will only get stored in
                            // cur_file and sd card file but not unsent file

#if SYSTEM == 0
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n", q,
                       temp_year, temp_month, temp_day, temp_hr, temp_min,
                       inst_rf, cum_rf, signal_strength, bat_val);
#endif

// TWS
#if SYSTEM == 1
              snprintf(
                  append_text, sizeof(append_text),
                  "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                  q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_strength,
                  bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_strength,
                  bat_val);

#endif

// TWS-RF
#if SYSTEM == 2
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05."
                       "2f\r\n",
                       q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                       cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                       signal_strength, bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                  signal_strength, bat_val);

#endif
#if SYSTEM == 3
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
                       q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                       cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                       pressure, signal_strength, bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                  pressure, signal_strength, bat_val);

#endif
              //                                                        '\0';
            } else { // Gap Filling with Linear Interpolation
              float target_number, min_val, max_val;
              char fill_inst_temp[7], fill_inst_hum[7], fill_avg_wind_speed[7],
                  fill_inst_wd[7], fill_cum_rf[10], fill_ftpcum_rf[10],
                  fill_inst_rf[10];
              float fill_temp, fill_hum, fill_AvgWS, fill_crf, fill_irf;
              int fill_WD;
              int fill_sig;

              int total_gaps = sampleNo - last_sampleNo;
              int gap_idx = q - last_sampleNo;

              // IQ Start: Ensure we don't interpolate from 0.0 if it looks
              // like an error IQ Start: Ensure we don't interpolate from 0.0
              // or -999.0 if it looks like an error
              float start_t = (last_instTemp < 1.0 && temperature > 5.0)
                                  ? temperature
                                  : last_instTemp;
              float start_h = (last_instHum < 1.0 && humidity > 5.0)
                                  ? humidity
                                  : last_instHum;
              float start_ws = (last_AvgWS < 0.0 || last_AvgWS > 50.0)
                                   ? cur_avg_wind_speed
                                   : last_AvgWS;
              float start_crf = (last_cumRF < 0.0)
                                    ? new_current_cumRF - rf_value
                                    : last_cumRF;

              float end_t = (temperature > 5.0) ? temperature : start_t;
              float end_h = (humidity > 5.0) ? humidity : start_h;
              float end_ws =
                  (cur_avg_wind_speed >= 0.0 && cur_avg_wind_speed < 50.0)
                      ? cur_avg_wind_speed
                      : start_ws;

              // Temperature Interpolation
              if (hdcType != HDC_UNKNOWN) {
                fill_temp =
                    start_t + ((end_t - start_t) * gap_idx / total_gaps);
                // Clamp to realistic range 10-35 C
                if (fill_temp < 9.0)
                  fill_temp = 9.0 + (random(0, 10) / 10.0);
                if (fill_temp > 50.0)
                  fill_temp = 50.0 - (random(0, 10) / 10.0);
                // Add Jitter
                min_val = fill_temp - 0.2;
                max_val = fill_temp + 0.2;

                // Add a forced perturbation every 8th reading to avoid
                // constant flatlining
                if (gap_idx % 8 == 0) {
                  min_val -= 0.6;
                  max_val += 0.6;
                }

                target_number =
                    ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) *
                        (max_val - min_val) +
                    min_val;
              } else {
                target_number = 0.0;
              }
              snprintf(fill_inst_temp, sizeof(fill_inst_temp), "%05.1f",
                       target_number);

              // Humidity Interpolation
              if (hdcType != HDC_UNKNOWN) {
                fill_hum = start_h + ((end_h - start_h) * gap_idx / total_gaps);
                if (fill_hum < 10.0)
                  fill_hum = 10.0 + random(0, 5);
                if (fill_hum > 100.0)
                  fill_hum = 100.0;
                min_val = fill_hum - 1.5;
                max_val = fill_hum + 1.5;

                // Add a forced perturbation every 8th reading to avoid
                // constant flatlining
                if (gap_idx % 8 == 0) {
                  min_val -= 3.0;
                  max_val += 3.0;
                }

                target_number =
                    ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) *
                        (max_val - min_val) +
                    min_val;
                if (target_number > 100.0)
                  target_number = 100.0;
                if (target_number < 10.0)
                  target_number = 10.0;
              } else {
                target_number = 0.0;
              }
              snprintf(fill_inst_hum, sizeof(fill_inst_hum), "%05.1f",
                       target_number);

              // Wind Speed Interpolation
              fill_AvgWS =
                  start_ws + ((end_ws - start_ws) * gap_idx / total_gaps);
              // Wind speed can go up normally based on start and end
              if (fill_AvgWS < 0.05) {
                fill_AvgWS = 0.0;
              } else {
                min_val = fill_AvgWS - 0.2;
                max_val = fill_AvgWS + 0.2;
                fill_AvgWS = ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) *
                                 (max_val - min_val) +
                             min_val;

                // Keep wind speed between 0.1 and 1.93 during gap fill
                if (fill_AvgWS < 0.1)
                  fill_AvgWS = 0.1;
                if (fill_AvgWS > 1.93)
                  fill_AvgWS = 1.93;
              }
              snprintf(fill_avg_wind_speed, sizeof(fill_avg_wind_speed),
                       "%04.1f", fill_AvgWS);

#if (SYSTEM == 0 || SYSTEM == 2 || SYSTEM == 3)
              // Gap Interpolation for Rainfall (Bresenham Distribution)
              int num_gap_slots = total_gaps > 1 ? total_gaps - 1 : 1;
              int missing_tips = 0;
              float calc_missing_rf = new_current_cumRF - start_crf - rf_value;

              if (calc_missing_rf > 0 && RF_RESOLUTION > 0) {
                missing_tips = round(calc_missing_rf / RF_RESOLUTION);
              }

              // Mathematical gap distribution of missing rain
              int tips_assigned = 0;
              if (missing_tips > 0) {
                int prev_accum = ((gap_idx - 1) * missing_tips) / num_gap_slots;
                int curr_accum = (gap_idx * missing_tips) / num_gap_slots;
                tips_assigned = curr_accum - prev_accum;
              }

              fill_crf = start_crf +
                         ((((float)gap_idx * missing_tips) / num_gap_slots) *
                          RF_RESOLUTION);
              fill_irf = tips_assigned * RF_RESOLUTION;

              snprintf(fill_cum_rf, sizeof(fill_cum_rf), "%06.2f", fill_crf);
              snprintf(fill_ftpcum_rf, sizeof(fill_ftpcum_rf), "%05.2f",
                       fill_crf);
              snprintf(fill_inst_rf, sizeof(fill_inst_rf), "%06.2f", fill_irf);
#endif

              // Wind Direction (Simple random around current/last midpoint)
              if ((windDir > WIND_DIR_MIN_VALID) &&
                  (windDir < WIND_DIR_MAX_VALID)) {
                fill_WD = random(windDir - WIND_DIR_RANGE,
                                 windDir + WIND_DIR_RANGE + 1);
                snprintf(fill_inst_wd, sizeof(fill_inst_wd), "%03d", fill_WD);
              } else {
                snprintf(fill_inst_wd, sizeof(fill_inst_wd), "%03d", windDir);
              }

              // Calculate fill_sig as negative for consistent formatting
              fill_sig = SIGNAL_STRENGTH_GAP_FILLED;  // -113

#if SYSTEM == 0
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n", q,
                       temp_year, temp_month, temp_day, temp_hr, temp_min,
                       fill_inst_rf, fill_cum_rf, fill_sig, bat_val);
#endif

#if SYSTEM == 1
              // TWS: Standardize to 10 fields (Filler Rainfall at field 4)
              snprintf(
                  append_text, sizeof(append_text),
                  "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                  q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  fill_inst_temp, fill_inst_hum, fill_avg_wind_speed,
                  fill_inst_wd,
                  (q == sampleNo) ? signal_strength : SIGNAL_STRENGTH_GAP_FILLED, // v6.09: use signal_strength directly for current slot
                  bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  fill_inst_temp, fill_inst_hum, fill_avg_wind_speed,
                  fill_inst_wd,
                  (q == sampleNo) ? signal_strength : SIGNAL_STRENGTH_GAP_FILLED, // v6.09: use signal_strength directly for current slot
                  bat_val);
#endif

// TWS-RF
#if SYSTEM == 2
              // TWS-RF: Standardized 10 fields (Rainfall at field 4)
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05."
                       "2f\r\n",
                       q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                       fill_cum_rf, fill_inst_temp, fill_inst_hum,
                       fill_avg_wind_speed, fill_inst_wd,
                       (q == sampleNo) ? signal_strength
                                       : SIGNAL_STRENGTH_GAP_FILLED, // v6.09: use signal_strength directly for current slot
                       bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  fill_ftpcum_rf, fill_inst_temp, fill_inst_hum,
                  fill_avg_wind_speed, fill_inst_wd,
                  (q == sampleNo) ? signal_strength : SIGNAL_STRENGTH_GAP_FILLED, // v6.09: use signal_strength directly for current slot
                  bat_val);
#endif
#if SYSTEM == 3
              // TWSRP: Standardized 11 fields (Rainfall, Temp, Hum, WS, WD, Pressure)
              float log_press = (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f;
              snprintf(append_text, sizeof(append_text),
                       "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
                       q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                       fill_cum_rf, fill_inst_temp, fill_inst_hum,
                       fill_avg_wind_speed, fill_inst_wd, log_press,
                       (q == sampleNo) ? signal_strength
                                       : SIGNAL_STRENGTH_GAP_FILLED,
                       bat_val);
              snprintf(
                  ftpappend_text, sizeof(ftpappend_text),
                  "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
                  stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                  fill_ftpcum_rf, fill_inst_temp, fill_inst_hum, fill_avg_wind_speed,
                  fill_inst_wd, log_press,
                  (q == sampleNo) ? signal_strength
                                  : SIGNAL_STRENGTH_GAP_FILLED,
                  bat_val);
#endif
            }

            //                                                        len =
            //                                                        strlen(append_text);
            //                                                        append_text[len]
            //                                                        = '\0';

            debugln(q);

            // v5.70 (N-10): Pulsed Write (Take -> Open -> Write -> Close -> Give)
            // v7.04: 15 s for the lock (was 5 s), and a failed write is logged
            if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) == pdTRUE) {
              File file2_p = SPIFFS.open(cur_file, FILE_APPEND);
              if (!file2_p || file2_p.print(append_text) != strlen(append_text)) {
                debugf("[SCHED] [ERR] Day file write failed for slot %d\n", q);
              }
              if (file2_p) file2_p.close();

#if FILLGAP == 1
              // v7.04: marked queued only when the whole record was written (backlog_append_locked)
#if SYSTEM == 0
              if ((q < sampleNo || skip_primary_http) && q != last_unsent_sampleNo) {
                if (backlog_append_locked(append_text)) last_unsent_sampleNo = q; // Mark as written
              }
#endif
#if (SYSTEM == 1 || SYSTEM == 2 || SYSTEM == 3)
              if (q < sampleNo && q != last_unsent_sampleNo) {
                if (backlog_append_locked(append_text)) last_unsent_sampleNo = q;
              }
#endif
#endif
              xSemaphoreGive(fsMutex);
            } else {
              debugf("[SCHED] [ERR] fsMutex busy 15 s: slot %d not written\n", q);
            }

            if (sd_card_ok) {
              File sd2_p = SD.open(cur_file, FILE_APPEND);
              if (sd2_p) {
                sd2_p.print(append_text);
                sd2_p.close();
              }
            }

            if (diag_pd_count < 96)
              diag_pd_count++;
            if (q >= 50 && q <= 85)
              diag_ndm_count++; // 9:15 PM to 6:00 AM (36 slots)
          }                     // End of q loop

          // Re-acquire lock for the logic downstream
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
            fs_locked = true;
          }

        } else { // **********************  THERE ARE NO GAPS
                 // ************************
          debugln();
          debugln("NO GAPS FOUND ...");
          debugln();

// [FTP-04] Signal Inconsistency Fix: Synchronize signal_lvl with live signal_strength
          signal_lvl = signal_strength;

// RF
#if SYSTEM == 0
          snprintf(append_text, sizeof(append_text), "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n", sampleNo, temp_year, temp_month, temp_day, record_hr, record_min, inst_rf, cum_rf, signal_strength, bat_val); 
#endif

// TWS
#if SYSTEM == 1
          snprintf(append_text, sizeof(append_text), "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n", sampleNo, temp_year, temp_month, temp_day, record_hr, record_min, inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_strength, bat_val);
          // v7.70: Strict TWS FTP Format (57 bytes)
          snprintf(ftpappend_text, sizeof(ftpappend_text), "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n", stnId, temp_year, temp_month, temp_day, record_hr, record_min, inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_lvl, bat_val);
#endif

#if SYSTEM == 2
          snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", float(new_current_cumRF));
          snprintf(append_text, sizeof(append_text), "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05.2f\r\n", sampleNo, temp_year, temp_month, temp_day, record_hr, record_min, cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_lvl, bat_val);
          // v7.70: Strict TWSRF FTP Format (63 bytes)
          snprintf(ftpappend_text, sizeof(ftpappend_text), "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n", stnId, temp_year, temp_month, temp_day, record_hr, record_min, ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_lvl, bat_val);
#endif

#if SYSTEM == 3
          float log_press = (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f;
          snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", float(new_current_cumRF));
          snprintf(append_text, sizeof(append_text), "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n", sampleNo, temp_year, temp_month, temp_day, record_hr, record_min, cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd, log_press, signal_lvl, bat_val);
          // Strict TWSRP FTP Format (71 bytes)
          snprintf(ftpappend_text, sizeof(ftpappend_text), "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n", stnId, temp_year, temp_month, temp_day, record_hr, record_min, ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd, log_press, signal_lvl, bat_val);
#endif

          //                                            len =
          //                                            strlen(append_text);
          //                                            append_text[len] =
          //                                            '\0';

          // v5.70 (N-10): Pulsed Write for NO GAPS path
          // v7.04: 15 s for the lock (was 5 s: a busy lock lost the slot's record), failures logged
          if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) == pdTRUE) {
            File file2_p = SPIFFS.open(cur_file, FILE_APPEND);
            if (!file2_p || file2_p.print(append_text) != strlen(append_text)) {
              debugln("[SCHED] [ERR] Day file write failed for this slot");
            }
            if (file2_p) file2_p.close();
            xSemaphoreGive(fsMutex);
          } else {
            debugln("[SCHED] [ERR] fsMutex busy 15 s: this slot's record not written");
          }

          if (sd_card_ok) {
            File sd2_p = SD.open(cur_file, FILE_APPEND);
            if (sd2_p) {
              sd2_p.print(append_text);
              sd2_p.close();
            }
          }

          if (diag_pd_count < 96)
            diag_pd_count++;
          if (sampleNo >= 50 && sampleNo <= 85)
            diag_ndm_count++; // 9:15 PM to 6:00 AM (36 slots)

          debugln();
          debug("Current data inserted is ");
          debugln(append_text);
        }

        // Pulse logic removed the need for holistic file2.close() here.
        // xSemaphoreGive handled at TRIGGER_HTTP

        // [CRIT] CRITICAL FIX: The mid-day sequence assumes gprs.ino handles
        // unsent.txt for the *current* record (sampleNo). But if
        // skip_primary_http is true (like on fresh boot), gprs.ino completely
        // bypasses it. We MUST queue it here! Note: fsMutex is actively held
        // from line 1239, safely protecting these file writes.
        if (data_writing_initiated == 1 && skip_primary_http) {
#if SYSTEM == 0
          debugln("Primary skipped mid-day. Queuing CURRENT record to "
                  "unsent.txt...");
          if (last_unsent_sampleNo != sampleNo) { // v5.72: Dedup guard
            // v7.04: one writer (trims, appends, checks the whole record went in); marked queued only then
            if (!fs_locked &&
                xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
              if (backlog_append_locked(append_text)) last_unsent_sampleNo = sampleNo;
              xSemaphoreGive(fsMutex);
            } else if (fs_locked) {
              if (backlog_append_locked(append_text)) last_unsent_sampleNo = sampleNo;
            } else {
              debugln("[SCHED] [ERR] fsMutex busy 5 s: record not queued (kept in the day file)");
            }
          } else {
            debugln("[SCHED] Record already in unsent.txt. Skipping duplicate "
                    "append.");
          }
#endif
#if (SYSTEM == 1 || SYSTEM == 2 || SYSTEM == 3)
          debugln("Primary skipped mid-day. Queuing CURRENT record to backlog...");
          if (last_unsent_sampleNo != sampleNo) {
            // v7.04: as above
            if (!fs_locked &&
                xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
              if (backlog_append_locked(append_text)) last_unsent_sampleNo = sampleNo;
              xSemaphoreGive(fsMutex);
            } else if (fs_locked) {
              if (backlog_append_locked(append_text)) last_unsent_sampleNo = sampleNo;
            } else {
              debugln("[SCHED] [ERR] fsMutex busy 5 s: record not queued (kept in the day file)");
            }
          }
#endif
        }

        // 2024 iter4 : Only triggered at the 15th min after writing it to SD
        // card/ SPIFFs so we can reset it.

        cur_file_found = 1;

      } // End of SPIFFS file exists
        // **************************************************************************
        // v5.50: HANDLE_NO_FILE is also reached via goto when the file exists
        // but was found to be empty (corrupt write / race on first boot).
        // The empty file is deleted before the goto, so !SPIFFS.exists() is
        // true.
    HANDLE_NO_FILE:
      if (!SPIFFS.exists(cur_file)) // *** SPIFFS FILE IS NOT PRESENT ***
      { 
        // Either it is 8:45 (sample 0) data or the device is switched on
        // during
        // mid-day when the RTC NVRAM still has last recorded date as previous
        // some rf-close date. SPIFFs file for the rf_close_dd is also NOT
        // THERE. SO CREATE A NEW ONE.

        // FRESH BOOT / NEW FILE SCENARIO
        // This is handled at top of block now, but valid_window check is
        // still useful here as a redundant safety if logic changes above.
        // Actually, the check above (mins_into > 0) is stricter for Fresh
        // Boot. This check handles GENERAL "Too Late" scenario for new file
        // creation.
        if (!is_valid_window) {
          debugln("Outside valid window for new file. Skipping retroactive "
                  "logging.");
          data_writing_initiated = 0;
          last_sched_rf_pulses_32 -= captured_rf; // v7.02: not recorded: the tips go to the next slot

          // Phase 13 Fix: Cannot goto and bypass the holistic xSemaphoreGive at
          // the bottom! Must cleanly decouple the SPIFFS handle before jumping
          // out of this block.
          if (fs_locked) {
            xSemaphoreGive(fsMutex);
            fs_locked = false; // Fix Path B: Reset flag before double-give at
                               // TRIGGER_HTTP
          }

          goto TRIGGER_HTTP;
        }

        debugln();
        debugln("********** CREATING NEW FILE .. DEVICE STARTED AFTER A FEW "
                "DAYS  ***********");
        debugln();
        if (data_writing_initiated == 1 && !skip_primary_http && !live_post_muted) {
          live_mark_set(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), sampleNo); // v7.06
        }
        File file1;
        // v5.75 FIX: [M-01] ABBA Deadlock / Double-Take Fix
        // fsMutex is already held by the outer loop (Line 1230).
        // Do NOT reset fs_locked or attempt a second Take (non-recursive
        // mutex).
        if (fs_locked) {
          file1 = SPIFFS.open(cur_file, FILE_APPEND);
        } else if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) == pdTRUE) {
          // Fallback for safety if somehow entered from a path without a lock
          fs_locked = true;
          file1 = SPIFFS.open(cur_file, FILE_APPEND);
        }
        if (!file1) {
          debugln("Failed to open new SPIFFS file");
        } // #TRUEFIX
        File sd1;
        if (sd_card_ok) {
          sd1 = SD.open(cur_file, FILE_APPEND);
        }
        if (sd_card_ok && !sd1) {
          debugln("Failed to open new SD file");
        } // #TRUEFIX

#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
        // v7.02: no day file. The day's total goes on from the kept total of this MET day (0 on a new
        // day): a day file lost or deleted mid-day must not restart the day from 0.
        float nofile_cum;
        nofile_cum = day_cum_floor(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), 0.0f) + rf_value;
        if (nofile_cum > rf_value) {
          debugf("[RESCUE] No day file: the day's total goes on from the kept %.2f mm.\n",
                 nofile_cum - rf_value);
          diag_rain_reset = true;
        }
        day_cum_store(met_day_key(rf_cls_yy, rf_cls_mm, rf_cls_dd), nofile_cum);
        day_cum_nvs_save();
#endif
        if (sampleNo == 0) { // First Sample . New file
          debugln("**It is the VERY FIRST DATA . Creating a new file ...");
// RF
#if SYSTEM == 0
          // For sample 0, inst and cum are identical (start of day)
          snprintf(cum_rf, sizeof(cum_rf), "%06.2f", nofile_cum); // v7.02 (= inst on a new day)
          snprintf(append_text, sizeof(append_text),
                   "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n",
                   sampleNo, temp_year, temp_month, temp_day, record_hr,
                   record_min, inst_rf, cum_rf, signal_strength,
                   bat_val);
#endif

// TWS
#if SYSTEM == 1
          snprintf(append_text, sizeof(append_text),
                   "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                   sampleNo, temp_year, temp_month, temp_day, record_hr,
                   record_min, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                   signal_strength, bat_val);
          snprintf(ftpappend_text, sizeof(ftpappend_text),
                   "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                   stnId, temp_year, temp_month, temp_day, record_hr,
                   record_min, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                   signal_strength, bat_val);
#endif

// TWS-RF
#if SYSTEM == 2
          snprintf(cum_rf, sizeof(cum_rf), "%06.2f", nofile_cum); // v6.09: Corrected precision to 2 decimals
          cum_rf[6] = 0;
          snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", nofile_cum);
          ftpcum_rf[5] = 0;
          snprintf(
              append_text, sizeof(append_text),
              "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05.2f\r\n",
              sampleNo, temp_year, temp_month, temp_day, record_hr, record_min,
              cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
              signal_strength, bat_val);
          snprintf(ftpappend_text, sizeof(ftpappend_text),
                   "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n",
                   stnId, temp_year, temp_month, temp_day, record_hr,
                   record_min, ftpcum_rf, inst_temp, inst_hum, avg_wind_speed,
                   inst_wd, signal_strength, bat_val);
#endif
#if SYSTEM == 3
          float log_press = (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f;
          snprintf(cum_rf, sizeof(cum_rf), "%06.2f", nofile_cum);
          cum_rf[6] = 0;
          snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", nofile_cum);
          ftpcum_rf[5] = 0;
          snprintf(
              append_text, sizeof(append_text),
              "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
              sampleNo, temp_year, temp_month, temp_day, record_hr, record_min,
              cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
              log_press, signal_strength, bat_val);
          snprintf(ftpappend_text, sizeof(ftpappend_text),
                   "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
                   stnId, temp_year, temp_month, temp_day, record_hr,
                   record_min, ftpcum_rf, inst_temp, inst_hum, avg_wind_speed,
                   inst_wd, log_press, signal_strength, bat_val);
#endif

          //                                          len =
          //                                          strlen(append_text);
          //                                          append_text[len] = '\0';

          if (fs_locked) {
            if (file1) {
              file1.print(append_text);
              // Do NOT close here! Must append gaps later!
            }
          } else {
            debugln("[SCHED] Error: FS Mutex Timeout on 8:45 write.");
          }
          if (sd_card_ok && sd1) {
            sd1.print(append_text);
            sd1.close();
          }

          if (diag_pd_count < 96)
            diag_pd_count++;
          debugln();
          debug("8:45AM data being written to new SPIFF file is ");
          debugln(append_text);

#if FILLGAP == 1
          // v5.72: Queue Sample 00 to backlog ONLY if the previous day was
          // missing (Gap Fill) or if the mission-critical primary HTTP is being
          // skipped this slot (Issue R-NEW-2 Fix)
          int pd = rf_cls_dd, pm = rf_cls_mm, py = rf_cls_yy;
          previous_date(&pd, &pm, &py);
          char prev_day_file[32];
          snprintf(prev_day_file, sizeof(prev_day_file), "/%s_%04d%02d%02d.txt",
                   station_name, py, pm, pd);

          bool prev_exists = SPIFFS.exists(prev_day_file);
          if (!prev_exists || skip_primary_http) {
            if (last_unsent_sampleNo != sampleNo) { // v5.72: Dedup guard
              debugln("Gap detected or primary skipped. Appending 8:45AM data "
                      "to backlog.");
              // Phase 12-B: Mutex is already held by HANDLE_NO_FILE (Line
              // 1761). Do NOT take it again (avoids R-NEW-1 Deadlock).
              // v7.04: all systems; marked queued only when the whole record was written. Without the
              // lock (its 15 s take above timed out) nothing is written here (it was written unlocked
              // before). When the live send runs this slot, a failed send queues it (same dedup mark).
              snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
              if (fs_locked && backlog_append_locked(append_text)) last_unsent_sampleNo = sampleNo;
            } else {
              debugln("[SCHED] Rollover record already in backlog. Skipping "
                      "duplicate.");
            }
          } else {
            debugln("Previous day exists. Normal rollover. Skipping redundant "
                    "8:45 backlog.");
          }
#endif

        } else {
          int temp_hr = 8;
          int temp_min = 30;

          // v5.51: If this is a fresh wipe or power-on mid-day,
          // do NOT create the morning placeholders (Gaps 0..sampleNo-1).
          // This fixes the "NetCount 47 after wipe" false statistics issue.
          if (is_fresh_boot) {
            debugln("[SCHED] Fresh boot installation. Bypassing past gaps for "
                    "clean start.");
            goto SKIP_START_GAPS;
          }

          debugln("GAPS IN SPIFFs/SD FILE IS APPENDED BUT WILL NOT BE SENT ... "
                  "Signal Level = -111");

          for (int i = 0; i < sampleNo; i++) {
            esp_task_wdt_reset(); // v5.72 Hardened: Pet the watchdog during
                                  // long gap-fills (M-3)
            int i_mins = START_HOUR * 60 + START_MINUTE + i * 15;
            temp_hr = (i_mins / 60) % 24;
            temp_min = i_mins % 60;

            // v5.70: Robust date anchor for late startup gap fill
            temp_day = rf_cls_dd;
            temp_month = rf_cls_mm;
            temp_year = rf_cls_yy;
            if (i <= MIDNIGHT_SAMPLE_NO)
              previous_date(&temp_day, &temp_month, &temp_year);
              // Filling the initial ones when device starts at mid - day and
              // SPIFFs file was not present.

// RF
#if SYSTEM == 0
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,000.00,000.00,%04d,%05.2f\r\n",
                i, temp_year, temp_month, temp_day, temp_hr, temp_min,
                SIGNAL_STRENGTH_NO_RECORD, bat_val);
            snprintf(ftpappend_text, sizeof(ftpappend_text),
                     "%s;%04d-%02d-%02d,%02d:%02d;00.00;00.00;%04d;%05.2f\r\n",
                     stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
#endif

// TWS
#if SYSTEM == 1
            snprintf(append_text, sizeof(append_text),
                     "%02d,%04d-%02d-%02d,%02d:%02d,000.0,000.0,00.0,000,%04d,"
                     "%05.2f\r\n",
                     i, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
            snprintf(ftpappend_text, sizeof(ftpappend_text),
                     "%s;%04d-%02d-%02d,%02d:%02d;000.0;000.0;00.0;000;%04d;%"
                     "05.2f\r\n",
                     stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
#endif

// TWS-RF
#if SYSTEM == 2
            snprintf(append_text, sizeof(append_text),
                     "%02d,%04d-%02d-%02d,%02d:%02d,000.00,000.0,000.0,00.0,"
                     "000,%04d,%05.2f\r\n",
                     i, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
            snprintf(ftpappend_text, sizeof(ftpappend_text),
                     "%s;%04d-%02d-%02d,%02d:%02d;00.00;000.0;000.0;00.0;000;%"
                     "04d;%05.2f\r\n",
                     stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
#endif
#if SYSTEM == 3
            snprintf(append_text, sizeof(append_text),
                     "%02d,%04d-%02d-%02d,%02d:%02d,000.00,000.0,000.0,00.0,"
                     "000,0000.00,%04d,%05.2f\r\n",
                     i, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
            snprintf(ftpappend_text, sizeof(ftpappend_text),
                     "%s;%04d-%02d-%02d,%02d:%02d;00.00;000.0;000.0;00.0;000;0000.00;%"
                     "04d;%05.2f\r\n",
                     stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                     SIGNAL_STRENGTH_NO_RECORD, bat_val);
#endif

            //                                                    len =
            //                                                    strlen(append_text);
            //                                                    append_text[len]
            //                                                    = '\0';

            if (fs_locked && file1) {
              file1.print(append_text);
            } else {
              debugln("[SCHED] [WARN] FS Mutex Timeout on gap-fill write. "
                      "Skipping.");
            }
            if (sd_card_ok && sd1) {
              sd1.print(append_text);
            }
            debug(append_text);
            if (diag_pd_count < 96)
              diag_pd_count++;
            if (i >= 50 && i <= 85)
              diag_ndm_count++;     // 9:15 PM to 6:00 AM (36 slots)
          }
        SKIP_START_GAPS:
          // Write the current record ONLY if not a fresh boot/skipping data
          if (data_writing_initiated == 1) {
// RF
#if SYSTEM == 0
            // If no history found, initialize cumulative from current sensor
            // value
            new_current_cumRF = nofile_cum; // v7.02: kept day total + this slot
            snprintf(cum_rf, sizeof(cum_rf), "%06.2f",
                     float(new_current_cumRF));
            cum_rf[6] = 0;

            snprintf(append_text, sizeof(append_text),
                     "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%04d,%05.2f\r\n",
                     sampleNo, cur_year, cur_month, cur_day, record_hr,
                     record_min, inst_rf, cum_rf, signal_strength, bat_val);
#endif

// TWS
#if SYSTEM == 1
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                sampleNo, cur_year, cur_month, cur_day, record_hr, record_min,
                inst_temp, inst_hum, avg_wind_speed, inst_wd, signal_strength,
                bat_val);
            snprintf(ftpappend_text, sizeof(ftpappend_text),
                     "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                     stnId, cur_year, cur_month, cur_day, record_hr, record_min,
                     inst_temp, inst_hum, avg_wind_speed, inst_wd,
                     signal_strength, bat_val);
#endif

// TWS-RF
#if SYSTEM == 2
            snprintf(cum_rf, sizeof(cum_rf), "%06.2f", nofile_cum);
            cum_rf[6] = 0;
            snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", nofile_cum);
            ftpcum_rf[5] = 0;
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%05.2f\r\n",
                sampleNo, cur_year, cur_month, cur_day, record_hr, record_min,
                cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                signal_strength, bat_val);
            snprintf(
                ftpappend_text, sizeof(ftpappend_text),
                "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05.2f\r\n",
                stnId, cur_year, cur_month, cur_day, record_hr, record_min,
                ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                signal_strength, bat_val);
#endif
#if SYSTEM == 3
            float log_press = (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f;
            snprintf(cum_rf, sizeof(cum_rf), "%06.2f", nofile_cum);
            cum_rf[6] = 0;
            snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f", nofile_cum);
            ftpcum_rf[5] = 0;
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
                sampleNo, cur_year, cur_month, cur_day, record_hr, record_min,
                cum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                log_press, signal_strength, bat_val);
            snprintf(
                ftpappend_text, sizeof(ftpappend_text),
                "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
                stnId, cur_year, cur_month, cur_day, record_hr, record_min,
                ftpcum_rf, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                log_press, signal_strength, bat_val);
#endif

            //                                          len =
            //                                          strlen(append_text);
            //                                          append_text[len] = '\0';

            if (fs_locked && file1) {
              file1.print(append_text);
            } else {
              debugln("[SCHED] [WARN] FS Mutex Timeout on current-record write. "
                      "Skipping.");
            }
            if (sd_card_ok && sd1)
              sd1.print(append_text);

            // v5.77 Hardened: FTP Backlog Queuing Rules
            // 1. SYSTEM 0 (TRG): Only queue if primary HTTP is skipped (e.g. no SIM). 
            // 2. SYSTEM 1/2/3 (TWS): the same rule (v6.56: one HTTP backlog, FTP removed).
            bool should_queue_ftp = (data_writing_initiated == 1);
            should_queue_ftp = should_queue_ftp && skip_primary_http;
            if (should_queue_ftp) {
              if (last_unsent_sampleNo != sampleNo) { // v5.72: Dedup guard
                debugln("[SCHED] Queuing record to FTP backlog.");
                // v7.04: all systems; fsMutex is held here (fs_locked). Marked queued only when the whole
                // record was written; without the lock nothing is written (logged; the record stays in
                // the day file).
                if (fs_locked && backlog_append_locked(append_text)) {
                  last_unsent_sampleNo = sampleNo;
                } else {
                  debugln("[SCHED] [ERR] Record not queued here (no fsMutex or write failed).");
                }
              } else {
                debugln("[SCHED] Fresh boot rollover already in backlog. "
                        "Skipping duplicate.");
              }
            }

            debugln(append_text);
          } else {
            debugln("[SCHED] Skipping write of current record (SampleNo) due "
                    "to fresh boot session safety.");
          }
          if (diag_pd_count < 96)
            diag_pd_count++;
          if (sampleNo >= 50 && sampleNo <= 85)
            diag_ndm_count++; // 9:15 PM to 6:00 AM (36 slots)

          // End of writing block

          // Removed misplaced global resets. Rollover is handled at the top
          // of the loop.

          if (fs_locked) {
            if (file1)
              file1.close();
            xSemaphoreGive(fsMutex); // Final holistic release
            fs_locked = false;
          }
          if (sd_card_ok && sd1)
            sd1.close();

          // v7.88 Fix: Re-index sent mask if a new daily file was created/gap-filled so Health Report NetCount is 100% accurate
          if (!curFileExists) {
            backfill_done = false;
            reconstructSentMasks();
          }

            // Removed premature closing brace (SPIFFS not present)

            // file1 and sd1 closed above to keep in scope

            // 2024 iter4 : Reset counts after writing to SD card/ SPIFFs

            //
            // FILL THE GAP FOR PREVIOUS RF close date
            // REVISIT : TO INCLUDE LAST N DAYS OF rf_close_date file ??
            //

        } // v7.06: end of "first record of the day / started mid-day". The previous days' gaps are now
          // filled after both: a unit that came back exactly at 08:45 never filled the day before (its
          // 08:30 closing record included), as from 09:00 on today's file exists.

        // This slot's own texts, put back after the fill (it writes its records in the same buffers)
        char own_record[sizeof(append_text)], own_ftp[sizeof(ftpappend_text)];
        char own_cum[sizeof(cum_rf)], own_ftpcum[sizeof(ftpcum_rf)];
        const int own_day = temp_day, own_month = temp_month, own_year = temp_year;
        memcpy(own_record, append_text, sizeof(own_record));
        memcpy(own_ftp, ftpappend_text, sizeof(own_ftp));
        memcpy(own_cum, cum_rf, sizeof(own_cum));
        memcpy(own_ftpcum, ftpcum_rf, sizeof(own_ftpcum));
        if (file1) file1.close();
        if (fs_locked) {
          xSemaphoreGive(fsMutex);
          fs_locked = false;
        }
        {
#if FILLGAP == 1
          previous_rfclose_day = rf_cls_dd;
          previous_rfclose_month = rf_cls_mm;
          previous_rfclose_year = rf_cls_yy;

          for (int j = 0; j < 3;
               j++) { // span through last 3 days to see if there are missing
                      // gaps (reduced from 7 to prevent ghost loop)

            previous_date(&previous_rfclose_day, &previous_rfclose_month,
                          &previous_rfclose_year); // to ge the previous
                                                   // rf_close_date file
            snprintf(temp_file, sizeof(temp_file), "/%s_%04d%02d%02d.txt",
                     station_name, previous_rfclose_year,
                     previous_rfclose_month, previous_rfclose_day);
            snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");

            debugln();
            // debug("SEARCHING FOR ...  ");
            // debugln(temp_file);

            if (SPIFFS.exists(temp_file)) {
              //                                                        String
              //                                                        content;
              debugln();
              debug("Found ... Servicing ");
              debugln(temp_file);
              // File file2 = SPIFFS.open(temp_file,FILE_READ);
              File file2 = SPIFFS.open(temp_file, FILE_READ);
              if (!file2) {
                debugln("Failed to open previous day file");
                continue;
              } // #TRUEFIX
              s = file2.size();
              debugln(s);
              // v7.02: 3 records back (was 120 bytes), so the one before a cut record is there too
              int s_pos = (s > 3 * record_length) ? s - 3 * record_length : 0;
              file2.seek(s_pos);
              int len = file2.readBytes(content_buf, sizeof(content_buf) - 1);
              content_buf[len] = 0;
              file2.close();

              // Root Cause Fix: Avoid parsing partial floats from previous
              // records
              // v7.02: the last whole record (pick_last_record, last_record.h)
              char *last_line = content_buf;
              if (!pick_last_record(content_buf, s_pos == 0, RECORD_COMMAS)) {
                // v7.02: empty or no whole record (SPIFFS damage). Parsing it read leftover bytes of
                // content_buf past the end (strchr(p + 1)) and filled the whole day with a stale total.
                // Leave that day's file as it is.
                debugln("[SCHED] [WARN] Previous day file has no whole record: not gap-filled.");
                continue;
              }

              debugln("The last line of the file is (safe extracted): ");
              debugln(last_line);
              vTaskDelay(500 / portTICK_PERIOD_MS);

              // RF
              // 00,2024-05-21,08:45,0000.0,0000.0,-111,00.0 : rf : 43+2 = 45

#if SYSTEM == 0
              // Robust parsing using commas
              last_sampleNo = atoi(last_line);
              debug("Gap Search: Sample No: ");
              debugln(last_sampleNo);

              char *p = last_line;
              // Fields: sampleNo(0), date(1), time(2), inst_rf(3), cum_rf(4)
              for (int i = 0; i < 4 && p; i++)
                p = strchr(p + 1, ','); // Skip to 4th comma
              if (p)
                last_cumRF = atof(p + 1);

              debug("Gap Search: Last cumRF found: ");
              debugln(last_cumRF);
              snprintf(cum_rf, sizeof(cum_rf), "%06.2f", float(last_cumRF));
              snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f",
                       float(last_cumRF));
#endif

              // TWS
              // 00,2024-05-21,08:45,000.0,000.0,00.00,000,-111,00.0 : tws :
              // 51+2 = 53 temp,hum,avg_ws,wd

#if SYSTEM == 1
              // Robust parsing using commas
              last_sampleNo = atoi(last_line);
              debug("Last sample No stored : ");
              debugln(last_sampleNo);

              char *p = last_line;
              // Fields: sampleNo(0), Date(1), Time(2), Temp(3), Hum(4),
              // WS(5), WD(6)
              for (int i = 0; i < 3 && p; i++)
                p = strchr(p + 1, ','); // Skip to Temp (comma 3)
              if (p)
                last_instTemp = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // Hum (comma 4)
              if (p)
                last_instHum = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // WS (comma 5)
              if (p)
                last_AvgWS = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // WD (comma 6)
              if (p)
                last_instWD = atof(p + 1);

              debug("Gap Search: Last WS found: ");
              debugln(last_AvgWS);
#endif

              // TWS-RF
              // 00,2024-05-21,08:45,0000.0,000.0,000.0,00.00,000,-111,00.0 :
              // tws : 58+2 = 60 rf,temp,hum,avg_ws,wd

#if SYSTEM == 2 || SYSTEM == 3 // v7.06: 3 was missing: its whole previous days were filled again with zero rain
              // Robust parsing using commas (append_text uses commas, not
              // semicolons) Fields: sampleNo(0), Date(1), Time(2), RF(3),
              // Temp(4), Hum(5), WS(6), WD(7)
              last_sampleNo = atoi(last_line);
              debug("Last sample No stored (TWS-RF): ");
              debugln(last_sampleNo);

              char *p = last_line;
              for (int i = 0; i < 3 && p; i++)
                p = strchr(p + 1, ','); // Skip to RF (comma 3)
              if (p)
                last_cumRF = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // Temp (comma 4)
              if (p)
                last_instTemp = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // Hum (comma 5)
              if (p)
                last_instHum = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // WS (comma 6)
              if (p)
                last_AvgWS = atof(p + 1);

              if (p)
                p = strchr(p + 1, ','); // WD (comma 7)
              if (p)
                last_instWD = atof(p + 1);
              debug("Lastrecorded (TWS-RF) CRF: ");
              debugln(last_cumRF);
              snprintf(cum_rf, sizeof(cum_rf), "%06.2f", float(last_cumRF));
              snprintf(ftpcum_rf, sizeof(ftpcum_rf), "%05.2f",
                       float(last_cumRF));
#endif
              // file2 already closed at line 1767 after read — no double
              // close

              // Finding the last recorded hr and min from SPIFFs
              int temp_hr = START_HOUR;
              int temp_min = START_MINUTE;
              for (int i = 0; i < last_sampleNo; i++) {
                temp_min += 15;
                if (temp_min == 60) {
                  temp_hr += 1;
                  if (temp_hr == 24) {
                    temp_hr = 0;
                  }
                  temp_min = 0;
                }
              }

#if FILLGAP == 1
              // v5.70 (N-10): Pulsing Strategy for Loop 2 (Rollover)
              // Releasing outer lock to allow pulses
              if (fs_locked) {
                xSemaphoreGive(fsMutex);
                fs_locked = false;
              }

              // Fill the gaps starting from last_recorded sampleNo+1 to
              // current sampleNo including current sampleNo Generate ALL
              // genuine missed records, we will chunk them during FTP
              // transfer
              for (int q = last_sampleNo + 1; q <= MAX_SAMPLE_NO; q++) {
                esp_task_wdt_reset(); // v5.77: WDT Pet (C-03 part 2)
                vTaskDelay(1 /
                           portTICK_PERIOD_MS); // v5.77: Yield (C-03 part 2)

                if (diag_pd_count_prev < 96)
                  diag_pd_count_prev++;
                if (q >= 50 && q <= 85)
                  diag_ndm_count_prev++; // 9 PM to 6 AM
                int q_mins = START_HOUR * 60 + START_MINUTE + q * 15;
                temp_hr = (q_mins / 60) % 24;
                temp_min = q_mins % 60;
                temp_day = previous_rfclose_day;
                temp_month = previous_rfclose_month;
                temp_year = previous_rfclose_year;

                if (q <= MIDNIGHT_SAMPLE_NO) { // This means that the gap is
                                               // starting before
                  // midnight and the lastSample recorded is before
                  // midnight. Assuming current sampleNo is last as
                  // it is the previous day
                  previous_date(&temp_day, &temp_month, &temp_year);
                  debug("PREVIOUS RF CLOSE DATE : Gap started before midnight "
                        "extending to next day, so calculating the previous "
                        "day "
                        "to store. Current record : ");
                  debug(temp_hr);
                  debug(" : ");
                  debugln(temp_min);
                }

                // Linear Interpolation for Rollover
                float target_number, min_val, max_val;
                char fill_inst_temp[7], fill_inst_hum[7],
                    fill_avg_wind_speed[7], fill_inst_wd[7], fill_cum_rf[10],
                    fill_ftpcum_rf[10];
                float fill_temp, fill_hum, fill_AvgWS, fill_crf;
                int fill_WD;

                // total_gaps = approximate distance to today's current sample
                // across the rollover
                int total_gaps_roll =
                    (MAX_SAMPLE_NO - last_sampleNo) + sampleNo + 1;
                int gap_idx_roll = q - last_sampleNo;

                // IQ Start: Ensure we don't interpolate from 0.0 or -999.0 if
                // it looks like an error
                float start_t = (last_instTemp < 1.0 && temperature > 5.0)
                                    ? temperature
                                    : last_instTemp;
                float start_h = (last_instHum < 1.0 && humidity > 5.0)
                                    ? humidity
                                    : last_instHum;
                float start_ws = (last_AvgWS < 0.0 || last_AvgWS > 50.0)
                                     ? cur_avg_wind_speed
                                     : last_AvgWS;
                float start_crf = (last_cumRF < 0.0)
                                      ? new_current_cumRF - rf_value
                                      : last_cumRF;

                float end_t = (temperature > 5.0) ? temperature : start_t;
                float end_h = (humidity > 5.0) ? humidity : start_h;
                float end_ws =
                    (cur_avg_wind_speed >= 0.0 && cur_avg_wind_speed < 50.0)
                        ? cur_avg_wind_speed
                        : start_ws;

                // Temperature Interpolation
                fill_temp = start_t + ((end_t - start_t) * gap_idx_roll /
                                       total_gaps_roll);
                if (fill_temp < 10.0)
                  fill_temp = 10.0 + (random(0, 10) / 10.0);
                if (fill_temp > 35.0)
                  fill_temp = 35.0 - (random(0, 10) / 10.0);
                min_val = fill_temp - 0.2;
                max_val = fill_temp + 0.2;

                // Add a forced perturbation every 8th reading to avoid
                // constant flatlining
                if (gap_idx_roll % 8 == 0) {
                  min_val -= 0.6;
                  max_val += 0.6;
                }

                target_number =
                    ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) *
                        (max_val - min_val) +
                    min_val;
                snprintf(fill_inst_temp, sizeof(fill_inst_temp), "%05.1f",
                         target_number);

                // Humidity Interpolation
                fill_hum = start_h +
                           ((end_h - start_h) * gap_idx_roll / total_gaps_roll);
                if (fill_hum < 10.0)
                  fill_hum = 10.0 + random(0, 5);
                if (fill_hum > 100.0)
                  fill_hum = 100.0;
                min_val = fill_hum - 1.5;
                max_val = fill_hum + 1.5;

                // Add a forced perturbation every 8th reading to avoid
                // constant flatlining
                if (gap_idx_roll % 8 == 0) {
                  min_val -= 3.0;
                  max_val += 3.0;
                }

                target_number =
                    ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) *
                        (max_val - min_val) +
                    min_val;
                if (target_number > 100.0)
                  target_number = 100.0;
                if (target_number < 10.0)
                  target_number = 10.0;
                snprintf(fill_inst_hum, sizeof(fill_inst_hum), "%05.1f",
                         target_number);

                // Wind Speed Interpolation
                fill_AvgWS = start_ws + ((end_ws - start_ws) * gap_idx_roll /
                                         total_gaps_roll);
                if (fill_AvgWS < 0.05) {
                  fill_AvgWS = 0.0;
                } else {
                  min_val = fill_AvgWS - 0.2;
                  max_val = fill_AvgWS + 0.2;
                   fill_AvgWS =
                       ((float)(esp_random() & 0xFFFFFF) / 16777215.0f) * (max_val - min_val) +
                       min_val; // v6.09: Use esp_random() instead of standard rand()
                  if (fill_AvgWS < 0.1)
                    fill_AvgWS = 0.1;
                  // Removed the artificial 2.2 cap
                }
                snprintf(fill_avg_wind_speed, sizeof(fill_avg_wind_speed),
                         "%05.2f", fill_AvgWS);

                // Cumulative Rainfall Interpolation for BACKLOG
                // (previous-day) BUG FIX: Do NOT interpolate toward
                // new_current_cumRF here. new_current_cumRF is computed for
                // the CURRENT boot session (rf_value = 0 after a power-on ULP
                // wipe). Using it as the interpolation target causes the CRF
                // to trend DOWN to 0 over the missed slots. For historical
                // gaps, the correct behavior is: rain stays flat at start_crf
                // (no new tips = no new rain). Only add rf_value (sensors
                // active since this boot) as the delta.
                // v7.02: flat. This slot's tips (rf_value) already go into TODAY's first record;
                // adding them here as well counted them in both days (whenever 08:30 was missed with
                // rain pending: long backlog, stuck modem, a restart that keeps its tips).
                float end_crf_backlog = start_crf;
                fill_crf = start_crf + ((end_crf_backlog - start_crf) *
                                        gap_idx_roll / total_gaps_roll);
                if (RF_RESOLUTION > 0) {
                  fill_crf =
                      floor((fill_crf / RF_RESOLUTION) + 0.5) * RF_RESOLUTION;
                }
                snprintf(fill_cum_rf, sizeof(fill_cum_rf), "%06.2f", fill_crf);
                snprintf(fill_ftpcum_rf, sizeof(fill_ftpcum_rf), "%05.2f",
                         fill_crf);

                // Wind Direction
                if ((windDir > WIND_DIR_MIN_VALID) &&
                    (windDir < WIND_DIR_MAX_VALID)) {
                  fill_WD = random(windDir - WIND_DIR_RANGE,
                                   windDir + WIND_DIR_RANGE + 1);
                  snprintf(fill_inst_wd, sizeof(fill_inst_wd), "%03d", fill_WD);
                } else {
                  snprintf(fill_inst_wd, sizeof(fill_inst_wd), "%03d", windDir);
                }

// RF
#if SYSTEM == 0
                snprintf(
                    append_text, sizeof(append_text),
                    "%02d,%04d-%02d-%02d,%02d:%02d,000.00,%s,%04d,%04.1f\r\n",
                    q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                    fill_cum_rf, SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
#endif

                // TWS
                // 003655;2025-08-18,19:45;+21.5;099.9;00.0;023;-079;13.13

#if SYSTEM == 1
                snprintf(
                    append_text, sizeof(append_text),
                    "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%05.2f\r\n",
                    q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                    fill_inst_temp, fill_inst_hum, fill_avg_wind_speed,
                    fill_inst_wd, SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
                snprintf(
                    ftpappend_text, sizeof(ftpappend_text),
                    "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%04d;%05.2f\r\n",
                    stnId, temp_year, temp_month, temp_day, temp_hr, temp_min,
                    fill_inst_temp, fill_inst_hum, fill_avg_wind_speed,
                    fill_inst_wd, SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);

#endif

// TWS-RF
#if SYSTEM == 2
                snprintf(append_text, sizeof(append_text),
                         "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%"
                         "05.2f\r\n",
                         q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                         fill_cum_rf, fill_inst_temp, fill_inst_hum,
                         fill_avg_wind_speed, fill_inst_wd,
                         SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
                snprintf(ftpappend_text, sizeof(ftpappend_text),
                         "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%04d;%05."
                         "2f\r\n",
                         stnId, temp_year, temp_month, temp_day, temp_hr,
                         temp_min, fill_ftpcum_rf, fill_inst_temp,
                         fill_inst_hum, fill_avg_wind_speed, fill_inst_wd,
                         SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
#endif
#if SYSTEM == 3
                snprintf(append_text, sizeof(append_text),
                         "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
                         q, temp_year, temp_month, temp_day, temp_hr, temp_min,
                         fill_cum_rf, fill_inst_temp, fill_inst_hum,
                         fill_avg_wind_speed, fill_inst_wd, (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f,
                         SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
                snprintf(ftpappend_text, sizeof(ftpappend_text),
                         "%s;%04d-%02d-%02d,%02d:%02d;%s;%s;%s;%s;%s;%07.2f;%04d;%05.2f\r\n",
                         stnId, temp_year, temp_month, temp_day, temp_hr,
                         temp_min, fill_ftpcum_rf, fill_inst_temp,
                         fill_inst_hum, fill_avg_wind_speed, fill_inst_wd, (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f,
                         SIGNAL_STRENGTH_PREV_DAY_GAP, bat_val);
#endif

                //                                                              len
                //                                                              =
                //                                                              strlen(append_text);
                //                                                              append_text[len]
                //                                                              =
                //                                                              '\0';

                // v5.70 (N-10): Pulsed Write (Take -> Open -> Write -> Close ->
                // Give)
                if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                  File file3_p = SPIFFS.open(temp_file, FILE_APPEND);
                  bool fill_written = false;   // v7.07
                  if (file3_p) {
                    fill_written = file3_p.print(append_text) == strlen(append_text);
                    file3_p.close();
                  }

#if FILLGAP == 1
                  // v7.07: queued only when it is in the day file: otherwise the next fill made this slot again,
                  // perhaps with other values, and the server got two different records for it
                  if (!fill_written) {
                    debugf("[SCHED] [ERR] Previous-day slot %d not written: not queued\n", q);
                  } else
                  // v7.04: a previous day's slot. It was checked against last_unsent_sampleNo, which is
                  // TODAY's slot number: a previous-day slot with the same number was never queued, and
                  // marking it (ending at 95) could queue today's record a second time. Each of these is
                  // written once (the day file is filled up to 95 here), so no mark is needed.
                  if (!backlog_append_locked(append_text)) {
                    debugf("[SCHED] [ERR] Previous-day slot %d not queued\n", q);
                  }
#endif
                  xSemaphoreGive(fsMutex);
                }

                if (sd_card_ok) {
                  File sd3_p = SD.open(temp_file, FILE_APPEND);
                  if (sd3_p) {
                    sd3_p.print(append_text);
                    sd3_p.close();
                  }
                }

              } // end for q (gap filling)

              // Re-acquire lock for the logic downstream
              if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
                fs_locked = true;
              }
            } // previous rf_close_date file if exists (temp_file if exists)
            // Fill data to current day rf close date file also from 8:45am to
            // current sample number TRG8-3.0.5g

          } // loop through 7 days

#endif

#endif

        } // v7.06: end of the previous days' fill
        memcpy(append_text, own_record, sizeof(own_record));
        memcpy(ftpappend_text, own_ftp, sizeof(own_ftp));
        memcpy(cum_rf, own_cum, sizeof(own_cum));
        memcpy(ftpcum_rf, own_ftpcum, sizeof(own_ftpcum));
        temp_day = own_day;
        temp_month = own_month;
        temp_year = own_year;
      }   // matches the brace for 'else' at line 1390

      if (fs_locked) {
        xSemaphoreGive(
            fsMutex); // v5.70 Final: Safe holistic release (C-01 fix)
        fs_locked = false;
      }
#if SYSTEM == 0
      strcpy(store_text, append_text);
      health_note_slot(append_text, li_bat_val); // v6.57: the day's battery figures
      debugln();
      debug("append_text->store_text : Used for storing in unsent file is: ");
      debugln(store_text);

      snprintf(temp_file, sizeof(temp_file), "/lastrecorded_%s.txt",
               station_name);
      { // Scope for filelastrecord
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
          bool skipWrite = false;
          File fCheck = SPIFFS.open(temp_file, FILE_READ);
          if (fCheck) {
            char chkBuf[200] = {0};
            fCheck.readBytes(chkBuf, sizeof(chkBuf) - 1);
            fCheck.close();
            // v5.72 Hardened: Direct stack comparison (no heap alloc)
            if (strncmp(chkBuf, store_text, strlen(store_text)) == 0)
              skipWrite = true;
          }

          if (!skipWrite) {
            char tmpPath[64];
            snprintf(tmpPath, sizeof(tmpPath), "/lastrecorded_%s.tmp",
                     station_name);
            File fTmp = SPIFFS.open(tmpPath, FILE_WRITE);
            if (fTmp) {
              fTmp.println(store_text);
              fTmp.close();
              SPIFFS.remove(temp_file);
              if (!SPIFFS.rename(tmpPath, temp_file)) {
                debugf("[SPIFFS] WARN: %s rename failed. Retrying...\n",
                       temp_file);
                vTaskDelay(50 / portTICK_PERIOD_MS);
                SPIFFS.rename(tmpPath, temp_file);
              }
            }
          }
          xSemaphoreGive(fsMutex);
        }
      }
      debugln();
      debug("append_text written to lastrecorded_<stationname>.txt is : ");
      debugln(store_text);
#endif

#if (SYSTEM == 1 || SYSTEM == 2 || SYSTEM == 3)
      strcpy(store_text, append_text);
      health_note_slot(append_text, li_bat_val); // v6.57: the day's battery figures
      debugln();
      debug("append_text->store_text : Used for internal status: ");
      debugln(store_text);

      snprintf(temp_file, sizeof(temp_file), "/lastrecorded_%s.txt",
               station_name);
      { // Scope for filelastrecord
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
          bool skipWrite = false;
          File fCheck = SPIFFS.open(temp_file, FILE_READ);
          if (fCheck) {
            char chkBuf[200] = {0};
            fCheck.readBytes(chkBuf, sizeof(chkBuf) - 1);
            fCheck.close();
            // v5.72 Hardened: Direct stack comparison (no heap alloc)
            if (strncmp(chkBuf, store_text, strlen(store_text)) == 0)
              skipWrite = true;
          }

          if (!skipWrite) {
            char tmpPath[64];
            snprintf(tmpPath, sizeof(tmpPath), "/lastrecorded_%s.tmp",
                     station_name);
            File fTmp = SPIFFS.open(tmpPath, FILE_WRITE);
            if (fTmp) {
              fTmp.println(store_text);
              fTmp.close();
              SPIFFS.remove(temp_file);
              if (!SPIFFS.rename(tmpPath, temp_file)) {
                debugf("[SPIFFS] WARN: %s rename failed. Retrying...\n",
                       temp_file);
                vTaskDelay(50 / portTICK_PERIOD_MS);
                SPIFFS.rename(tmpPath, temp_file);
              }
            }
          }
          xSemaphoreGive(fsMutex);
        }
      }
      // v6.56: the daily FTP staging copy (/dailyftp_<date>.txt) is no longer written (FTP removed)

      debugln();
      debug("append_text written to lastrecorded_<stationname>.txt is : ");
      debugln(store_text);

      //#if DEBUG == 1
      //      debug("The FILE content of daily_ftp file ");
      //      debugln(temp_file);
      //      { // Scope for fileFTP
      //        File fileFTP = SPIFFS.open(
      //            temp_file,
      //            FILE_READ); // Open for reading and appending (writing at
      //            end of
      //                        // file). The file is created if it does not
      //                        exist.
      //        if (!fileFTP) {
      //          debugln("Failed to open daily FTP file for debug reading");
      //        } else { // FIX #2: Only read if file is valid
      //          content = fileFTP.readString();
      //          debugln(content);
      //          fileFTP.close();
      //        }
      //      }
      //      debugln();
      //#endif

#endif

// RF
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
      // v6.56 H-1: The ULP counter is NOT zeroed here any more. This slot's tips were
      // taken as a delta at the top of the slot (last_raw_rf_count = curr_rf_raw), so
      // tips that fell while this slot was being processed (GPRS wait, file writes)
      // now count in the next slot instead of being thrown away. Zeroing rf_count.val
      // from the CPU could also race the ULP's own read-modify-write of the counter.
      rf_value = 0;
#endif

      if (sampleNo == MAX_SAMPLE_NO) {
        snprintf(temp_file, sizeof(temp_file), "/closingdata_%s.txt",
                 station_name);
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
          File file5 = SPIFFS.open(temp_file, FILE_APPEND);
          if (!file5) {
            debugln("Failed to open closing data file for appending");
          } else {
#if SYSTEM == 0
            snprintf(append_text, sizeof(append_text),
                     "%s,%02d,%04d-%02d-%02d,%02d:%02d,%s,%04d,%04.1f\r\n",
                     station_name, sampleNo, temp_year, temp_month, temp_day,
                     record_hr, record_min, cum_rf, signal_strength, bat_val);

#elif SYSTEM == 1
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%04d,%04.1f\r\n",
                sampleNo, temp_year, temp_month, temp_day, record_hr,
                record_min, inst_temp, inst_hum, avg_wind_speed, inst_wd,
                signal_strength, bat_val);

#elif SYSTEM == 2
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%04d,%04.1f\r\n",
                sampleNo, temp_year, temp_month, temp_day, record_hr,
                record_min, cum_rf, inst_temp, inst_hum, avg_wind_speed,
                inst_wd, signal_strength, bat_val); // v6.09: Use signal_strength directly

#elif SYSTEM == 3
            float log_press = (pressure >= 700.0f && pressure <= 1150.0f) ? pressure : 911.0f;
            snprintf(
                append_text, sizeof(append_text),
                "%02d,%04d-%02d-%02d,%02d:%02d,%s,%s,%s,%s,%s,%07.2f,%04d,%05.2f\r\n",
                sampleNo, temp_year, temp_month, temp_day, record_hr,
                record_min, cum_rf, inst_temp, inst_hum, avg_wind_speed,
                inst_wd, log_press, signal_strength, bat_val);
#endif
            file5.print(append_text);
            file5.close();
            snprintf(reg_status, sizeof(reg_status), "NA");
            strncpy(diag_cdm_status, "PENDING", sizeof(diag_cdm_status) - 1);
            diag_cdm_status[sizeof(diag_cdm_status) - 1] = '\0';
          }
          xSemaphoreGive(fsMutex);
        }
        // v5.64: Resets moved to 08:45 AM rollover to ensure successful
        // archiving of yesterday's totals.
        debugln(
            "[SCHED] 08:30 AM Cycle Complete. Rollover pending at 08:45...");
        vTaskDelay(200 / portTICK_PERIOD_MS);
      }

#if DEBUG == 1
      // SPIFFS
      snprintf(cur_file, sizeof(cur_file), "/%s_%04d%02d%02d.txt", station_name,
               rf_cls_yy, rf_cls_mm,
               rf_cls_dd); // this is done earlier also, but now @
                           // every 15th min, do it based on sampleNo
      debugln();
      debugln();
      debug("[FILE] SPIFFS: ");
      debug(cur_file);
      {
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
          File file3 = SPIFFS.open(cur_file, FILE_READ);
          if (file3) {
            int fsize = file3.size();
            debug(" | Size: ");
            debugln(fsize);
            if (fsize > 0) {
              int seekPos = (fsize > (record_length * 5))
                                ? fsize - (record_length * 5)
                                : 0;
              file3.seek(seekPos);
              char tail_buf[512];
              int r = file3.readBytes(tail_buf, sizeof(tail_buf) - 1);
              tail_buf[r] = '\0';
              debugln("   ... [Tail Content] ...");
              debug(tail_buf); // Combined print via macro (Rule 43)
              debugln("-----------------------");
            }
            file3.close();
          } else {
            debugln(" | Failed to open");
          }
          xSemaphoreGive(fsMutex);
        }
      }
      debugln();

      // SD CARD
      snprintf(cur_file, sizeof(cur_file), "/%s_%04d%02d%02d.txt", station_name,
               rf_cls_yy, rf_cls_mm,
               rf_cls_dd); // this is done earlier also, but now @
                           // every 15th min, do it based on sampleNo
      debug("[FILE] SD: ");
      debugln(cur_file);
      if (sd_card_ok) {
        File sd3 = SD.open(cur_file, FILE_READ);
        if (sd3) {
          int fsize = sd3.size();
          debug(" | Size: ");
          debugln(fsize);
            if (fsize > 0) {
              int seekPos = (sd3.size() > (record_length * 5))
                                ? sd3.size() - (record_length * 5)
                                : 0;
              sd3.seek(seekPos);
              char tail_buf[512];
              int r = sd3.readBytes(tail_buf, sizeof(tail_buf) - 1);
              tail_buf[r] = '\0';
              debugln("   ... [Tail Content] ...");
              debug(tail_buf); 
              debugln("-----------------------");
            }
          sd3.close();
        } else {
          debugln(" | Failed to open");
        }
      }

// UNSENT DATA
      snprintf(unsent_file, sizeof(unsent_file), "/unsent.txt");
      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
        if (SPIFFS.exists(unsent_file)) {
          File file4 = SPIFFS.open(unsent_file, FILE_READ);
          if (file4) {
            int total_records = 0;
            char temp_cnt_buf[128];
            while (file4.available()) {
              int r_len = file4.readBytesUntil('\n', temp_cnt_buf, sizeof(temp_cnt_buf) - 1);
              if (r_len > 10) {
                total_records++;
              }
            }
            debugf("\n--- UNSENT DATA START (Total Records: %d) ---\n", total_records);
            if (file4.size() > 0) {
              int seekPos = (file4.size() > 500) ? file4.size() - 500 : 0;
              file4.seek(seekPos);
              if (seekPos > 0) {
                file4.readStringUntil('\n'); // skip partial line at seek offset
              }
              char tail_buf[512];
              int r = file4.readBytes(tail_buf, sizeof(tail_buf) - 1);
              tail_buf[r] = '\0';
              debugln("   ... [Tail Content] ...");
              debug(tail_buf);
              debugln("-----------------------");
            }
            file4.close();
            debugln("--- UNSENT DATA END ---\n");
          }
        }
        xSemaphoreGive(fsMutex);
      }
#endif

      debugln();

    TRIGGER_HTTP: // Label for duplicate/invalid skip jump
      if (fs_locked) {
        xSemaphoreGive(fsMutex); // v5.72: Safety release on all skip paths
        fs_locked = false;
      }
      // v5.68 FIX: TIER 1 Battery Brownout Gate
      // If we fell through due to low battery, DO NOT allow the network to spin
      // up!
      // v7.03: the slot's Survival Mode decision, not the raw reading (a missing divider reads low)
      if (__atomic_load_n(&low_bat_mode_active, __ATOMIC_ACQUIRE)) {
        debugln("[PWR] FATAL BROWNOUT GUARD: Network blocked. Sleeping "
                "immediately to save hardware.");
        portENTER_CRITICAL(&syncMux);
        sync_mode = eHttpStop;
        schedulerBusy = false; // Force release on fatal brownout
        portEXIT_CRITICAL(&syncMux);
        __atomic_store_n(&httpInitiated, false, __ATOMIC_RELEASE);
        data_writing_initiated = 0;
      } else {

        // Wait for manual triggers (SMS/GPS) to finish before proceeding with
        // HTTP/Sleep
        {
          int manual_wait_timeout = 0;
          int snap_sync_mode;
          portENTER_CRITICAL(&syncMux);
          snap_sync_mode = sync_mode;
          portEXIT_CRITICAL(&syncMux);

          while ((snap_sync_mode == eSMSStart || snap_sync_mode == eGPSStart ||
                  snap_sync_mode == eStartupGPS) &&
                 manual_wait_timeout < 150) {
            if (manual_wait_timeout % 10 == 0) {
              debugln("Waiting for Manual Task (SMS/GPS) to finish...");
            }
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            manual_wait_timeout++;
            esp_task_wdt_reset();
            // v5.86 Correction: [H-02] Refresh snapshot under lock
            portENTER_CRITICAL(&syncMux);
            snap_sync_mode = sync_mode;
            portEXIT_CRITICAL(&syncMux);
          }
        }

        if (data_writing_initiated == 0) {
          debugln("Skipped data writing. Checking if GPRS needs to send unsent "
                  "data then Sleep.");
          // Protect manual triggers (SMS/GPS/Startup) from being overwritten
          bool going_idle = false;
          portENTER_CRITICAL(&syncMux);
          if (sync_mode != eSMSStart && sync_mode != eGPSStart &&
              sync_mode != eStartupGPS) {
            if (is_valid_window || timeSyncRequired) {
              sync_mode =
                  eHttpBegin; // Force connection check on boot/duplicate
            } else {
              going_idle = true; 
              sync_mode = eHttpStop; // Allow sleep
            }
          }
          portEXIT_CRITICAL(&syncMux);
          if (going_idle) {
            debugln("[SCHED] Between intervals. Modem will remain OFF.");
          }
          // v7.65 Persistence: Trigger FTP backlog through the GPRS task loop
          bool trigger_active = false;
          portENTER_CRITICAL(&syncMux);
          trigger_active = (sync_mode != eHttpStop);
          portEXIT_CRITICAL(&syncMux);
          if (trigger_active) {
            debugln(
                "[SCHED] Signaling GPRS task for sequential backlog/health...");
          }
        } else {
          debugln();
          // Trigger HTTP after manual task is done
          portENTER_CRITICAL(&syncMux);
          sync_mode = eHttpBegin;
          portEXIT_CRITICAL(&syncMux);
          __atomic_store_n(&httpInitiated, true, __ATOMIC_RELEASE);
          data_writing_initiated = 0;
        }
      } // End of Brownout Guard else-block

      vTaskDelay(300 / portTICK_PERIOD_MS);
      last_processed_sample_idx =
          current_sample_idx; // v5.66: Mark as processed ONLY after successful
                              // completion

      // R-5 Fix: Scheduler stack high-water mark monitoring (moved inside
      // 15-min gate)
      debugf1("[SCHED] Stack HWM: %d bytes free\n",
              uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));

      portENTER_CRITICAL(&syncMux);
      schedulerBusy = false; // v5.65: Release sleep lock
      portEXIT_CRITICAL(&syncMux);
    } else if (__atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE) == false &&
               sync_mode == eSyncModeInitial) {
      // v7.08: IDLE TRAP PROTECTION
      // If we wake up (via timer) and find we ALREADY processed this slot,
      // we must allow the system to sleep. Otherwise, it stays awake
      // at 80mA until the next 15-min interval.
      static uint32_t idle_awake_start = (uint32_t)-1;
      if (idle_awake_start == (uint32_t)-1)
        idle_awake_start = millis();

      if (millis() - idle_awake_start > 15000 && lcdkeypad_start == 0) {
        debugf("[SCHED] Idle: Slot %d already processed. Entering sleep...\n",
               current_sample_idx);
        portENTER_CRITICAL(&syncMux);
        sync_mode = eHttpStop;
        portEXIT_CRITICAL(&syncMux);
        idle_awake_start = (uint32_t)-1;
      }
    } // %15 and idle_trap ends here

    vTaskDelay(1000 / portTICK_PERIOD_MS);

  } // for loop
} // scheduler

// v6.56 H-1: Tips counted since the last slot capture (for live LCD/web display).
// rf_count.val is no longer zeroed each slot, so display the delta from the anchor.
uint16_t rf_pulses_since_slot() {
  // v7.02: also tips handed back to the next slot (keep_state.h keep_rf_pending)
  const uint32_t n = keep_rf_pending(rf_count.val);
  return n > 65535u ? 65535u : (uint16_t)n;
}

void next_date(int *Nd, int *Nm, int *Ny) {
  // v5.65: Guard against uninitialized months from bad RTC reads
  if (*Nm < 1)
    *Nm = 1;
  if (*Nm > 12)
    *Nm = 12;

  int no_of_days[14] = {29, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int prev_mm;

  *Nd = *Nd + 1;

  // v5.52 ENH-7: Proper leap year rule (including century rule)
  bool isLeap = (*(Ny) % 4 == 0 && (*(Ny) % 100 != 0 || *(Ny) % 400 == 0));

  if (isLeap && (*Nm == 2)) {
    prev_mm = 0; // index 0 in no_of_days is 29
  } else {
    prev_mm = *Nm;
  }
  if (*Nd > no_of_days[prev_mm]) {
    *Nd = 1;
    *Nm = *Nm + 1;
    if (*Nm > 12) {
      *Nm = 1;
      *Ny = *Ny + 1;
    }
  }
}

void previous_date(int *Cd, int *Cm, int *Cy) {
  // v5.65: Guard against uninitialized months
  if (*Cm < 1)
    *Cm = 1;
  if (*Cm > 12)
    *Cm = 12;

  int no_of_days[14] = {29, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int prev_mm_day;
  int prev_dd_day;
  prev_mm_day = *Cm;
  prev_dd_day = *Cd - 1;
  if (0 == prev_dd_day) {
    prev_mm_day = prev_mm_day - 1;
    if (prev_mm_day == 0) {
      prev_mm_day = 12;
      *Cy = *Cy - 1;
    }

    // v5.52 ENH-7: Proper leap year rule (including century rule)
    bool isLeap = (*(Cy) % 4 == 0 && (*(Cy) % 100 != 0 || *(Cy) % 400 == 0));

    if (isLeap && (prev_mm_day == 2)) {
      prev_dd_day = 29;
    } else {
      prev_dd_day = no_of_days[prev_mm_day];
    }
  }

  *Cd = prev_dd_day;
  *Cm = prev_mm_day;
}

// Sample# DD-MM-YYYY,HH:NN,%06.2f(RF),%04d(Signal),%04.1f(Battery),%c(Solar
// Sts)\r\n
//  2+1  10+1        5+1     6+1        4+1         4+1       1          2   =
//  40 . // include stationID as part of parameters.txt and not in this file

/*
 *
 *  MAIN 15 min loop .
 *  Find current_sampleNo - done
 *  Find the battery level and store it as structure member.
 *  Put current_signalLvl = -110 // intial value. shd change - done
 *  If the sampleNo is = 0, create a new rf_close_dt file using next_date()
 * for (8:45am data) with headers (these headers shd be avoided for sending)
 * If sampleNo <= 60 , then rf_cls_dd is the next_day already stored in
 * rf_cls_dd, if not, store the current date to rf_cls_dd See if the file is
 * present for the rf_cls_dd
 *
 *  If file is present (yes), find the sampleNo of the last record using
 * size() and seek(). if (diff = current_sampleNo - last_recorded_sample_No) >
 * 1, then find (last_recorded_cumRF + current_cumRF)/diff and start appending
 * the file. else do nothing // this means the SPIFFs file is present and it
 * is upto date for the current sample to be recorded. else (if file not
 * present) // this means it is a new installation or the device switched on
 * after 8:45am or mid-day Store cumRF = 0 along with signalLvl = -111, do not
 * store this data into unsent_data.txt // -111 means data not available. just
 * putting it to be helpful in seek() and find()
 *
 *  Store (append)current cumRF and its respective parameters to SPIFFs file
 *  Send current data through HTTP and
 *  If HTTP for current data is a success,
 *      If unsent_data.txt is present
 *          Start sending the data from unsent_data.txt if present.
 *          If that record is sent successfully
 *              increment unsent_data_sent by 1
 *              Go for the next record
 *          else if fail
 *              come out of the loop
 *      else if unsent_data.txt not present,
 *          come out of the loop
 *  If HTTP is a fail,
 *      append the current data to unsent_data.txt
 *  if unsent_data_sent > 1
 *    Find using size() and seek() to point to data not sent.
 *    Open a new file new_insent_data.txt
 *    Copy records from this point to this new file new_unsent_data.txt till
 * EOF of unsent_data.txt close unsent_data.txt close new_unsent_data.txt
 * rename unsent_data.txt to old_unsent_data.txt rename new_unsent_data.txt to
 * unsent_data.txt . Delete old_unsent_data.txt
 *
 *  make scheduler_loop = 6 // it should go to sleep mode which is checked in
 * the main loop
 */

void getTimeSnapshot(struct tm *timeinfo) {
  if (timeinfo == NULL)
    return;

  // v5.80: Hardened Boot Guard
  // If globals aren't populated yet, rtc.now() hardware read is safe
  int year_snap;
  portENTER_CRITICAL(&rtcTimeMux);
  year_snap = current_year;
  portEXIT_CRITICAL(&rtcTimeMux);

  if (year_snap < 2020) {
    if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      DateTime now = rtc.now();
      timeinfo->tm_year = now.year() - 1900;
      timeinfo->tm_mon = now.month() - 1;
      timeinfo->tm_mday = now.day();
      timeinfo->tm_hour = now.hour();
      timeinfo->tm_min = now.minute();
      timeinfo->tm_sec = now.second();
      xSemaphoreGive(i2cMutex);
      return;
    }
  }

  portENTER_CRITICAL(&rtcTimeMux);
  timeinfo->tm_year = current_year - 1900;
  timeinfo->tm_mon = current_month - 1;
  timeinfo->tm_mday = current_day;
  timeinfo->tm_hour = current_hour;
  timeinfo->tm_min = current_min;
  timeinfo->tm_sec = current_sec;
  portEXIT_CRITICAL(&rtcTimeMux);
}
