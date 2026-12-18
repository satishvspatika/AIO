#include "globals.h"
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  #include "esp_adc/adc_cali_scheme.h"
#else
  #include "esp_adc_cal.h"
#endif

// v5.63: Trim leading and trailing whitespace in-place
void trim_whitespace(char *str) {
  if (!str) return;
  // Trim trailing
  int len = strlen(str);
  while (len > 0 && (str[len-1] == ' ' || str[len-1] == '\t' || str[len-1] == '\r' || str[len-1] == '\n')) {
    str[--len] = '\0';
  }
  // Trim leading
  char *start = str;
  while (*start == ' ' || *start == '\t') start++;
  if (start != str) {
    memmove(str, start, len - (start - str) + 1);
  }
}

// v7.04: a real key pressed since `since` (millis()). Only what the keypad task records as a key press
// (key_press_ms), never "screen on" or "woken by a key" (those stay set when the screen is on from modem
// noise, or when the keypad task was skipped by the crash-loop guard, and would block every sleep). Nuvoton:
// also a key byte waiting on its UART ('1'-'6'), which the keypad task does not read while this runs.
static bool key_pressed_since(uint32_t since) {
  const uint32_t k = key_press_ms;
  if (k != 0 && (int32_t)(k - since) >= 0) return true;
#if USE_NUVOTON_UI == 1
  if (Serial1.available()) {
    const int c = Serial1.peek();
    if (c >= '1' && c <= '6') return true;
  }
#endif
  return false;
}

// v7.04: sleep called off after the sequence began; modem_off: the modem was already shut down
static void sleep_cancel(const char *why, bool modem_off) {
  debugf("[PWR] Sleep cancelled: %s.\n", why);
  if (modem_off) {
    portENTER_CRITICAL(&syncMux);
    gprs_mode = eGprsInitial;   // the modem is off now: the next slot must start it again
    portEXIT_CRITICAL(&syncMux);
  }
  lcd_reassert = true;          // the sequence may have blanked the screen or turned its light off
  __atomic_store_n(&sleep_sequence_active, false, __ATOMIC_RELEASE);
  set_sys_status("IDLE");
}

void start_deep_sleep() {
    set_sys_status("SLEEPING");
    // v7.04: keys from 1 s before this count (the loop's sleep check ran ~50 ms ago)
    const uint32_t seq_from = millis() - 1000;
    __atomic_store_n(&sleep_sequence_active, true, __ATOMIC_RELEASE); // [v5.77 Signal] Block background syncs
    // v7.04: the loop checked these 50 ms ago, without a lock: a send or file write may have begun since.
    // Sleeping now would cut the modem in the middle of a send (the record's upload lost with it).
    if (uxSemaphoreGetCount(modemMutex) == 0 || uxSemaphoreGetCount(fsMutex) == 0) {
      sleep_cancel("modem or file lock taken since the sleep check", false);
      return;
    }
    if (key_pressed_since(seq_from)) {   // v7.04 (user, 14 Dec 2026): a key wins over sleep
      sleep_cancel("key pressed", false);
      return;
    }
    // v5.75: Self-Healing Maintenance — Reset crash guard on 'Golden Path' success.
    // If we've made it this far, the system has successfully completed its duties.
    diag_crash_count = 0;

    debugln("[PWR] Entering Deep Sleep Sequence...");
    
    // Turner-Fix: Atomic snapshot of system state before sleep decision
    int snap_sync; bool snap_gprs, snap_http, snap_busy; 
    portENTER_CRITICAL(&syncMux);
  snap_sync = sync_mode;
  snap_gprs = gprs_started;
  snap_http = __atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE);
  snap_busy = schedulerBusy;
  portEXIT_CRITICAL(&syncMux);

  if (health_in_progress || ota_writing_active || snap_busy || 
      (snap_sync != eHttpStop && snap_sync != eSMSStop && snap_sync != eExceptionHandled && snap_sync != eSyncModeInitial) || 
      snap_http) {
    sleep_cancel("communication or activity in progress", false); // v7.04: status back to IDLE
    return;
  }
  
  // v5.85: Final gprs_started check. If we are NOT in eHttpStop but gprs is active, defer.
  if (snap_gprs && snap_sync != eHttpStop) {
    sleep_cancel("modem starting or searching", false); // v7.04: status back to IDLE
    return;
  }

#if USE_NUVOTON_UI == 1
  { // v7.04: "wired" (always 1) removed
    if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
      lcd.clear();
      lcd.noBacklight();
      xSemaphoreGive(i2cMutex);
    }
  }
#else
  // v7.06: only when the LCD has power: at a 15-min wake it is off, and the message (with its 1 s wait) was still
  // written to it in every slot
  if (digitalRead(32) == HIGH) {
    if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) ==
        pdTRUE) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("SYSTEM SLEEPING");
      lcd.setCursor(0, 1);
      lcd.print("  GOODBYE...   ");
      xSemaphoreGive(i2cMutex);

      vTaskDelay(1000 / portTICK_PERIOD_MS); // Show for 1s before power cut

      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) ==
          pdTRUE) {
        lcd.noBacklight();
        // Do NOT cut GPIO 32 power here! It causes SDA/SCL ESD diode glitches
        xSemaphoreGive(i2cMutex);
      }
    }
  }
#endif

  // CRITICAL: Ensure ULP counts into the main RF bucket during sleep!
  calib_mode_flag.val = 0;
  calib_flag = 0; // Reset UI state too

  WiFi.disconnect();
  // LCD power cut deferred to end of function to protect I2C bus
  
  // v5.83 FINAL AUDIT: "Dead Man's Switch"
  // Re-verify that NO new upload cycle has started during the shutdown preparation.
  portENTER_CRITICAL(&syncMux);
  int final_sync = sync_mode;
  portEXIT_CRITICAL(&syncMux);
  if (final_sync != eHttpStop && final_sync != eSyncModeInitial && final_sync != eSMSStop && final_sync != eExceptionHandled) {
     sleep_cancel("a new cycle started during shutdown", false); // v7.04: also redraws the screen
     return; // Emergency Abort
  }

  // Ensure GPRS is shut down gracefully ALWAYS before cutting power
  esp_task_wdt_reset();
  if (!graceful_modem_shutdown()) {   // v7.04: another task holds the modem: do not cut it
    sleep_cancel("modem in use", false);
    return;
  }
  esp_task_wdt_reset();
  delay(100);

  // v7.04 (user, 14 Dec 2026: pressed a key, saw INITIALIZING, and the unit went to sleep anyway): a key
  // pressed while the modem powered down (that alone can take ~10 s) cancels the sleep
  if (key_pressed_since(seq_from)) {
    sleep_cancel("key pressed while the modem shut down", true);
    return;
  }
  health_note_awake(millis()); // v6.57: the day's average time awake

  // SELF-HEALING: Force GPIO 26 and 32 to stay strictly LOW during sleep
  // v5.79 Fix: digitalWrite LOW must happen BEFORE gpio_hold_en()
  
  // v5.77 Hardened: Atomic snapshot of RTC globals [C-02]
  int live_min, live_sec;
  portENTER_CRITICAL(&rtcTimeMux);
  live_min = current_min;
  live_sec = current_sec;
  portEXIT_CRITICAL(&rtcTimeMux);

  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
      DateTime now = rtc.now();
      
      portENTER_CRITICAL(&rtcTimeMux);
      live_min = now.minute();
      live_sec = now.second();
      current_min = live_min; // Update globals for accurate calc
      current_sec = live_sec;
      portEXIT_CRITICAL(&rtcTimeMux);
      
      // Shut down I2C bus BEFORE cutting LCD power
      // Prevents PCF8574 ESD diodes from corrupting in-flight RTC/HDC transactions
      Wire.end();                  // Release SDA/SCL before PCF8574 loses power
#if USE_NUVOTON_UI == 1
      lcd.clear();
      lcd.noBacklight();
      vTaskDelay(50 / portTICK_PERIOD_MS);
      Serial1.flush();

      // Configure GPIO 4 (TXD) and GPIO 32 (VCC) to LOW in RTC domain to eliminate parasitic back-feed into Nuvoton RX
      rtc_gpio_init(GPIO_NUM_4);
      rtc_gpio_set_direction(GPIO_NUM_4, RTC_GPIO_MODE_OUTPUT_ONLY);
      rtc_gpio_set_level(GPIO_NUM_4, 0);
      rtc_gpio_hold_en(GPIO_NUM_4);

      // Cut GPIO 32 5V power rail in RTC domain to keep backlight 100% OFF during deep sleep
      rtc_gpio_init(GPIO_NUM_32);
      rtc_gpio_set_direction(GPIO_NUM_32, RTC_GPIO_MODE_OUTPUT_ONLY);
      rtc_gpio_set_level(GPIO_NUM_32, 0);
      rtc_gpio_hold_en(GPIO_NUM_32);

      Serial1.end(); // Safely close Serial1 after RTC hold is active
#else
      digitalWrite(32, LOW);       // Cut power to standalone LCD during deep sleep
      gpio_hold_en(GPIO_NUM_32);
