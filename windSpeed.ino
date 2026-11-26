#define INST_DURATION_SEC 5
#define BUFFER_SIZE 6

void windSpeed(void *pvParameters) {
  esp_task_wdt_add(NULL);
  uint16_t pulseBuffer[BUFFER_SIZE];
  int bufferIndex = 0;

  // READ WIND SPEED TWS & TWS-RF & TWSRP
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  // v6.09: Load previous average from RTC memory instead of SPIFFS to prevent flash wear
  snprintf(prevWindSpeedAvg_str, sizeof(prevWindSpeedAvg_str), "%.1f", rtc_prev_wind_speed_avg);
  debugf("[RTC] Loaded Prev Wind Speed Avg: %s\n", prevWindSpeedAvg_str);
#endif

  strcpy(windSpeedInst_str, "00.00");
  if (!ws_ok) {
    strcpy(windSpeedInst_str, "NA");
    strcpy(prevWindSpeedAvg_str, "NA");
  }

  // v7.78: Stabilization protocol. Ignore first 5s of boot noise.
  vTaskDelay(5000 / portTICK_PERIOD_MS);

  // v5.50 FIX: Do NOT re-anchor last_raw_wind_count here.
  // It is set correctly in setup() to either:
  //   (a) wind_count.val when the kept anchors are not valid (v7.02: power-on, new image), or
  //   (b) the saved RTC value on deep sleep wakeup (preserves sleep pulses).
  // Re-anchoring here would erase all ULP pulses counted during deep sleep.
  // Only seed the circular buffer to the current hardware value.
  uint16_t initial_count = wind_count.val;
  for (int i = 0; i < BUFFER_SIZE; i++) {
    pulseBuffer[i] = initial_count;
  }

  for (;;) {
    esp_task_wdt_reset();


    // 32-Bit Accumulation (Handles ULP 16-bit wraps safely)
    // v6.56 M-4: read, difference and anchor update in one critical section. The
    // scheduler does the same thing at the slot; done in two steps (difference outside
    // the lock) the same pulses could be counted by both and the anchor moved back.
    uint16_t current_count, raw_delta;
    portENTER_CRITICAL(&windMux);
    current_count = wind_count.val;
    raw_delta = (uint16_t)(current_count - last_raw_wind_count); // 16-bit wrap safe
    last_raw_wind_count = current_count;
    portEXIT_CRITICAL(&windMux);
    
    // v5.90 Bounce Gate: Compute the implied speed for this 1-second raw_delta.
    // If delta exceeds physical limits (MAX_ACCEL_MS2), cap it to prevent phantom spikes.
    const float MAX_ACCEL_MS2 = 25.0f;
    if (cur_wind_speed > 0.5f) {
      float implied_1s = WS_CALIBRATION_FACTOR * ((float)raw_delta / (float)WIND_TEETH_COUNT);
      if (implied_1s > (cur_wind_speed + MAX_ACCEL_MS2)) {
        raw_delta = (uint16_t)((cur_wind_speed + MAX_ACCEL_MS2) / WS_CALIBRATION_FACTOR * (float)WIND_TEETH_COUNT);
      }
    }

    // v5.65 Fix: Atomic protection for 32-bit counter shared with scheduler task
    portENTER_CRITICAL(&windMux);
    total_wind_pulses_32 += raw_delta;
    portEXIT_CRITICAL(&windMux);

    // Store current count in buffer for INSTANTANEOUS calculation
    pulseBuffer[bufferIndex] = current_count;

    // Get count from X seconds ago (circularly)
    int oldestIndex = (bufferIndex + 1) % BUFFER_SIZE;
    uint16_t older_count = pulseBuffer[oldestIndex];

    // Calculate delta using the 5-second window
    float delta = (current_count >= older_count)
                      ? (float)(current_count - older_count)
                      : (float)(65536 + current_count - older_count);

    if (delta > 0) {
      // average pulses per second over the 5-second window
      // (Using 1 pulse per revolution logic, dividing by teeth count is incorrect)
      float avgPulsesPerSec = delta / (float)INST_DURATION_SEC;
      // v5.96: Use parameterized teeth count from user_config.h
      cur_wind_speed = WS_CALIBRATION_FACTOR * (avgPulsesPerSec / WIND_TEETH_COUNT);

      // Filter spikes
      if (cur_wind_speed > 35.0)
        cur_wind_speed = 0.0;
      if (cur_wind_speed < 0)
        cur_wind_speed = 0;

      snprintf(windSpeedInst_str, sizeof(windSpeedInst_str), "%.2f",
               cur_wind_speed);
      
      // R-4 Fix: Protect struct writes to prevent cross-core tearing
      portENTER_CRITICAL(&sensorDataMux);
      latestSensorData.windSpeed = cur_wind_speed;
      portEXIT_CRITICAL(&sensorDataMux);
    } else {
      cur_wind_speed = 0;
      snprintf(windSpeedInst_str, sizeof(windSpeedInst_str), "00.00");
      
      portENTER_CRITICAL(&sensorDataMux);
      latestSensorData.windSpeed = 0;
      portEXIT_CRITICAL(&sensorDataMux);
    }

    // #3 FIX: Single consolidated guard - if sensor is marked failed, override
    if (!ws_ok) {
      strcpy(windSpeedInst_str, "NA");
      strcpy(prevWindSpeedAvg_str, "NA");
      
      portENTER_CRITICAL(&sensorDataMux);
      latestSensorData.windSpeed = 0;
      portEXIT_CRITICAL(&sensorDataMux);
    }

    // Move to next buffer slot
    bufferIndex = (bufferIndex + 1) % BUFFER_SIZE;

    vTaskDelay(1000 / portTICK_PERIOD_MS); // Sample every 1 second
  }
}
