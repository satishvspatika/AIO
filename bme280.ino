#include <Adafruit_BME280.h>

Adafruit_BME280 bme;
BME_Type bmeType = BME_UNKNOWN;

bool initBME() {
  bool success = false;
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
    debugln("[BME] Testing I2C address 0x77...");
    success = bme.begin(0x77);
    if (!success) {
      debugln("[BME] 0x77 failed. Testing I2C address 0x76...");
      success = bme.begin(0x76);
    }

    if (success) {
      bmeType = BME_280;
      debugln("[BME] Init: SUCCESS! BME280 Found.");
      // Forced mode for low-power weather monitoring (sensor sleeps after
      // reading)
      bme.setSampling(
          Adafruit_BME280::MODE_FORCED,
          Adafruit_BME280::SAMPLING_X1, // Temp: 1x is enough for weather
          Adafruit_BME280::SAMPLING_X1, // Pressure: 1x is enough
          Adafruit_BME280::SAMPLING_X1, // Humidity
          Adafruit_BME280::FILTER_OFF); // Faster response, less processing
    } else {
      // Diagnostic check
      debugln("[BME] Init: SENSOR NOT FOUND!");
    }
    xSemaphoreGive(i2cMutex);
  }
  return success;
}

void bmeTask(void *pvParameters) {
  debugln("[BME] Task Started");
  esp_task_wdt_add(NULL);

  bool bme_status = (bmeType != BME_UNKNOWN);
  if (!bme_status) {
    bme_status = initBME();
  }

  for (;;) {

    if (bmeType != BME_UNKNOWN) {
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) ==
          pdTRUE) {

        // Trigger measurement (Forced Mode)
        bme.takeForcedMeasurement();
        vTaskDelay(20 / portTICK_PERIOD_MS); // Allow BME280 ADC conversion to complete

        float pres_raw = bme.readPressure(); // Read pressure in Pascals
        static int bad_reads = 0;   // v7.07: in a row

        // Valid terrestrial pressure range: 700.0 hPa (70000 Pa) to 1150.0 hPa (115000 Pa)
        if (!isnan(pres_raw) && pres_raw >= 70000.0 && pres_raw <= 115000.0) {
          // v5.70: H-1 Pressure Over-Sampling (5-sample Median Filter)
          RTC_DATA_ATTR static float p_buf[5];
          RTC_DATA_ATTR static int p_idx = 0;
          RTC_DATA_ATTR static bool p_init = false;

          if (!p_init || p_buf[0] < 70000.0 || p_buf[0] > 115000.0) { 
            for(int i=0; i<5; i++) p_buf[i] = pres_raw;
            p_init = true;
          }
          p_buf[p_idx] = pres_raw;
          p_idx = (p_idx + 1) % 5;

          // Inline Median Sort
          float s[5]; memcpy(s, p_buf, sizeof(s));
          for(int i=0; i<4; i++) for(int j=0; j<4-i; j++) 
            if(s[j]>s[j+1]) { float t=s[j]; s[j]=s[j+1]; s[j+1]=t; }
          float pres_pa = s[2];
          bad_reads = 0;

          pressure = pres_pa / 100.0; // Raw Station Pressure in hPa

          // Calculate Sea Level Pressure using configurable station altitude
          // Formula: P_sl = P_st / pow(1.0 - (h / 44330.769), 5.255)
          float factor = 1.0 - (station_altitude_m / SEALEVEL_CALC_FACTOR);
          sea_level_pressure = pressure / pow(factor, 5.255);

          // UI String: Show Station Pressure and Sea Level Pressure
          snprintf(pres_str, sizeof(pres_str), "%.2f|%.2f", pressure,
                   sea_level_pressure);
        } else {
          if (!isnan(pres_raw)) debugf1("[BME] [WARN] Glitched pressure reading ignored: %.2f hPa\n", pres_raw / 100.0);
          // v7.07: 6 bad readings in a row (30 s): the sensor is gone (unplugged after the start), so the record
          // gets the missing-value mark, not the last good pressure for ever
          if (++bad_reads >= 6 && pressure != 0.0f) {
            debugln("[BME] [WARN] No valid pressure for 30 s: reported as missing.");
            pressure = 0.0;
            sea_level_pressure = 0.0;
            strcpy(pres_str, "NA");
          }
        }
        xSemaphoreGive(i2cMutex);
      } else {
        debugln("[BME] I2C Mutex Timeout - Attempting bus recovery...");
        recoverI2CBus(false);
      }
    } else {
      // SENSOR MISSING: enforce 0.0 and NA
      pressure = 0.0;
      sea_level_pressure = 0.0;
      strcpy(pres_str, "NA");

      // #9: Give up after 10 failed retries (~10 minutes)
      static int bme_retry_count = 0;
      static uint32_t lastBmeRetry = 0;
      if (bme_retry_count < 10) {
        if (millis() - lastBmeRetry > 60000) {
          lastBmeRetry = millis();
          bme_retry_count++;
          debugf1("[BME] Retry attempt %d/10...\n", bme_retry_count);
          initBME();
        }
      } else {
        // Permanent failure — only log once
        static bool bme_give_up_logged = false;
        if (!bme_give_up_logged) {
          debugln("[BME] Sensor permanently unavailable after 10 retries. "
                  "Stopping.");
          bme_give_up_logged = true;
        }
      }
    }

    esp_task_wdt_reset();
    vTaskDelay(5000 / portTICK_PERIOD_MS);
  }
}