#endif
      // Hardware Hold: Capture the state for the duration of the sleep
      gpio_hold_en(GPIO_NUM_26); // Modem was cut in graceful_modem_shutdown()
      gpio_hold_en(GPIO_NUM_16); // v5.70: Fix H-02 ESD diode bleed through UART pins
      gpio_hold_en(GPIO_NUM_17);
      gpio_deep_sleep_hold_en();
      
      // Phase 7 Fix: Don't intentionally leak the mutex into deep sleep.
      // We will suspend FreeRTOS instead to prevent late I2C attempts.
      xSemaphoreGive(i2cMutex);
  } else {
      // v5.77 Hardened Fallback [M-02]: Use atomic snapshot even on mutex failure
      // to prevent up to 8m/day drift accumulation.
      portENTER_CRITICAL(&rtcTimeMux);
      live_min = current_min;
      live_sec = current_sec;
      portEXIT_CRITICAL(&rtcTimeMux);

#if USE_NUVOTON_UI == 1
      lcd.clear();
      lcd.noBacklight();
      vTaskDelay(50 / portTICK_PERIOD_MS);
      Serial1.flush();

      rtc_gpio_init(GPIO_NUM_4);
      rtc_gpio_set_direction(GPIO_NUM_4, RTC_GPIO_MODE_OUTPUT_ONLY);
      rtc_gpio_set_level(GPIO_NUM_4, 0);
      rtc_gpio_hold_en(GPIO_NUM_4);

      rtc_gpio_init(GPIO_NUM_32);
      rtc_gpio_set_direction(GPIO_NUM_32, RTC_GPIO_MODE_OUTPUT_ONLY);
      rtc_gpio_set_level(GPIO_NUM_32, 0);
      rtc_gpio_hold_en(GPIO_NUM_32);

      Serial1.end();
#else
      digitalWrite(32, LOW);       // Fallback cut if mutex totally hung / Path B power down
      gpio_hold_en(GPIO_NUM_32);
#endif
      gpio_hold_en(GPIO_NUM_26);
      gpio_hold_en(GPIO_NUM_16);
      gpio_hold_en(GPIO_NUM_17);
      gpio_deep_sleep_hold_en();
  }

  // Calculate time to sleep to target the NEXT exact 15-minute boundary
  // We calculate in SECONDS for precision using the live hardware read
  int next_boundary_min = ((live_min / 15) + 1) * 15;
  int sleep_seconds;

  // v6.31: Wake up 2m02s past boundary (:02:02, :17:02, :32:02, :47:02)
  // This satisfies Spatika/RTDAS server's 2-minute slot closing rule while saving battery during sleep.
  if (next_boundary_min >= 60) {
    sleep_seconds = (60 - live_min) * 60 - live_sec + 122; // Wake up 2m02s past boundary (:02:02)
  } else {
    sleep_seconds =
        (next_boundary_min * 60) - (live_min * 60 + live_sec) + 122; // Wake up 2m02s past boundary (:17:02, :32:02, :47:02)
  }

  // Safety bounds: 1 minute minimum, 20 minutes maximum
  if (sleep_seconds < 60) {
    debugln("[PWR] Sleep time < 1min, setting to 1min");
    sleep_seconds = 60;
  }
  if (sleep_seconds > 1200) {
    debugln("[PWR] Sleep time > 20min, setting to 15min");
    sleep_seconds = 900; // Default to 15 mins
  }

  debug("[PWR] Sleep: CurTime=");
  debug(current_hour);
  debug(":");
  debug(current_min);
  debug(":");
  debugln(current_sec);
  uint32_t awake_sec = millis() / 1000;
  debug(" Awake=");
  debug(awake_sec / 60);
  debug(":");
  debug(awake_sec % 60);
  debug(" (min:sec) | Sleep=");
  debug(sleep_seconds / 60);
  debug(":");
  debug(sleep_seconds % 60);
  debugln(" (min:sec)");

  // v5.65 P8 Fix: Phantom UI Wakeup Prevention
  // During deep sleep, standard pinMode(INPUT_PULLUP) is deactivated.
  // This causes the push button pin (GPIO 27) to float, making it highly susceptible
  // to RF noise/wind static, which randomly triggers ext0 and turns on the LCD mid-cycle.
  // By forcing the RTC pull-up, we lock it HIGH until genuinely pressed.
  // v5.85 P10 Fix: Simpler EXT0 config. Internal pull-up is essential for floating prevention.
  rtc_gpio_init(GPIO_NUM_27);
  rtc_gpio_set_direction(GPIO_NUM_27, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en(GPIO_NUM_27);
  rtc_gpio_pulldown_dis(GPIO_NUM_27);

  // Guard against instant wakeup loops: verify GPIO 27 level prior to sleep.
  // If GPIO 27 is currently LOW (stuck key, noise, or unpowered pin clamp),
  // arming EXT0 on LOW causes an instant 0ms deep sleep wakeup loop.
  delayMicroseconds(50);
  if (gpio_get_level(GPIO_NUM_27) == 1) {
    esp_sleep_enable_ext0_wakeup(GPIO_NUM_27, LOW);
  } else {
    debugln("[PWR] [WARN] GPIO 27 is LOW prior to sleep! EXT0 wakeup skipped to prevent instant sleep loop.");
  }
  // Use the calculated seconds directly
  esp_sleep_enable_timer_wakeup((uint64_t)sleep_seconds * uS_TO_S_FACTOR);

  // CRITICAL: Restored from Version 3.0. Adjusts ULP startup delay to prevent
  // hang in deep sleep.
  REG_SET_FIELD(RTC_CNTL_TIMER2_REG, RTC_CNTL_ULPCP_TOUCH_START_WAIT, 0x20);

  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);

  // Phase 7 Fix: Shut down SPI completely to eliminate 4mA SD Card Idle Bleed
  if (sd_card_ok) {
    SD.end();
    SPI.end();
  }

  // Phase 9 Fix: FINAL ATOMIC GUARD. Re-check for any activity that started during shutdown.
  // This catches the exact race where scheduler started on Core 1 while Core 0 was closing modem.
  portENTER_CRITICAL(&syncMux);
  bool race_sync_invalid = (sync_mode != eHttpStop && sync_mode != eSMSStop && sync_mode != eExceptionHandled && sync_mode != eSyncModeInitial);
  portEXIT_CRITICAL(&syncMux);
  
  // v5.76.2: Final-millisecond Mutex Audit
  bool modemMutexTaken = (uxSemaphoreGetCount(modemMutex) == 0);
  bool fsMutexTaken = (uxSemaphoreGetCount(fsMutex) == 0);

  if (schedulerBusy || gprs_started || httpInitiated || race_sync_invalid || health_in_progress || modemMutexTaken || fsMutexTaken) {
      // v6.56 M-2: no return from here. The modem is off and held, Wire has ended, the LCD
      // rail and the UART pins are held, SD/SPI have ended: nothing brings them back, so a
      // task that went on from here worked without its hardware (it used to return).
      // Let a file write in progress finish, then sleep 1 s: the unit starts clean and
      // the slot logic (in RTC memory) picks up whatever had started.
      debugln("[PWR] [CRIT] Activity during final shutdown: short 1 s sleep for a clean restart.");
      if (fsMutexTaken && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
        // Held to the end: no new write can start before the sleep
      }
      sleep_seconds = 1;
      esp_sleep_enable_timer_wakeup((uint64_t)1 * uS_TO_S_FACTOR);
  }

  esp_task_wdt_reset();
  Serial.flush();
  flushSerialSIT(); // Drain modem UART before entering deep sleep
  debugln("[PWR] Entering Deep Sleep");

  fault_guard_clear(); // v7.06: only here: a hang or crash in the shutdown steps above must count
  esp_deep_sleep_start();
  
  // Phase 9 Fix: Nuclear fallback. esp_deep_sleep_start() should never logically return.
  // If it fails silently, the disconnected RTOS will brick. Reboot immediately!
  ESP.restart();
}

// Validate ULP counters to prevent memory corruption
void validate_ulp_counters() {
  bool corrupted = false;

  // Calib mode flag should only be 0 or 1. Reset if corrupted or in normal deployment
  if (calib_mode_flag.val > 1 || ENABLE_CALIB_TEST == 0) {
    if (calib_mode_flag.val != 0) {
      debugf1("[ULP] Calib mode flag reset from %u to 0\n", calib_mode_flag.val);
      calib_mode_flag.val = 0;
      corrupted = true;
    }
  }

  // Calib count shouldn't exceed 1000
  if (calib_count.val > 1000) {
    debugf1("[ULP] Calib count corrupted (%u), resetting\n", calib_count.val);
    calib_count.val = 0;
    corrupted = true;
  }

  if (corrupted) {
    debugln("[ULP] Memory corruption detected and fixed");
  }
}

void set_wakeup_reason() {
  esp_sleep_wakeup_cause_t wakeup_reason;
  wakeup_reason = esp_sleep_get_wakeup_cause();
  switch (wakeup_reason) {
  case ESP_SLEEP_WAKEUP_EXT0:
    debugln("Wakeup caused by external signal using RTC_IO");
    // v5.77 Hardened: Trust the hardware. If the chip woke up via EXT0, 
    // it IS an EXT0 wakeup. Removing the 5ms noise gait that caused 'Phantom' suppression.
    rtc_gpio_deinit(GPIO_NUM_27);
    pinMode(27, INPUT_PULLUP); 
    wakeup_reason_is = ext0;
    break;
  case ESP_SLEEP_WAKEUP_EXT1:
    debugln("Wakeup caused by external signal using RTC_CNTL");
    wakeup_reason_is = ext1;
    break;
  case ESP_SLEEP_WAKEUP_TIMER:
    debugln("Wakeup caused by timer");
    wakeup_reason_is = timer;
    break;
  case ESP_SLEEP_WAKEUP_TOUCHPAD:
    debugln("Wakeup caused by touchpad");
    wakeup_reason_is = touchpad;
    break;
  case ESP_SLEEP_WAKEUP_ULP:
    debugln("Wakeup caused by ULP program");
    wakeup_reason_is = ulp;
    break;
  default:
    debugf1("Wakeup was not caused by deep sleep: %d\n", wakeup_reason_is);
    break;
  }
}

bool copyFilesFromSPIFFSToSD(const char *dirname) {
  if (!sd_card_ok) {
    debugln("[SD] Card not ready, attempting re-init (Dual-Pin Scan)...");
    int sd_pins[] = {5, 13};
    for (int retry = 0; retry < 3; retry++) { // v5.92: 3 Retries per pin
      for (int p = 0; p < 2; p++) {
        int cs_pin = sd_pins[p];
        SPI.begin(18, 19, 23, cs_pin);
        vTaskDelay(100 / portTICK_PERIOD_MS); // Stabilization delay
        if (SD.begin(cs_pin, SPI, 16000000)) {
          sd_card_ok = true;
          debugf("[SD] Hot-plug detection SUCCESS on Pin %d.\n", cs_pin);
          break;
        }
        SPI.end();
        vTaskDelay(500 / portTICK_PERIOD_MS); // Wait before pin swap
      }
      if (sd_card_ok) break;
    }
    if (!sd_card_ok) {
      debugln("[SD] [ERR] Re-init FAILED on all pins. Check card.");
      return false;
    }
  }
  
  // Phase 1: Snapshot Filenames
  // v5.89: Moved from Stack to Heap to prevent stack overflow (A-06)
  const int maxFiles = 128;
  String* fileList = new (std::nothrow) String[maxFiles];
  if (!fileList) {
    debugln("[SD] [ERR] Heap allocation failed for snapshot. Aborting.");
    return false;
  }
  // v7.07: in batches of maxFiles: only the first 128 files (the oldest days) were copied, and it said done
  int successCount = 0;
  int failCount = 0;
  int skip = 0;
  bool more = false;
  do {
  int fileCount = 0;
  int seen = 0;

  debugln("[SD] Scanning SPIFFS for snapshot...");
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
    File root = SPIFFS.open(dirname);
    if (root && root.isDirectory()) {
      File f = root.openNextFile();
      while (f && fileCount < maxFiles) {
        String n = f.name();
        if (n.endsWith(".txt") && seen++ >= skip) {
          // v5.89: Enforce leading slash for absolute path identification
          if (!n.startsWith("/")) n = "/" + n;
          fileList[fileCount++] = n;
        }
        f.close();
        f = root.openNextFile();
      }
      root.close();
    }
    xSemaphoreGive(fsMutex);
    debugf("[SD] Snapshot captured: %d files found.\n", fileCount);
  } else {
    debugln("[SD] [ERR] FS Mutex Busy during scan. Aborting.");
    delete[] fileList; 
    return false;
  }

  // Phase 2: Serialized Copy
  // We copy each file one-by-one, releasing the mutex between files to let the system breathe.

  for (int i = 0; i < fileCount; i++) {
    esp_task_wdt_reset();
    String srcPath = fileList[i];
    
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
      if (SPIFFS.exists(srcPath)) {
        File srcFile = SPIFFS.open(srcPath, FILE_READ);
        if (srcFile) {
          size_t fileSize = srcFile.size();
          char destPath[64];
          // Ensure destPath starts with a slash for SD library
          if (srcPath.startsWith("/")) {
            strncpy(destPath, srcPath.c_str(), sizeof(destPath)-1);
          } else {
            snprintf(destPath, sizeof(destPath), "/%s", srcPath.c_str());
          }
          destPath[sizeof(destPath)-1] = '\0';

          debugf("[SD] [%d/%d] Copying: %s (%d bytes)\n", i+1, fileCount, destPath, (int)fileSize);

          File destFile = SD.open(destPath, FILE_WRITE);
          if (destFile) {
            if (fileSize > 0) {
              uint8_t buffer[512];
              size_t totalWritten = 0;
              while (srcFile.available()) {
                size_t bytesRead = srcFile.read(buffer, sizeof(buffer));
                size_t written = destFile.write(buffer, bytesRead);
                totalWritten += written;
                esp_task_wdt_reset();
                if (written != bytesRead) {
                  debugf("[SD] [ERR] Write mismatch! Read: %d, Wrote: %d\n", (int)bytesRead, (int)written);
                  break;
                }
              }
              destFile.close();
              if (totalWritten == fileSize) {
                successCount++;
              } else {
                failCount++;
              }
            } else {
              destFile.close();
              successCount++;
            }
          } else {
            debugf("[SD] [ERR] Failed to create %s on SD\n", destPath);
            failCount++;
          }
          srcFile.close();
        } else {
          debugf("[SD] [ERR] Failed to open %s\n", srcPath.c_str());
          failCount++;
        }
      } else {
        debugf("[SD] [SKIP] File no longer exists: %s\n", srcPath.c_str());
        // Don't increment failCount for missing files (likely rotated out)
      }
      xSemaphoreGive(fsMutex);
      vTaskDelay(50 / portTICK_PERIOD_MS); // v5.88: Mutex Pulse Delay (Let scheduler log data)
    } else {
      debugf("[SD] [ERR] Mutex Busy. Skipping %s\n", srcPath.c_str());
      failCount++;
    }
  }

  more = (fileCount == maxFiles);
  skip += fileCount;
  } while (more);

  debugf("[SD] Bulk Copy Finished. Success: %d, Fail: %d\n", successCount, failCount);
  
  // v5.89: Cleanup heap allocation
  delete[] fileList;
  return (failCount == 0); // Return true if all attempted operations succeeded (or nothing to copy)
}

void get_chip_id() {
  uint64_t chipid = ESP.getEfuseMac();
  snprintf(chip_id, sizeof(chip_id), "%04X%08X", (uint16_t)(chipid >> 32),
           (uint32_t)chipid);
  debug("Chip ID: ");
  debugln(chip_id);
}

/**
 * Perform manual I2C Bus Recovery
 * If a slave device is hanging (holding SDA low), we pulse SCL until it
 * releases
 */
void recoverI2CBus(bool alreadyLocked) {
  if (!alreadyLocked) {
    if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) != pdTRUE) {
      debugln("[I2C] Recovery skipped: Mutex held by another task");
      return;
    }
  }
  // Quick check: If SDA is high, the bus is not hung.
  // v5.66: Prevent false 1-second delays during deep sleep shutdown sequences.
  pinMode(I2C_SDA, INPUT_PULLUP);
  if (digitalRead(I2C_SDA) == HIGH) {
    Wire.begin(I2C_SDA, I2C_SCL, 100000); // Re-attach peripheral peripheral pins
    Wire.setTimeOut(I2C_TIMEOUT_MS);
    if (!alreadyLocked) xSemaphoreGive(i2cMutex);
    return;
  }

  debugln("[I2C] [CRIT] Bus hang detected! Attempting recovery...");

  // End any existing Wire session
  Wire.end();

  // Switch SCL to output to drive clock pulses
  pinMode(I2C_SCL, OUTPUT);
  digitalWrite(I2C_SCL, HIGH);

  // v5.59 Power Optimization: Reduced blind delay from 5000ms to 1000ms.
  // The subsequent hardware initializations (Wire/SPI) act as surgical delays.
  vTaskDelay(1000 / portTICK_PERIOD_MS);

  // If SDA is stuck low, pulse SCL up to 9 times to "clock out" the hanging
  // data bit
  bool recovered = false;
  for (int i = 0; i < 10; i++) {
    if (digitalRead(I2C_SDA) == HIGH) {
      debugf1("[I2C] Bus released after %d pulses\n", i);
      recovered = true;
      break;
    }
    digitalWrite(I2C_SCL, LOW);
    delayMicroseconds(10);
    digitalWrite(I2C_SCL, HIGH);
    delayMicroseconds(10);
  }

  if (!recovered) {
    debugln("[I2C] [ERR] Recovery failed: SDA still stuck low!");
  } else {
    debugln("[I2C] ✅ Recovery successful.");
  }

  // Re-initialize Wire
  Wire.begin(I2C_SDA, I2C_SCL, 100000);
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  
  if (!alreadyLocked) {
    xSemaphoreGive(i2cMutex);
  }
}


/**
 * Persists current coordinates and timestamp (v5.49) to SPIFFS
 */
void saveGPS() {
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    debugln("[SPIFFS] Mutex Timeout: Skipping saveGPS");
    return;
  }
  gps_latitude = lati;
  gps_longitude = longi;
  File file = SPIFFS.open("/gps_fix.tmp", FILE_WRITE);
  if (file) {
    file.printf("%.6f,%.6f,%d,%d,%d", lati, longi, current_day, current_month,
                current_year);
    file.close();
    if (SPIFFS.exists("/gps_fix.txt")) {
        SPIFFS.remove("/gps_fix.txt");
    }
    if (SPIFFS.rename("/gps_fix.tmp", "/gps_fix.txt")) {
        debugln("[PWR] GPS Fix persisted successfully.");
    }
    gps_fix_dd = current_day;
    gps_fix_mm = current_month;
    gps_fix_yy = current_year;
    debugln("[GPS] Location persisted ATOMICALLY to SPIFFS");
  }
  xSemaphoreGive(fsMutex);
}

/**
 * Loads last known coordinates and timestamp (v5.49) from SPIFFS
 */
void loadGPS() {
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    debugln("[SPIFFS] Mutex Timeout: Skipping loadGPS");
    return;
  }
  if (!SPIFFS.exists("/gps_fix.txt") && SPIFFS.exists("/gps_fix.tmp")) {
    debugln("[GPS] txt missing but tmp found. Recovering...");
    SPIFFS.rename("/gps_fix.tmp", "/gps_fix.txt");
  }

  if (SPIFFS.exists("/gps_fix.txt")) {
    File file = SPIFFS.open("/gps_fix.txt", FILE_READ);
    if (file) {
      char line_buf[128];
      int r = file.readBytes(line_buf, sizeof(line_buf) - 1);
      line_buf[r] = '\0';
      file.close();
      double loaded_lat = 0.0, loaded_lon = 0.0;
      int items = sscanf(line_buf, "%lf,%lf,%d,%d,%d", &loaded_lat, &loaded_lon, &gps_fix_dd,
                         &gps_fix_mm, &gps_fix_yy);
      if (items < 2) {
        items = sscanf(line_buf, "%lf,%lf", &loaded_lat, &loaded_lon);
      }
      if (items >= 2 && (fabs(loaded_lat) > 0.00001 || fabs(loaded_lon) > 0.00001)) {
        lati = loaded_lat;
        longi = loaded_lon;
        gps_latitude = lati;
        gps_longitude = longi;
        debugf5("[GPS] Loaded from SPIFFS: %.6f,%.6f (Fix: %02d/%02d/%d)\n",
                lati, longi, gps_fix_dd, gps_fix_mm, gps_fix_yy);
      } else {
        debugln("[GPS] No valid persisted coordinates in /gps_fix.txt");
      }
    }
  } else {
    debugln("[GPS] No persisted location found.");
  }
  xSemaphoreGive(fsMutex);
}

bool isDigitStr(const char *s) {
  if (!s || !*s)
    return false;
  while (*s) {
    if (!isdigit(*s))
      return false;
    s++;
  }
  return true;
}
// One-time reconstruction of sent masks from SPIFFS files (Session Recovery)
RTC_DATA_ATTR bool backfill_done = false;

void scanFileToMask(const char *fName, uint32_t *mask) {
  if (!SPIFFS.exists(fName))
    return;
  File f = SPIFFS.open(fName, FILE_READ);
  if (!f)
    return;
  char buf[128];
  while (f.available()) {
    int l = f.readBytesUntil('\n', buf, sizeof(buf) - 1);
    buf[l] = '\0';
    if (l < 5)
      continue;

    char *commaPtr = strchr(buf, ',');
    if (commaPtr != NULL) {
      int sNum = -1;
      int sigVal = 0;
      
      // Basic CSV parse to find SampleNo and SignalStrength using strtok_r
      char *token;
      char *saveptr_scan = NULL;
      token = strtok_r(buf, ",", &saveptr_scan);
      if (token) sNum = atoi(token);
      
      // ISSUE-H4 fix v5.65: Signal strength field position differs per SYSTEM type.
      // SYSTEM 0 (RF):     sampleNo,date,time,instRF,cumRF,signal,bat     [INFO] field 5
      // SYSTEM 1 (TWS):    sampleNo,date,time,temp,hum,ws,wd,signal,bat   [INFO] field 7
      // SYSTEM 2 (TWS-RF): sampleNo,date,time,cumRF,temp,hum,ws,wd,signal,bat [INFO] field 8
      // Previously hardcoded field 8 for all systems, causing SYSTEM 0 and 1
      // to read bat_val (e.g. 4) instead of signal (-111), silently marking
      // gap-filled records as "sent" and inflating the dashboard count.
#if SYSTEM == 0
      const int sig_field = 5;
#elif SYSTEM == 1
      const int sig_field = 7;
#elif SYSTEM == 2
      const int sig_field = 8;
#elif SYSTEM == 3
      const int sig_field = 9;
#endif
      for (int i = 0; i < sig_field && token != NULL; i++) {
        token = strtok_r(NULL, ",", &saveptr_scan);
      }
      
      if (token) sigVal = atoi(token);

      // v6.21: Count all stored sample records in the daily file.
      // Unsent records are accurately subtracted by subtractUnsentFromMask() below.
      // This prevents delivered backlog items (which have signal=-111 in SPIFFS) from falsely causing NDM FAIL / low NetCount after a reboot.
      if (sNum >= 0 && sNum <= 95) {
        mask[sNum / 32] |= (1UL << (sNum % 32));
      }
    }
  }
  f.close();
}

int countStored(const char *fName) {
  if (!SPIFFS.exists(fName))
    return 0;
  File f = SPIFFS.open(fName, FILE_READ);
  if (!f)
    return 0;
  int count = 0;
  char line_buf[128];
  while (f.available()) {
    // v7.95: Keep WDT alive during file scan
    esp_task_wdt_reset();
    int l = f.readBytesUntil('\n', line_buf, sizeof(line_buf) - 1);
    line_buf[l] = '\0';
    
    // v5.79: Optimized char search (No heap String)
    if (l >= 10 && (strchr(line_buf, ',') || strchr(line_buf, ';'))) {
      count++;
      if (count >= 120) // v7.95: Increased cap to 120 for safety
        break; 
    }
  }
  f.close();
  return count;
}

float restoreRainfall(const char *fName) {
  if (!SPIFFS.exists(fName))
    return 0.0;
  File f = SPIFFS.open(fName, FILE_READ);
  if (!f)
    return 0.0;

  // v7.67: Efficiently read last valid line by seeking backwards from EOF
  // avoids allocating 96 String objects for a full-file scan.
  int fSize = f.size();
  if (fSize < 20) {
    f.close();
    return 0.0;
  }

  // Seek back up to 512 bytes from EOF to capture the last 1-2 lines
  int seekFrom = max(0, fSize - 512);
  f.seek(seekFrom);
  char lastLine[RECORD_LENGTH_TWSRF + 10] = {0};
  char line_tmp[128];
  while (f.available()) {
    int r = f.readBytesUntil('\n', line_tmp, sizeof(line_tmp)-1);
    line_tmp[r] = '\0';
    trim_whitespace(line_tmp);
    if (strlen(line_tmp) > 20) {
      strncpy(lastLine, line_tmp, sizeof(lastLine)-1);
      lastLine[sizeof(lastLine)-1] = '\0';
    }
  }
  f.close();

  if (strlen(lastLine) > 0) {
    // P0-A fix v5.65: Field layout differs per SYSTEM type.
    int firstComma = -1, secondComma = -1, thirdComma = -1, fourthComma = -1, fifthComma = -1;
    const char *p = lastLine;
    int comma_count = 0;
    for(int i=0; p[i]; i++) {
        if(p[i] == ',') {
            comma_count++;
            if(comma_count == 1) firstComma = i;
            else if(comma_count == 2) secondComma = i;
            else if(comma_count == 3) thirdComma = i;
            else if(comma_count == 4) fourthComma = i;
            else if(comma_count == 5) fifthComma = i;
        }
    }
    
    if (firstComma == -1)
      return 0.0;
    
    char rfStr[16] = {0};
#if SYSTEM == 0
    // For TRG: skip one more comma to land on cum_rf (field 4)
    if (fourthComma != -1 && fifthComma != -1) {
        int len = fifthComma - (fourthComma + 1);
        if(len > 0 && len < (int)sizeof(rfStr)) {
            strncpy(rfStr, lastLine + fourthComma + 1, len);
            rfStr[len] = '\0';
        }
    }
#else
    // For SYSTEM 2 and SYSTEM 1: cum_rf (or placeholder) is at field 3
    if (thirdComma != -1 && fourthComma != -1) {
        int len = fourthComma - (thirdComma + 1);
        if(len > 0 && len < (int)sizeof(rfStr)) {
            strncpy(rfStr, lastLine + thirdComma + 1, len);
            rfStr[len] = '\0';
        }
    }
#endif
    trim_whitespace(rfStr);
    return (strlen(rfStr) > 0) ? atof(rfStr) : 0.0;
  }
  return 0.0;
}

int countNightStored(const char *fName) {
  if (!SPIFFS.exists(fName))
    return 0;
  File f = SPIFFS.open(fName, FILE_READ);
  if (!f)
    return 0;
  int count = 0;
  char line_buf[128];
  while (f.available()) {
    esp_task_wdt_reset(); // Keep watchdog happy during scan
    int l = f.readBytesUntil('\n', line_buf, sizeof(line_buf) - 1);
    line_buf[l] = '\0';
    if (l >= 10) {
      char *commaPtr = strchr(line_buf, ',');
      if (commaPtr != NULL) {
        int sNum = atoi(line_buf);
        if (sNum >= 50 && sNum <= 85) {
          count++;
        }
      }
    }
  }
  f.close();
  return count;
}

void subtractUnsentFromMask(const char *uFile) {
  if (!SPIFFS.exists(uFile))
    return;
  File f = SPIFFS.open(uFile, FILE_READ);
  if (!f)
    return;

  bool isFtpFile =
      (strstr(uFile, ".kwd") != NULL || strstr(uFile, ".swd") != NULL ||
       strstr(uFile, "ftpunsent") != NULL);

  // v7.04: records before the backlog pointer have been sent. Caller holds fsMutex (reconstructSentMasks).
  const long sent_upto = load_unsent_pointer_locked();
  char line_buf[128];
  while (f.available()) {
    esp_task_wdt_reset(); // v7.80: Handle massive backlog files without timeout
    vTaskDelay(pdMS_TO_TICKS(1)); // Phase 7 Fix: Native RTOS 1ms yield
    long pos = f.position(); // Save position of the FIRST byte of the line
    // v5.80: Final heap optimization - direct buffer parsing
    int l = f.readBytesUntil('\n', line_buf, sizeof(line_buf) - 1);
    line_buf[l] = '\0';
    
    // v7.04: every system (all send their backlog from /unsent.txt since v6.56; was SYSTEM 0 only)
    if (strstr(uFile, "unsent.txt") && !strstr(uFile, "ftpunsent.txt")) {
        if (pos < sent_upto) continue; // v7.04: the saved pointer (unsent_pointer_count is 0 after a boot)
    }

    if (l < 10) continue;

    int sNum = -1;
    int d_year = current_year, d_month = current_month, d_day = current_day;

    if (isFtpFile) {
      // FTP format: stnId;YYYY-MM-DD,HH:MM;...
      char *semi1 = strchr(line_buf, ';');
      if (semi1 == NULL) continue;
      char *semi2 = strchr(semi1 + 1, ';');
      if (semi2 == NULL) continue;
      
      *semi2 = '\0'; // Null terminate at second semicolon
      char *dateTime = semi1 + 1;
      if (strlen(dateTime) >= 10) {
          d_year = atoi(dateTime);
          d_month = atoi(dateTime + 5);
          d_day = atoi(dateTime + 8);
          
          char *comma = strchr(dateTime, ',');
          if (comma) {
              int h = atoi(comma + 1);
              char *colon = strchr(comma + 1, ':');
              int m = colon ? atoi(colon + 1) : 0;
              int raw = h * 4 + m / 15;
              sNum = (raw + 61) % 96;
          }
      }
    } else {
      // CSV format: sampleNo,YYYY-MM-DD,...
      sNum = atoi(line_buf);
      char *comma1 = strchr(line_buf, ',');
      if (comma1) {
          d_year = atoi(comma1 + 1);
          d_month = atoi(comma1 + 6);
          d_day = atoi(comma1 + 9);
      }
    }

    if (sNum >= 0 && sNum <= 95) {
      // Calculate 'NOW' meteorological close date
      int cur_dd, cur_mm, cur_yy, curr_h, curr_m;
      portENTER_CRITICAL(&rtcTimeMux);
      cur_dd = current_day;
      cur_mm = current_month;
      cur_yy = current_year;
      curr_h = (current_hour < 24) ? current_hour : 0;
      curr_m = (current_min < 60) ? current_min : 0;
      portEXIT_CRITICAL(&rtcTimeMux);

      int curr_sNum = (curr_h * 4 + curr_m / 15 + 61) % 96;
      if (curr_sNum <= 60) {
        next_date(&cur_dd, &cur_mm, &cur_yy);
      }

      // Calculate 'RECORD' meteorological close date
      int rec_dd = d_day, rec_mm = d_month, rec_yy = d_year;
      if (sNum <= 60) {
        next_date(&rec_dd, &rec_mm, &rec_yy);
      }

      bool isToday = (cur_yy == rec_yy && cur_mm == rec_mm && cur_dd == rec_dd);

      // Subtraction Logic: Clear the bit if found in unsent file
      if (isToday) {
        diag_sent_mask_cur[sNum / 32] &= ~(1UL << (sNum % 32));
      } else {
        diag_sent_mask_prev[sNum / 32] &= ~(1UL << (sNum % 32));
      }
    }
  }
  f.close();
}

void reconstructSentMasks(bool alreadyLocked) {
  if (!alreadyLocked) {
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
      debugln("[SPIFFS] Mutex Timeout: Skipping reconstructSentMasks");
      return;
    }
  }
  if (backfill_done) {
    if (!alreadyLocked)
      xSemaphoreGive(fsMutex);
    return;
  }

  // v7.80: Ensure mask is scanned if cur mask is uninitialized (diag_sent_mask_cur[0] == 0)
  if (rtc_get_reset_reason(0) == DEEPSLEEP_RESET && diag_pd_count > 0 && (diag_sent_mask_cur[0] != 0 || diag_sent_mask_cur[1] != 0)) {
    if (!alreadyLocked)
      xSemaphoreGive(fsMutex);
    return;
  }

  debugln("[GoldenData] Starting Sent Mask Reconstruction from SPIFFS...");

  char cleanStn[16];
  strncpy(cleanStn, station_name, 15);
  cleanStn[15] = '\0';
  int slen = strlen(cleanStn);
  while (slen > 0 && cleanStn[slen - 1] == ' ') {
    cleanStn[slen - 1] = '\0';
    slen--;
  }

  // 1. Mark everything in full log files as 'Sent' initially
  char prevFile[32];
  char curFile[32];

  // v5.79: Torn Time Read Fix
  struct tm snapshot;
  getTimeSnapshot(&snapshot);
  int cur_dd = rf_cls_dd, cur_mm = rf_cls_mm, cur_yy = rf_cls_yy;
  if (cur_yy < 2025 || cur_mm < 1 || cur_mm > 12 || cur_dd < 1 || cur_dd > 31) {
    cur_dd = snapshot.tm_mday; cur_mm = snapshot.tm_mon + 1; cur_yy = snapshot.tm_year + 1900;
    int calcSlot = (snapshot.tm_hour * 4 + snapshot.tm_min / 15 + 61) % 96;
    if (calcSlot <= 60) next_date(&cur_dd, &cur_mm, &cur_yy);
  }
  int prev_dd = cur_dd, prev_mm = cur_mm, prev_yy = cur_yy;
  previous_date(&prev_dd, &prev_mm, &prev_yy);

  snprintf(prevFile, sizeof(prevFile), "/%s_%04d%02d%02d.txt", cleanStn,
           prev_yy, prev_mm, prev_dd);
  if (!SPIFFS.exists(prevFile)) {
    // Try legacy format with raw station_name (might have trailing spaces)
    snprintf(prevFile, sizeof(prevFile), "/%s_%04d%02d%02d.txt", station_name,
             prev_yy, prev_mm, prev_dd);
  }
  scanFileToMask(prevFile, diag_sent_mask_prev);
  diag_pd_count_prev = countStored(prevFile);
  diag_ndm_count_prev = countNightStored(prevFile);

  snprintf(curFile, sizeof(curFile), "/%s_%04d%02d%02d.txt", cleanStn, cur_yy,
           cur_mm, cur_dd);
  if (!SPIFFS.exists(curFile)) {
    snprintf(curFile, sizeof(curFile), "/%s_%04d%02d%02d.txt", station_name,
             cur_yy, cur_mm, cur_dd);
  }
  scanFileToMask(curFile, diag_sent_mask_cur);
  diag_pd_count = countStored(curFile);
  diag_ndm_count = countNightStored(curFile);
  new_current_cumRF = restoreRainfall(curFile);

  // v7.87: Multi-station / re-flash fallback: scan SPIFFS for any extra files ending with today's or yesterday's date suffix
  char curSuffix[16], prevSuffix[16];
  snprintf(curSuffix, sizeof(curSuffix), "_%04d%02d%02d.txt", cur_yy, cur_mm, cur_dd);
  snprintf(prevSuffix, sizeof(prevSuffix), "_%04d%02d%02d.txt", prev_yy, prev_mm, prev_dd);

  File spiffsRoot = SPIFFS.open("/");
  if (spiffsRoot) {
    File file = spiffsRoot.openNextFile();
    while (file) {
      String fname = file.name();
      if (!fname.startsWith("/")) fname = "/" + fname;
      if (!file.isDirectory() && fname != curFile && fname != prevFile) {
        if (fname.endsWith(curSuffix)) {
          scanFileToMask(fname.c_str(), diag_sent_mask_cur);
          diag_pd_count += countStored(fname.c_str());
          diag_ndm_count += countNightStored(fname.c_str());
          float r = restoreRainfall(fname.c_str());
          if (r > new_current_cumRF) new_current_cumRF = r;
        } else if (fname.endsWith(prevSuffix)) {
          scanFileToMask(fname.c_str(), diag_sent_mask_prev);
          diag_pd_count_prev += countStored(fname.c_str());
          diag_ndm_count_prev += countNightStored(fname.c_str());
        }
      }
      file = spiffsRoot.openNextFile();
    }
  }

  // 2. Subtract records that are currently in 'Unsent' files
  subtractUnsentFromMask("/unsent.txt");
  subtractUnsentFromMask("/ftpunsent.txt");

  // 3. Restore Sent Counters from the reconstructed Masks
  int cur_sent = 0;
  int prev_sent = 0;
  for (int i = 0; i < 96; i++) {
    if (diag_sent_mask_cur[i / 32] & (1UL << (i % 32)))
      cur_sent++;
    if (diag_sent_mask_prev[i / 32] & (1UL << (i % 32)))
      prev_sent++;
  }
  diag_http_success_count = cur_sent;
  diag_http_success_count_prev = prev_sent;
  diag_first_http_count =
      cur_sent; // v7.86 Reconstruct from mask so values make sense after boot
  diag_first_http_count_prev = prev_sent;

  backfill_done = true;
  debugln("[GoldenData] Reconstruction Complete (Sent-Accurate).");
  if (!alreadyLocked)
    xSemaphoreGive(fsMutex);
}

void reset_all_diagnostics() {
  debugln("[SYS] Resetting all diagnostic counters...");
  day_cum_wipe(); // v7.02: DELETE DATA / factory reset: the day's total starts at 0

  backfill_done = false; // Phase 7 Fix: Prevent permanent backfill amnesia after factory wipe.
  
  // Primary counters
  diag_net_data_count = 0;
  diag_net_data_count_prev = 0;
  diag_pd_count = 0;
  diag_pd_count_prev = 0;
  diag_ndm_count = 0;
  diag_ndm_count_prev = 0;
  diag_first_http_count = 0;
  diag_first_http_count_prev = 0;

  // HTTP Metrics
  diag_consecutive_http_fails = 0;
  diag_daily_http_fails = 0;
  diag_http_present_fails = 0;
  diag_http_cum_fails = 0;
  diag_http_time_total = 0;
  diag_http_success_count = 0;
  diag_http_success_count_prev = 0;
  diag_http_retry_count = 0;
  diag_http_retry_count_prev = 0;

  // Registration metrics
  diag_consecutive_reg_fails = 0;
  diag_consecutive_sim_fails = 0;
  diag_reg_count = 0;
  diag_reg_time_total = 0;
  diag_reg_worst = 0;
  diag_modem_mutex_fails = 0; // v5.55
  diag_backlog_total = 0;     // v5.55
  strcpy(diag_reg_fail_type, "NONE");

  // Pulse / Accuracy counters (v5.49)
  portENTER_CRITICAL(&windMux);   // v7.07: the wind task adds to these under this lock
  total_wind_pulses_32 = 0;
  last_sched_wind_pulses_32 = 0;
  last_raw_wind_count = wind_count.val; // v6.56: anchor to hardware (counter is not zeroed)
  portEXIT_CRITICAL(&windMux);
  total_rf_pulses_32 = 0;
  last_sched_rf_pulses_32 = 0;
  last_raw_rf_count = rf_count.val;     // v6.56 H-1: anchor to hardware (counter is not zeroed)
  diag_last_rf_val = 0;

  // Sensor diagnostic flags
  diag_ws_same_count = 0;
  temp_same_count = 0;
  hum_same_count = 0;
  prev_15min_temp = INITIAL_PREV_TEMP;
  prev_15min_hum = INITIAL_PREV_HUM;
  prev_15min_ws = 0.0;
  
  diag_temp_cv = false;
  diag_hum_cv = false;
  diag_ws_cv = false;
  diag_temp_erv = false;
  diag_hum_erv = false;
  diag_ws_erv = false;
  diag_temp_erz = false;
  diag_hum_erz = false;
  diag_rain_jump = false;
  diag_rain_calc_invalid = false;
  diag_rain_reset = false;

  // Status flags
  strcpy(diag_cdm_status, "PENDING");
  strcpy(diag_http_fail_reason, "NONE");
  diag_rejected_count = 0;

  // Masks
  for (int i = 0; i < 3; i++) {
    diag_sent_mask_cur[i] = 0;
    diag_sent_mask_prev[i] = 0;
  }

  // Force a fresh daily cycle
  diag_last_rollover_day = -1;
  diag_http_success_count = 0;
  diag_http_retry_count = 0;
  diag_http_present_fails = 0;
  diag_http_cum_fails = 0;
  diag_cum_fail_reset_month = -1;

  debugln("[SYS] Diagnostics cleaned.");
}

int get_total_backlogs(bool force) {
  static unsigned long last_backlog_check = 0;
  // If we checked in the last 10 seconds, return the cached value
  if (!force && last_backlog_check > 0 && (millis() - last_backlog_check < 10000)) {
    return diag_backlog_total;
  }

  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(force ? 5000 : 50)) != pdTRUE) {
    return diag_backlog_total; // Return cached value on contention
  }

  int total = 0;
  const char *files[] = {"/unsent.txt", "/ftpunsent.txt"};
  for (int i = 0; i < 2; i++) {
    // v5.76: Atomic Open (R-02 fix)
    File f = SPIFFS.open(files[i], FILE_READ);
    if (f) {
      // v5.68 BUGFIX: Accurate UI Backlog Count
      if (i == 0) {
        File ptrFile = SPIFFS.open("/unsent_pointer.txt", FILE_READ);
        if (ptrFile) {
          char pBuf[32];
          int r = ptrFile.readBytes(pBuf, sizeof(pBuf) - 1);
          pBuf[r] = '\0';
          long ptrVal = atol(pBuf);
          if (ptrVal > 0) {
            if (ptrVal < (long)f.size()) {
              f.seek(ptrVal);
            } else {
              f.seek(f.size()); // All records in unsent file have been sent
            }
          }
          ptrFile.close();
        }
      }

        // v5.67 UI FREEZE FIX: Switch from slow String allocation to raw buffer read
        char tbuf[128];
        while (f.available()) {
          int len = f.readBytesUntil('\n', tbuf, sizeof(tbuf) - 1);
          if (len > 10) {
            total++;
          }
          if (total % 100 == 0) esp_task_wdt_reset(); // Keep watchdog happy
        }
        f.close();
      }
    }
  xSemaphoreGive(fsMutex);
  diag_backlog_total = total;
  last_backlog_check = millis();
  return total;
}

// v7.07: the panel voltage, the only place it is worked out. Divider 620K/100K = 7.20, with the chip's
// own ADC calibration. Matrix units used 7.80 at the start and 6.119 in the slot (7.20 for a full scale
// of 3480, left when that became 4095): 15 % low, "SOLAR LOW" at a real 11 to 13 V.
float solar_volts(float raw) {
  static esp_adc_cal_characteristics_t chars;
  static bool initialized = false;
  if (!initialized) {
    esp_adc_cal_characterize(ADC_UNIT_2, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &chars);
    initialized = true;
  }
  if (raw < 1.0f) return 0.0f;   // nothing on the pin: the calibration's offset would show as about 1 V
  return (float)esp_adc_cal_raw_to_voltage((uint32_t)(raw + 0.5f), &chars) / 1000.0f * (720.0f / 100.0f);
}

#if USE_NUVOTON_UI == 1
void read_and_calibrate_voltages() {
  static esp_adc_cal_characteristics_t adc_chars_unit1;
  static esp_adc_cal_characteristics_t adc_chars_unit2;
  static bool initialized = false;
  if (!initialized) {
    esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &adc_chars_unit1);
    esp_adc_cal_characterize(ADC_UNIT_2, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &adc_chars_unit2);
    initialized = true;
  }

  // 1. Read 2.7V Zener reference on GPIO13 (ADC2_CHANNEL_4)
  long ref_sum = 0;
  int ref_samples = 0;
  for (int i = 0; i < 10; i++) {
    int raw;
    if (adc2_get_raw(ADC2_CHANNEL_4, ADC_WIDTH_BIT_12, &raw) == ESP_OK) {
      ref_sum += raw;
      ref_samples++;
    }
    vTaskDelay(2 / portTICK_PERIOD_MS);
  }
  
  float ref_volt_measured = 0.0;
  if (ref_samples > 0) {
    uint32_t avg_ref_raw = ref_sum / ref_samples;
    uint32_t ref_mv = esp_adc_cal_raw_to_voltage(avg_ref_raw, &adc_chars_unit2);
    ref_volt_measured = (float)ref_mv / 1000.0;
  }

  // If GPRS is powered on, the Zener diode provides a stable 2.7V reference.
  // Only apply calibration if Zener voltage is within expected 2.5V - 2.9V range.
  if (ref_volt_measured >= 2.5 && ref_volt_measured <= 2.9) {
    last_cal_factor = 2.7 / ref_volt_measured;
  } else {
    last_cal_factor = 1.0;
  }

  // Update REF VOLT value (apply calibration factor to the raw/measured reading)
  ref_volt_val = ref_volt_measured * last_cal_factor;

  // 2. Read Battery Voltage on GPIO33 (ADC1_CHANNEL_5)
  long bat_sum = 0;
  int bat_min = 4095, bat_max = 0; // v7.03: spread of the samples (steadiness test, gprs_bat_slot_decide)
  for (int i = 0; i < 10; i++) {
    const int raw = adc1_get_raw(ADC1_CHANNEL_5);
    bat_sum += raw;
    if (raw < bat_min) bat_min = raw;
    if (raw > bat_max) bat_max = raw;
    vTaskDelay(2 / portTICK_PERIOD_MS);
  }
  uint32_t avg_bat_raw = bat_sum / 10;
  uint32_t bat_mv = esp_adc_cal_raw_to_voltage(avg_bat_raw, &adc_chars_unit1);
  float bat_pin_volt = (float)bat_mv / 1000.0;
  li_bat_val = bat_pin_volt * (840.0 / 620.0) * last_cal_factor;  // Hardware resistor divider: R1=220k, R2=620k (840/620 = 1.3548)
  li_bat = li_bat_val;
  li_bat_spread = ((float)esp_adc_cal_raw_to_voltage(bat_max, &adc_chars_unit1) -
                   (float)esp_adc_cal_raw_to_voltage(bat_min, &adc_chars_unit1)) / 1000.0f *
                  (840.0f / 620.0f) * last_cal_factor;

  // 3. Read 3.3V Rail on GPIO36 (ADC1_CHANNEL_0)
  long v33_sum = 0;
  for (int i = 0; i < 10; i++) {
    v33_sum += adc1_get_raw(ADC1_CHANNEL_0);
    vTaskDelay(2 / portTICK_PERIOD_MS);
  }
  uint32_t avg_v33_raw = v33_sum / 10;
  uint32_t v33_mv = esp_adc_cal_raw_to_voltage(avg_v33_raw, &adc_chars_unit1);
  float v33_pin_volt = (float)v33_mv / 1000.0;
  bat_3v3_val = v33_pin_volt * (840.0 / 620.0) * last_cal_factor;  // Calibrated multiplier for 3.3V system rail

  // 4. Read Solar on GPIO25 (ADC2_CHANNEL_8)
  if (!wifi_active) {
    long solar_sum = 0;
    int solar_samples = 0;
    for (int i = 0; i < 10; i++) {
      int raw;
      if (adc2_get_raw(ADC2_CHANNEL_8, ADC_WIDTH_BIT_12, &raw) == ESP_OK) {
        solar_sum += raw;
        solar_samples++;
      }
      vTaskDelay(2 / portTICK_PERIOD_MS);
    }
    if (solar_samples > 0) {
      solar = (float)solar_sum / solar_samples;
      solar_val = solar_volts(solar) * last_cal_factor;
    }
  }
}
#endif

float get_calibrated_battery_voltage() {
#if USE_NUVOTON_UI == 1
  read_and_calibrate_voltages();
  return li_bat_val;
#else
  static esp_adc_cal_characteristics_t adc_chars;
  static bool initialized = false;
  if (!initialized) {
    esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &adc_chars);
    initialized = true;
  }
  // v7.03: 10 samples (was 1), as the Nuvoton build, and their spread for the steadiness test
  long bat_sum = 0;
  int bat_min = 4095, bat_max = 0;
  for (int i = 0; i < 10; i++) {
    const int raw = adc1_get_raw(ADC1_CHANNEL_5);
    bat_sum += raw;
    if (raw < bat_min) bat_min = raw;
    if (raw > bat_max) bat_max = raw;
    vTaskDelay(2 / portTICK_PERIOD_MS);
  }
  uint32_t voltage_mv = esp_adc_cal_raw_to_voltage(bat_sum / 10, &adc_chars);
  li_bat_val = ((float)voltage_mv / 1000.0) * (840.0 / 620.0);  // Hardware resistor divider: R1=220k, R2=620k (840/620 = 1.3548)
  li_bat = li_bat_val;
  li_bat_spread = ((float)esp_adc_cal_raw_to_voltage(bat_max, &adc_chars) -
                   (float)esp_adc_cal_raw_to_voltage(bat_min, &adc_chars)) / 1000.0f * (840.0f / 620.0f);
  return li_bat_val;
#endif
}


// ---------------------------------------------------------------- v7.03: GPRS battery checks
// See globals.h (GPRS_BAT_*). NVS namespace "gprs-bat": "real" (the unit has shown real readings),
// "nb_day" (yyyymmdd: a try delivered while the reading said low, so it is not believed that day).
static volatile bool gb_real_seen = false;
static volatile int gb_not_believed_day = 0;
RTC_DATA_ATTR static int gb_real_run = 0;      // slots in a row with a real-looking reading
RTC_DATA_ATTR static float gb_run_last_v = 0;  // the previous one (steadiness from slot to slot)
float li_bat_spread = 0;                       // max - min of the last reading's 10 samples (V)
RTC_DATA_ATTR static int gb_low_slots = 0;     // Survival Mode slots in a row, for the tries
RTC_DATA_ATTR static bool gb_try_slot = false; // this slot is a try
RTC_DATA_ATTR static int gb_try_day = 0;        // its day: a 23:45 try is judged at 00:00

static int gb_today() { return current_year * 10000 + current_month * 100 + current_day; }

void gprs_bat_load() {
  Preferences p;
  if (p.begin("gprs-bat", true)) {
    gb_real_seen = p.getBool("real", false);
    gb_not_believed_day = p.getInt("nb_day", 0);
    p.end();
  }
  debugf("[PWR] GPRS battery reading: %s\n", gb_real_seen ? "real (divider fitted)" : "not yet shown real");
}

static bool gb_believed(float v) {
  if (v < GPRS_BAT_MIN_REAL_V || v > GPRS_BAT_MAX_REAL_V) return false;
  if (gb_not_believed_day != 0 && gb_not_believed_day == gb_today()) return false;
  return true;
}

bool gprs_bat_below(float limit) {
  const float v = li_bat_val;
  return gb_believed(v) && v < limit;
}

// Below limit on a unit known to have a divider. v7.04: used only for the LCD / web page warning
// "GPRS BATTERY LOW" (a unit with nothing on the pin showed it from a floating reading); nothing is
// refused for the battery any more (SMS, OTA, SD card install).
bool gprs_bat_low_known(float limit) {
  return gb_real_seen && gprs_bat_below(limit);
}

bool gprs_bat_slot_decide() {
  const float v = li_bat_val;
  // Real-looking: in range and its 10 samples agree (a pin with nothing on it jumps about). Slot
  // to slot it must also move slowly, as a real battery does: a jump starts the run again from here.
  if (v >= GPRS_BAT_REAL_FROM_V && v <= GPRS_BAT_REAL_TO_V && li_bat_spread <= GPRS_BAT_STEADY_V) {
    if (gb_real_run > 0 && fabsf(v - gb_run_last_v) > GPRS_BAT_STEP_V) gb_real_run = 0;
    gb_run_last_v = v;
    if (gb_real_run < 1000) gb_real_run++;
    if (gb_real_run >= GPRS_BAT_REAL_RUN && !gb_real_seen) {
      gb_real_seen = true;
      Preferences p;
      if (p.begin("gprs-bat", false)) { p.putBool("real", true); p.end(); }
      debugln("[PWR] GPRS battery reading is real (divider fitted): kept.");
    }
  } else {
    gb_real_run = 0;
  }

  gb_try_slot = false;
  if (!gprs_bat_below(GPRS_BAT_LOW_V)) {
    gb_low_slots = 0;
    return false;
  }
  if (gb_low_slots < 9999) gb_low_slots++;
  // The first low slot is a try too: after an install or SD update (a restart) the engineer sees data
  // in the first slot; also the first slot of a new day (unit not marked, see gprs_bat_slot_close).
  // v7.04: marked units too (a floating pin can earn the mark: such a unit never sent again).
  if (gb_low_slots == 1 || gb_low_slots % GPRS_BAT_TRY_EVERY == 0) {
    gb_try_slot = true;
    gb_try_day = gb_today();
    debugf("[PWR] GPRS battery reads %.2f V (%s): trying this slot.\n", v,
           gb_real_seen ? "divider marked fitted" : "never shown a real reading");
    return false;
  }
  return true;
}

void gprs_bat_slot_close(bool delivered) {
  if (!gb_try_slot) return;
  gb_try_slot = false;
  if (!delivered) {
    debugln("[PWR] Battery try delivered nothing: Survival Mode stays.");
    return;
  }
  if (gb_real_seen) {
    // v7.04: a marked unit: the slot and the backlog went; Survival Mode carries on (next try in 2 h)
    debugln("[PWR] Battery try delivered (divider marked fitted): Survival Mode carries on, next try in 2 h.");
    return;
  }
  gb_not_believed_day = gb_try_day;
  gb_low_slots = 0;
  Preferences p;
  if (p.begin("gprs-bat", false)) { p.putInt("nb_day", gb_not_believed_day); p.end(); }
  debugln("[PWR] Battery try delivered: the GPRS battery reading is not believed for today.");
}

// v6.56 H-4: one place that writes the backlog pointer. Caller holds fsMutex.
// Written to a temp file and renamed, so a power cut leaves the old or the new value.
void save_unsent_pointer_locked(long ptr) {
  if (ptr < 0) ptr = 0;
  unsent_pointer_count = (int)ptr;
  File fTmp = SPIFFS.open("/unsent_ptr.tmp", FILE_WRITE);
  if (!fTmp) {
    debugln("[SPIFFS] Pointer save failed (open tmp)");
    return;
  }
  // v7.06: an empty file (flash full) would read as 0 and send the whole backlog again: the old one stays
  const bool written = fTmp.print(ptr) > 0;
  fTmp.close();
  if (!written) {
    SPIFFS.remove("/unsent_ptr.tmp");
    debugln("[SPIFFS] Pointer save failed (write)");
    return;
  }
  SPIFFS.remove("/unsent_pointer.txt");
  if (!SPIFFS.rename("/unsent_ptr.tmp", "/unsent_pointer.txt")) {
    debugln("[SPIFFS] Pointer save failed (rename)");
  }
}

// v6.56 H-4: bytes cut from the front of /unsent.txt by pruneFile since boot. The sender
// notes it when it reads a record and, once the record has gone, moves its pointer back by
// whatever was cut meanwhile (the fsMutex is not held during the send).
volatile long backlog_cut_total = 0;

// v7.04: deletes every file in SPIFFS that keep() does not keep (keep gets the name with its leading
// '/'). Caller holds fsMutex. Names are collected first and deleted after the directory walk, in passes
// until nothing is left to delete: a file removed in the middle of a walk can make SPIFFS skip the next
// entry, so the wipes (DELETE DATA, ERASE_DATA, new station ID or resolution) used to leave files behind.
int spiffs_wipe_locked(bool (*keep)(const char *path)) {
  int removed = 0;
  for (int pass = 0; pass < 32; pass++) {
    char names[24][48];
    int cnt = 0;
    File root = SPIFFS.open("/");
    if (!root) break;
    for (File f = root.openNextFile(); f && cnt < 24; f = root.openNextFile()) {
      const char *n = f.name();
      snprintf(names[cnt], sizeof(names[cnt]), "%s%s", n[0] == '/' ? "" : "/", n);
      f.close();
      if (!keep(names[cnt])) cnt++;
    }
    root.close();
    if (cnt == 0) break;
    for (int i = 0; i < cnt; i++) {
      if (SPIFFS.remove(names[i])) removed++;
    }
    esp_task_wdt_reset();
  }
  return removed;
}

// The unit's identity and resolution, kept by every wipe
bool spiffs_keep_identity(const char *p) {
  return !strcmp(p, "/station.txt") || !strcmp(p, "/station.doc") || !strcmp(p, "/rf_fw.txt") ||
         !strcmp(p, "/rf_res.txt");
}

// v7.04: the whole backlog deleted (keypad CLEAR BACKLOG, DELETE DATA, a new station ID or resolution,
// SMS ERASE_DATA). Caller holds fsMutex. Counted as a cut of the whole file: a backlog send in progress
// then saves its pointer as 0, not its old place in the deleted file (records queued after the wipe sat
// below that stale pointer, were taken as sent, and the file was deleted with them).
void backlog_wipe_locked() {
  File f = SPIFFS.open("/unsent.txt", FILE_READ);
  if (f) {
    backlog_cut_total += (long)f.size();
    f.close();
  }
  SPIFFS.remove("/unsent.txt");
  SPIFFS.remove("/ftpunsent.txt");
  SPIFFS.remove("/unsent_pointer.txt");
  SPIFFS.remove("/unsent_ptr.tmp");
  unsent_pointer_count = 0;
  diag_backlog_total = 0;
}

// Moves the backlog pointer past a record that was read when backlog_cut_total was
// cut_at_fetch. Takes fsMutex.
void advance_backlog_pointer(long next_record_pos, long cut_at_fetch) {
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    debugln("[Backlog] Pointer not saved (fsMutex busy): the record may be sent again");
    return;
  }
  long ptr = next_record_pos - (backlog_cut_total - cut_at_fetch);
  save_unsent_pointer_locked(ptr < 0 ? 0 : ptr);
  xSemaphoreGive(fsMutex);
}

// v7.04: one record (a whole line, "\r\n" included) added to the end of the backlog. The caller
// holds fsMutex. True only when the whole line is in the file. Every place that queues a record
// marks it queued (last_unsent_sampleNo) only on true: a write that failed (file not opened, flash
// full) used to be marked all the same, so no later path queued it and the record never reached
// the server. A line cut by a full flash is joined to the next one; the sender takes the whole
// record at the end of such a line (v7.02), so only the cut one is lost.
bool backlog_append_locked(const char *line) {
  const size_t n = line ? strlen(line) : 0;
  if (n < 10) return false;
  if (!SPIFFS.exists("/unsent.txt")) {
    // v7.06: a new backlog starts at its beginning. Power lost between deleting the old backlog and its
    // pointer left the old place: the new records below it were taken as sent and deleted.
    SPIFFS.remove("/unsent_pointer.txt");
    SPIFFS.remove("/unsent_ptr.tmp");
    unsent_pointer_count = 0;
  } else {
    pruneFile("/unsent.txt", (size_t)BACKLOG_MAX_RECORDS * record_length, true);
  }
  File f = SPIFFS.open("/unsent.txt", FILE_APPEND);
  if (!f) {
    debugln("[Backlog] [ERR] /unsent.txt not opened: record not queued");
    return false;
  }
  const size_t w = f.print(line);
  f.close();
  if (w != n) {
    debugf("[Backlog] [ERR] Record cut (%u of %u bytes written, flash full?)\n", (unsigned)w, (unsigned)n);
    return false;
  }
  if (diag_backlog_total < 999999) diag_backlog_total++;
  return true;
}

// ---- v7.06 live mark
// The slot's record goes to the day file first and to the backlog only when its send has failed. A
// brownout, crash or power cut in between (the modem draws most just then) left it in the day file only:
// after the restart the slot counted as done, so the server never got it. The mark (NVS: survives a
// power cut) says which slot is written but not yet delivered or queued; the next slot that runs queues
// it. If the send had in fact got through, the server gets the same record twice, character for character.
// Value: day * 100 + slot, day as met_day_key (the day file's date). 0 or none: nothing waiting.
static uint64_t live_mark_read() {
  uint64_t v = 0;
  Preferences p;
  if (p.begin("livemark", true)) {
    v = p.getULong64("m", 0);
    p.end();
  }
  return v;
}
static void live_mark_write(uint64_t v) {
  Preferences p;
  if (!p.begin("livemark", false)) return;
  if (p.getULong64("m", 0) != v) p.putULong64("m", v);
  p.end();
}
// v7.07: set and clear under liveMarkMutex (scheduler sets, GPRS task clears: a clear that read the old mark
// could write 0 over the next slot's new one)
SemaphoreHandle_t liveMarkMutex = NULL;
void live_mark_set(uint32_t day, int slot) {
  const bool got = liveMarkMutex && xSemaphoreTake(liveMarkMutex, pdMS_TO_TICKS(2000)) == pdTRUE;
  live_mark_write((uint64_t)day * 100u + (unsigned)slot);
  if (got) xSemaphoreGive(liveMarkMutex);
}
// slot: the one delivered or queued. Another slot's mark stays (a send that ran on into the next slot).
void live_mark_clear(int slot) {
  if (!liveMarkMutex || xSemaphoreTake(liveMarkMutex, pdMS_TO_TICKS(2000)) != pdTRUE) return; // the mark stays: queued again at worst (same record)
  const uint64_t v = live_mark_read();
  if (v != 0 && (int)(v % 100u) == slot) live_mark_write(0);
  xSemaphoreGive(liveMarkMutex);
}
// Start of a slot (day, slot), before anything is written. Takes fsMutex.
void live_mark_recover(uint32_t day, int slot) {
  const uint64_t v = live_mark_read();
  if (v == 0) return;
  const uint32_t mday = (uint32_t)(v / 100u);
  const int mslot = (int)(v % 100u);
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) return; // the mark stays if nothing replaces it
  char path[40], buf[256];
  snprintf(path, sizeof(path), "/%s_%08lu.txt", station_name, (unsigned long)mday);
  bool found = false, queued = false;
  File f = SPIFFS.open(path, FILE_READ);
  if (f) {
    const size_t fs = f.size(), ra = 3 * (size_t)record_length;
    const size_t off = fs > ra ? fs - ra : 0;
    f.seek(off);
    const int n = f.readBytes(buf, sizeof(buf) - 3);
    buf[n > 0 ? n : 0] = '\0';
    f.close();
    found = pick_last_record(buf, off == 0, RECORD_COMMAS) && atoi(buf) == mslot;
  }
  if (found) {
    trim_whitespace(buf);
    strcat(buf, "\r\n");
    queued = backlog_append_locked(buf);
    if (queued && mday == day && mslot == slot) last_unsent_sampleNo = slot;
    debugf("[STORE] Slot %d was written but its send was cut off: %s.\n", mslot, queued ? "queued" : "NOT queued");
  }
  xSemaphoreGive(fsMutex);
  if (queued || !found) live_mark_write(0);
}
// ---- end of v7.06 live mark

// v7.06: a wipe (ERASE_DATA, DELETE DATA, new resolution) is followed by a restart, and nothing was left to say that
// this slot was recorded and sent already: it was recorded once more with the counters at 0 and sent, so the server
// got the slot twice with different rain (seen on a unit, 17 Dec 2026). The slot done is noted in NVS across that
// restart; used once. Value: clock date * 100 + slot.
static uint64_t clock_slot_now(int *slot) {
  portENTER_CRITICAL(&rtcTimeMux);
  const int hr = current_hour, mi = current_min, d = current_day, mo = current_month, y = current_year;
  portEXIT_CRITICAL(&rtcTimeMux);
  *slot = (hr * SAMPLES_PER_HOUR + mi / MINUTES_PER_SAMPLE + MIDNIGHT_SAMPLE_NO + 1) % (MAX_SAMPLE_NO + 1);
  return (uint64_t)((uint32_t)y * 10000u + (uint32_t)mo * 100u + (uint32_t)d) * 100u + (unsigned)*slot;
}
void slot_done_save() {
  int slot = 0;
  const uint64_t v = clock_slot_now(&slot);
  if (slot != last_processed_sample_idx) return;   // not recorded yet: it still has to be
  Preferences p;
  if (!p.begin("livemark", false)) return;
  p.putULong64("done", v);
  p.end();
}
bool slot_done_check(uint32_t ymd, int slot) {
  uint64_t v = 0;
  Preferences p;
  if (p.begin("livemark", true)) {
    v = p.getULong64("done", 0);
    p.end();
  }
  if (v == 0) return false;
  if (p.begin("livemark", false)) {
    p.remove("done");
    p.end();
  }
  return v == (uint64_t)ymd * 100u + (unsigned)slot;
}

// v7.04: a backlog record the server keeps refusing is moved to /rejected.txt (kept on the unit,
// readable from the web page's file list) and the pointer goes past it, both under one fsMutex
// hold. The file is kept to two parts of BACKLOG_REJECTED_MAX_BYTES (/rejected.txt and
// /rejected_old.txt). False if fsMutex was busy: the caller stops the loop (the record is not lost
// and is read again next slot).
bool backlog_set_aside(const char *rec, long next_record_pos, long cut_at_fetch) {
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) != pdTRUE) {
    debugln("[Backlog] fsMutex busy: refused record left in the queue for the next slot");
    return false;
  }
  File old = SPIFFS.open("/rejected.txt", FILE_READ);
  const size_t sz = old ? old.size() : 0;
  if (old) old.close();
  if (sz >= BACKLOG_REJECTED_MAX_BYTES) {
    SPIFFS.remove("/rejected_old.txt");
    SPIFFS.rename("/rejected.txt", "/rejected_old.txt");
  }
  File f = SPIFFS.open("/rejected.txt", FILE_APPEND);
  if (f) {
    f.print(rec);
    f.print("\r\n");
    f.close();
  } else {
    debugln("[Backlog] [ERR] /rejected.txt not opened: refused record dropped from the queue only");
  }
  long ptr = next_record_pos - (backlog_cut_total - cut_at_fetch);
  save_unsent_pointer_locked(ptr < 0 ? 0 : ptr);
  xSemaphoreGive(fsMutex);
  return true;
}

// v6.56 H-4: the saved backlog pointer (0 if none). Caller holds fsMutex.
long load_unsent_pointer_locked() {
  const char *names[] = {"/unsent_pointer.txt", "/unsent_ptr.tmp"};
  for (int i = 0; i < 2; i++) {
    File f = SPIFFS.open(names[i], FILE_READ);
    if (!f) continue;
    char buf[16] = {0};
    int r = read_line_to_buf(f, buf, sizeof(buf));
    f.close();
    if (r > 0) return atol(buf);
  }
  return 0;
}

// Trims a backlog file that has grown past 'limit' bytes.
// v6.56 H-4: for /unsent.txt the records already sent (before the pointer) go first, and
// unsent ones only if the file would still be over half the limit. The pointer is moved
// with the data (it was left pointing into the old file, so records were skipped or sent
// twice). fsMutex is held from start to end: it used to be released between the delete and
// the rename, and a record appended in that gap made the rename fail and lost the backlog.
void pruneFile(const char *path, size_t limit, bool alreadyLocked) {
  if (!alreadyLocked && xSemaphoreTake(fsMutex, pdMS_TO_TICKS(15000)) != pdTRUE) {
    debugln("[SPIFFS] pruneFile Mutex Timeout: skipping.");
    return;
  }

  char tmp_path[48];
  snprintf(tmp_path, sizeof(tmp_path), "%s.ptr", path);

  // A trim cut short by a power loss: the trimmed copy is complete only if the original is gone
  if (!SPIFFS.exists(path) && SPIFFS.exists(tmp_path)) {
    debugf1("[SPIFFS] pruneFile: path %s missing, recovering from %s\n", path, tmp_path);
    SPIFFS.rename(tmp_path, path);
  }

  File f = SPIFFS.open(path, FILE_READ);
  if (!f) {
    if (!alreadyLocked) xSemaphoreGive(fsMutex);
    return;
  }

  const size_t current_size = f.size();
  if (current_size < limit) {
    f.close();
    if (!alreadyLocked) xSemaphoreGive(fsMutex);
    return;
  }

  const bool is_backlog = (strcmp(path, "/unsent.txt") == 0);
  long ptr = is_backlog ? load_unsent_pointer_locked() : 0;
  if (ptr < 0 || (size_t)ptr > current_size) ptr = 0;

  const size_t keep_size = limit / 2;
  size_t cut = (current_size > keep_size) ? current_size - keep_size : 0;
  if (is_backlog && (size_t)ptr > cut) {
    cut = (size_t)ptr;      // Only sent records go: everything from the pointer on is kept
  }
  f.seek(cut);
  if (cut != (size_t)ptr) {
    // Cut inside the unsent part: start at the next whole record
    int c;
    while ((c = f.read()) >= 0 && c != '\n') {
    }
  }
  const size_t kept_from = f.position();
  const long dropped_unsent = (is_backlog && (long)kept_from > ptr) ? (long)kept_from - ptr : 0;
  debugf3("[SPIFFS] Pruning %s: %d bytes, keeping from %d\n", path, (int)current_size, (int)kept_from);
  if (dropped_unsent > 0) {
    debugf1("[SPIFFS] Backlog full: %ld bytes of the oldest UNSENT records dropped\n", dropped_unsent);
  }

  File tmp = SPIFFS.open(tmp_path, FILE_WRITE);
  if (!tmp) {
    f.close();
    debugln("[SPIFFS] pruneFile: no room for the trimmed copy: file left as it is");
    if (!alreadyLocked) xSemaphoreGive(fsMutex);
    return;
  }
  uint8_t buf[512];
  bool ok = true;
  while (f.available()) {
    int n = f.read(buf, sizeof(buf));
    if (n <= 0) break;
    if (tmp.write(buf, n) != (size_t)n) {
      ok = false;
      break;
    }
    esp_task_wdt_reset();
  }
  tmp.close();
  f.close();

  if (!ok) {
    // The copy is short (flash full): keep the original, drop the copy
    debugln("[SPIFFS] pruneFile: copy failed: file left as it is");
    SPIFFS.remove(tmp_path);
  } else {
    SPIFFS.remove(path);
    if (!SPIFFS.rename(tmp_path, path)) {
      debugf1("[SPIFFS] pruneFile: rename failed for %s (recovered at the next trim/boot)\n", path);
    } else if (is_backlog) {
      backlog_cut_total += (long)kept_from;
      save_unsent_pointer_locked(0);   // Everything before the pointer was cut: it now starts at 0
    }
  }

  if (!alreadyLocked) xSemaphoreGive(fsMutex);
}

bool is_physical_button_pressed() {
#if USE_NUVOTON_UI == 1
  if (millis() - last_nuvoton_power_off_time < 1000) {
    return false; // ignore transient spikes during Nuvoton power discharge
  }
  // If Nuvoton is powered ON (GPIO 32 HIGH), direct digitalRead works cleanly
  if (digitalRead(32) == HIGH) {
    return (digitalRead(27) == LOW);
  }
  // When Nuvoton is unpowered, its ESD diode clamps GPIO27 to ~0.7V.
  // The ESP32 12-bit ADC reads 0V as 0 and 3.3V as 4095.
  // 0.7V translates to around 868.
  // When the physical button is pressed, it connects GPIO27 directly to GND (0V / ADC < 200).
  int val = 4095;
  if (!wifi_active) {
    rtc_gpio_init(GPIO_NUM_27);
    rtc_gpio_set_direction(GPIO_NUM_27, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_en(GPIO_NUM_27);
    rtc_gpio_pulldown_dis(GPIO_NUM_27);

    if (adc2_get_raw(ADC2_CHANNEL_7, ADC_WIDTH_BIT_12, &val) != ESP_OK) {
      val = (digitalRead(27) == LOW) ? 0 : 4095; // Fallback to digitalRead on ADC2 contention
    }

    rtc_gpio_deinit(GPIO_NUM_27);
    pinMode(27, INPUT_PULLUP);
  } else {
    val = (digitalRead(27) == LOW) ? 0 : 4095;
  }
  return (val < 200);
#else
  return (digitalRead(27) == LOW);
#endif
}
