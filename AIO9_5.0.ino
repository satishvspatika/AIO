/*
 * Copyright ©2025 SPATIKA INFORMATION TECHNOLOGIES PVT LTD. All rights reserved
 * Unauthorized use or distribution of this firmware is strictly prohibited and
 * may result in legal action
 */

/*
 * MAJOR ARCHITECTURAL CHANGES (v5.0 vs v3.0):
 * 1. Manual ULP Memory Map: Explicit word offsets (Word 512+) for reliable
 * ULP/CPU sharing.
 * 2. Persistent Scheduler State: State variables (last_processed_idx) in RTC
 * RAM to survive manual wakes.
 * 3. High-Precision Rainfall: All logs and payloads use 2-decimal precision
 * (0.25mm resolution) while maintaining width.
 * 4. Decoupled RF Resolution: Factory Defaults separated from User Settings to
 * prevent resolution reset on reboot.
 * 5. Watchdog & I2C Robustness: WDT integration for all tasks and I2C
 * Mutex/Timeout for sensor bus stability.
 * 6. ULP Autorun: ULP re-loaded and started on every boot (including WDT
 * resets) for continuous counting.
 * 7. Unified Snapshot Logic: Standardized interval processing across RF, TWS,
 * and TWS-RF systems.
 */

#include "globals.h"
// v5.78 BUILD SIGNATURE: 0xDEADBEEF (Hardening Revision A)
#include <driver/adc.h>
#include <rom/rtc.h>
#include <esp_flash.h>
#include "esp_ota_ops.h"   // v6.63: esp_app_get_description(), esp_ota_get_partition_description()


int wired = 1; // Integrated is 1 or Standalone LCD module is 0
const int chipSelect = SS;
bool ws_ok = true;
volatile bool wd_ok = true; // WD sensor wired on all KSNDMC_TWS field units

TaskHandle_t scheduler_h;
TaskHandle_t gprs_h; // http,sms,ftp,dota
volatile bool primary_data_delivered = false;
RTC_DATA_ATTR volatile bool skip_primary_http = false; // v5.50: Survive warm resets (volatile Fix)
volatile bool sleep_sequence_active = false; // v5.77: Sleep Gate signal
RTC_DATA_ATTR int rtc_daily_sync_count = 0; // v5.77: Daily sync retry cap
volatile bool force_delete_data = false;     // VARSHA ERASE_DATA (sms_remote.ino)

// --- v5.81 DEFINITIVE SYMBOL SEAL ---
int send_at_cmd_data(char *payload, bool robust);

// v5.83 Fix: Consensus System State (Standardized sizes & proper init)
volatile bool bearer_recovery_active = false;
volatile bool gprs_active = false; 
volatile uint32_t last_activity_time = 0; 
char last_fw_ver[32] = {0}; 
// v7.01: the unit name as firmware up to 6.64 writes it in /firmware.doc: the product code before the first
// '-' ends in '9' there ("TRG9", "TWS9", "TWSRF9", "TWSRP9"); 7.01 calls them "TRGE", "TWSE"... (E: ESP32).
// firmware.doc keeps the old form, and both sides are compared in it, so neither 6.64 -> 7.01 nor going back
// to 6.64 is taken for a station type change (the CROSS-FLASH wipe of the records). "TRG8" is not changed.
static void unit_doc_name(const char *v, char *out, size_t n) {
  snprintf(out, n, "%s", v);
  char *dash = strchr(out, '-');
  if (dash && dash - out >= 4 && dash[-1] == 'E') dash[-1] = '9';
}
char chip_id[13] = "";

// v5.66: Core System State (Moved from globals.h)
volatile int sync_mode = eSyncModeInitial;
volatile int gprs_mode = eGprsInitial;
volatile int data_mode = eCurrentData;
volatile int sampleNo = 0;
int rf_cls_dd = 0, rf_cls_mm = 0, rf_cls_yy = 0;
int rf_cls_ram_dd = 0, rf_cls_ram_mm = 0, rf_cls_ram_yy = 0;
int time_to_sleep = 0;

// v5.66: Global String Buffers (Moved from globals.h)
char cur_file[32] = "";
char unsent_file[32] = "";
char new_file[32] = "";
char temp_file[50] = "";
char station_name[16] = "";
char calib_state[5] = "";
char calib_text[40] = "";
char calib_content[16] = "";
char ftpunsent_file[50] = "";
char ftpdaily_file[50] = "";

// v5.66: GPRS Counters (Moved from globals.h)
int http_no = 0, msg_sent = 0;
RTC_DATA_ATTR int server_mode = 0; // 0: Server 1 Only, 1: Server 2 Only, 2: Dual Broadcast
RTC_DATA_ATTR int primary_http_no = 0;
struct http_params secondaryServer = {SERVER2_DOMAIN, SERVER2_IP, SERVER2_PATH, SERVER2_PORT, SERVER2_KEY, "json"};
int rssiIndex = 0, rssiEndIndex = 0, registration = 0;
volatile int retries = 0;               // cross-task: written by GPRS, read by scheduler
volatile int unsent_count = 0, success_count = 0; // cross-task shared counters
volatile int s = 0, fileSize = 0;       // cross-task file-size helpers
int delay_val = 10000; // Default delay before starting GPRS(Moved from globals.h)

// v5.66: System & Power Variables (Moved from globals.h)
char UNIT_VER[32] = ""; // v5.83 Fix: Standardized to [32]
char NETWORK[15] = ""; 
char STATION_TYPE[10] = "";
char universalNumber[20] = "";
char battery[10] = "0.0";
char solar_sense[10] = "0.0";
float solar_val = 0.0, solar = 0.0;
float li_bat = 0.0, li_bat_val = 0.0;
float bat_3v3_val = 0.0;
float ref_volt_val = 0.0;
#if USE_NUVOTON_UI == 1
char sys_status[17] = "BOOTING";
RTC_DATA_ATTR float last_cal_factor = 1.0;

void set_sys_status(const char *status) {
  snprintf(sys_status, sizeof(sys_status), "%-16s", status);
#if DEBUG == 1
  Serial.printf("[STATUS] %s\n", status);
#endif
}
#endif
char httpPostRequest[256] = "";
char httpContent[12] = "";
char append_text[160] = "";
char store_text[160] = "";
char ftpappend_text[160] = "";
char ftp_station[16] = "";
SensorData latestSensorData; // Global sensor data anchor

// v5.66: Remaining Hoisted Definitions (System State Restoration)
char *startptr = NULL;
int send_status = 0;
bool valid_dt = false, valid_time = false;
size_t len = 0;
char last_logged[17] = ""; // v6.56: 16 chars "YYYY-MM-DD,HH:MM" + NUL (was 16, cut the last digit)
char http_data[350] = ""; 
char sample_cum_rf[10], sample_inst_rf[10], sample_temp[10], sample_hum[10],
    sample_avgWS[10], sample_WD[10], sample_bat[10], ftpsample_avgWS[10],
    ftpsample_cum_rf[10];
char ht_data[80] = ""; 
 // v5.75: apn_str and carrier relocated to block below with 32-char expansion
 
 char reg_status[16] = "";
char modem_response_buf[2048] = {0}; // v6.0 Fixed Modem Response Buffer
char gprs_payload[2048] = {0};       // v6.0 Transmission Payload Buffer (Standardized v5.82 (Golden Master))
int gprs_payload_len = 0;
char *reg_status_ptr = NULL;
char reg_val[3] = "";
char rssi_resp[10] = "";
uint8_t rssi_val = 0;
char date_now[11] = "";
char time_now[6] = "";
int ULP_WAKEUP_TC = WIND_SAMPLING_US;
float rf_value = 0, current_rf_value = 0, calib_rf_float = 0;
int rf_res_edit_state = 0;
char cum_rf[10], inst_rf[10], inst_temp[10], avg_cum_rf[10];
char ftpcum_rf[10];
float avg_cumRF = 0, new_current_cumRF = 0, new_current_instRF = 0;
RTC_DATA_ATTR volatile float temperature = 0, humidity = 0, pressure = 0;
volatile float windSpCount = 0, cur_wind_speed = 0;
RTC_DATA_ATTR float cur_avg_wind_speed = 0.0;
RTC_DATA_ATTR volatile int windDir = 0;               // written by windDirection task, read by scheduler
float sea_level_pressure = 0;
char inst_hum[10], avg_wind_speed[10], inst_wd[10];
int pcb_clear_state = 0;
char signature[20] = "";
int temp_count_rf = 0, calib_count_rf = 0, calib_flag = 0;
char rf_str[10], calib_rf[10], temp_str[16], hum_str[16], windSpeedInst_str[16],
    prevWindSpeedAvg_str[7], windDir_str[16];

// v5.66: Final ODR Hoist Block
char UNIT[15] = UNIT_CFG; 
float station_altitude_m = 0.0;
int record_length = 0;
volatile bool gprs_pdp_ready = false;
float temp_crf, temp_instrf, temp_bat, temp_temp, temp_hum, temp_avg_ws, temp_press;
int temp_dir = 0;
int temp_sampleNo = 0, temp_day = 0, temp_month = 0, temp_year = 0, temp_hr = 0, temp_min = 0, temp_sig = 0;
int unsent_pointer_count = 0;
char present_topRow[17] = "";
char present_bottomRow[17] = "";

// Definitions of global objects (v5.65 Extern Pass)
HardwareSerial SerialSIT(2);
#if USE_NUVOTON_UI == 1
NuvotonLCD lcd;
#else
#ifndef LCD_I2C_ADDR
#define LCD_I2C_ADDR 0x27
#endif
LiquidCrystal_I2C lcd(LCD_I2C_ADDR, 16, 2);
#endif
SemaphoreHandle_t i2cMutex = NULL;
SemaphoreHandle_t serialMutex = NULL;
SemaphoreHandle_t modemMutex = NULL;
SemaphoreHandle_t fsMutex = NULL;
RTC_DS1307 rtc;
DRAM_ATTR portMUX_TYPE timerMux0 = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE timerMux1 = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE timerMux2 = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE windMux = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE rtcTimeMux = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE syncMux = portMUX_INITIALIZER_UNLOCKED;
DRAM_ATTR portMUX_TYPE sensorDataMux = portMUX_INITIALIZER_UNLOCKED;

volatile char show_now = 0;
TaskHandle_t bmeTask_h;
TaskHandle_t windSpeed_h;
TaskHandle_t windDirection_h;
TaskHandle_t rtcRead_h;
#if ENABLE_WEBSERVER == 1
TaskHandle_t webServer_h;
#endif

void IRAM_ATTR ext0_isr() {
  portENTER_CRITICAL_ISR(&timerMux0);
  wakeup_reason_is = ext0;
  portEXIT_CRITICAL_ISR(&timerMux0);
}

// v7.93: This is a reserved block for ULP code.
// It is placed here to prevent newly recovered counts from being wiped by the first-boot
// day-change. Tracking variables like last_processed_sample_idx and
// fresh_boot_check_done are now in globals.h (RTC_DATA_ATTR) for
// persistence.
RTC_DATA_ATTR uint8_t ulp_code_reserve[2092] = {0}; // Moved from globals.h (Bug#3 Fix)

// --- Global Variable Definitions (v5.65 ODR Fix) ---
bool webServerStarted = false;
volatile bool wifi_active = false;
unsigned long last_wifi_activity_time = 0;
volatile bool timeSyncRequired = true; // v5.83 Fix: Restored logic-trigger
volatile bool httpInitiated = false;
volatile bool schedulerBusy = false;
volatile bool gprs_started = false;    // v5.83: Relocated here to consolidate
volatile bool ota_writing_active = false;
volatile bool health_in_progress = false; // v5.82 (Golden Master): Restored missing gate
int ota_fail_count = 0;
char ota_fail_reason[48] = "NONE";
TaskHandle_t lcdkeypad_h; // v5.82 (Golden Master): Restored handles
TaskHandle_t tempHum_h;
// --- End Global Definitions ---

// --- RTC Persistent Definitions (v5.65 ODR Fix) ---
RTC_DATA_ATTR double lati = 0.0, longi = 0.0;
RTC_DATA_ATTR double gps_latitude = 0.0, gps_longitude = 0.0;
RTC_DATA_ATTR int gps_fix_dd = 0, gps_fix_mm = 0, gps_fix_yy = 0;
RTC_DATA_ATTR char apn_str[32] = ""; // v5.75: Expanded from 20 to 32 (M-03 fix)
RTC_DATA_ATTR char carrier[32] = ""; // v5.75: Expanded from 20 to 32 (M-03 fix)
RTC_DATA_ATTR char sim_number[20] = "NA";
RTC_DATA_ATTR char sim_msisdn[25] = "NA";
RTC_DATA_ATTR char cached_iccid[25] = "";
RTC_DATA_ATTR bool isLTE = false;
RTC_DATA_ATTR bool live_post_muted = false;
RTC_DATA_ATTR float prev_15min_temp = INITIAL_PREV_TEMP;
RTC_DATA_ATTR float prev_15min_hum = INITIAL_PREV_HUM;
RTC_DATA_ATTR float prev_15min_ws = 0.0;
RTC_DATA_ATTR int temp_same_count = 0;
RTC_DATA_ATTR int hum_same_count = 0;
RTC_DATA_ATTR int diag_reg_time_total = 0;
RTC_DATA_ATTR int diag_backlog_total = 0;
RTC_DATA_ATTR int diag_backlog_total_prev = 0;
RTC_DATA_ATTR int diag_reg_count = 0;
RTC_DATA_ATTR int diag_reg_worst = 0;
RTC_DATA_ATTR int diag_gprs_fails = 0;
RTC_DATA_ATTR int diag_modem_mutex_fails = 0;
RTC_DATA_ATTR int diag_last_reset_reason = 0;
RTC_DATA_ATTR bool diag_rtc_battery_ok = true;
RTC_DATA_ATTR int diag_consecutive_reg_fails = 0;
RTC_DATA_ATTR int diag_stored_apn_fails = 0;
RTC_DATA_ATTR int diag_consecutive_sim_fails = 0;

RTC_DATA_ATTR int diag_ws_same_count = 0;
RTC_DATA_ATTR bool diag_temp_cv = false;
RTC_DATA_ATTR bool diag_hum_cv = false;
RTC_DATA_ATTR bool diag_ws_cv = false;
RTC_DATA_ATTR bool diag_temp_erv = false;
RTC_DATA_ATTR bool diag_hum_erv = false;
RTC_DATA_ATTR bool diag_ws_erv = false;
RTC_DATA_ATTR bool diag_temp_erz = false;
RTC_DATA_ATTR bool diag_hum_erz = false;
RTC_DATA_ATTR bool diag_rain_jump = false;
RTC_DATA_ATTR float diag_last_rf_val = 0;
RTC_DATA_ATTR bool diag_rain_calc_invalid = false;
RTC_DATA_ATTR bool diag_rain_reset = false;
RTC_DATA_ATTR bool diag_wd_fail = false;
RTC_DATA_ATTR int diag_consecutive_http_fails = 0;
RTC_DATA_ATTR int last_ftp_unsent_sampleNo = -1; // v5.77: Persistent FTP Dedup
RTC_DATA_ATTR int diag_daily_http_fails = 0;
RTC_DATA_ATTR int diag_http_present_fails = 0;
RTC_DATA_ATTR int diag_http_cum_fails = 0;
RTC_DATA_ATTR int diag_cum_fail_reset_month = -1;
RTC_DATA_ATTR int last_http_ok_slot = -1; // v5.72: Track slot of last successful HTTP
RTC_DATA_ATTR int last_unsent_sampleNo = -1; // v5.72: Dedup guard for unsent.txt
RTC_DATA_ATTR int diag_rejected_count = 0;
RTC_DATA_ATTR char diag_crash_task[16] = "NONE";

// total/last_sched/last_raw wind and rf pulse counts: v7.02, in the ULP word area (globals.h U_KEEP_*)

RTC_DATA_ATTR int diag_ndm_count = 0;
RTC_DATA_ATTR int diag_ndm_count_prev = 0;
RTC_DATA_ATTR char diag_cdm_status[20] = "PENDING";
RTC_DATA_ATTR int diag_pd_count = 0;
RTC_DATA_ATTR int diag_pd_count_prev = 0;
RTC_DATA_ATTR int diag_first_http_count = 0;
RTC_DATA_ATTR int diag_first_http_count_prev = 0;
RTC_DATA_ATTR int diag_net_data_count = 0;
RTC_DATA_ATTR int diag_net_data_count_prev = 0;
RTC_DATA_ATTR int diag_last_rollover_day = -1;

RTC_DATA_ATTR uint32_t diag_http_time_total = 0;
RTC_DATA_ATTR uint32_t diag_ftp_time_total = 0;
RTC_DATA_ATTR uint32_t diag_sent_mask_cur[3] = {0, 0, 0};
RTC_DATA_ATTR uint32_t diag_sent_mask_prev[3] = {0, 0, 0};
RTC_DATA_ATTR int diag_http_success_count = 0;
RTC_DATA_ATTR int diag_http_success_count_prev = 0;
RTC_DATA_ATTR int diag_http_retry_count = 0;
RTC_DATA_ATTR int diag_http_retry_count_prev = 0;
RTC_DATA_ATTR int diag_ftp_success_count = 0;
RTC_DATA_ATTR int diag_ftp_success_count_prev = 0;
RTC_DATA_ATTR char diag_reg_fail_type[16] = "NONE";
RTC_DATA_ATTR char diag_http_fail_reason[16] = "NONE";

RTC_DATA_ATTR char cached_server_ip[32] = "";
RTC_DATA_ATTR char cached_server_domain[64] = "";
RTC_DATA_ATTR bool dns_fallback_active = false;
RTC_DATA_ATTR int preferred_ftp_mode = -1;
// healer_reboot_in_progress: v7.02, ULP word area (globals.h)
// v6.56 M-1: slots in a row in which nothing reached the server, for any reason (no
// registration, no bearer, HTTP failures). 96 (24 h) forces one recovery restart.
RTC_DATA_ATTR int heal_undelivered_slots = 0;
RTC_DATA_ATTR bool heal_slot_delivered = false;
// diag_crash_task_rtc / diag_crash_count (v5.74): v7.02, ULP word area (globals.h)
RTC_DATA_ATTR bool diag_fw_just_updated = false;
bool diag_fw_version_changed = false; // v5.87: Gating for UI settings persistence
RTC_DATA_ATTR bool rtc_daily_sync_done = false;

RTC_DATA_ATTR int current_year = 0, current_month = 0, current_day = 0, current_hour = 0,
    current_min = 0, current_sec = 0, previous_min = -1, record_hr = -1, record_min = -1,
    previous_rfclose_year = 0, previous_rfclose_month = 0, previous_rfclose_day = 0,
    calib_year = 0, calib_month = 0, calib_day = 0, calib_sts = 0;
RTC_DATA_ATTR int firmwareUpdated = 0;
RTC_DATA_ATTR int last_processed_sample_idx = -1;
RTC_DATA_ATTR bool fresh_boot_check_done = false;
RTC_DATA_ATTR bool apn_saved_this_sim = false;
// last_valid_temp / last_valid_hum / last_valid_wd: v7.02, ULP word area (globals.h)
// rtc_daily_cum_rf: v7.02, keep_state.h (kept with its MET day)
RTC_DATA_ATTR float rtc_prev_wind_speed_avg = 0.0; // v6.09: Prev Wind Speed Avg cached in RTC memory

RTC_DATA_ATTR int last_recorded_dd = 0;
RTC_DATA_ATTR int last_recorded_mm = 0;
RTC_DATA_ATTR int last_recorded_yy = 0;
RTC_DATA_ATTR int last_recorded_hr = 0;
RTC_DATA_ATTR int last_recorded_min = 0;

RTC_DATA_ATTR bool signature_valid = false;
char hw_tag = ' '; // v5.75: Passive hardware/VFS health tag
RTC_DATA_ATTR bool pending_manual_status = false;
RTC_DATA_ATTR bool pending_manual_gps = false;
RTC_DATA_ATTR int last_successful_cnmp = 38; // v6.40: 38=LTE Preferred, 13=GSM
RTC_DATA_ATTR bool last_http_ok = false;    // v5.84: Skip IP check if last slot worked
RTC_DATA_ATTR int gprs_2g_slots_count = 0; // v5.84: Self-recovering 'Peeking' for LTE
RTC_DATA_ATTR int low_bat_skip_count = 0;   // v5.85: P6 - counts skipped slots
RTC_DATA_ATTR volatile bool low_bat_mode_active = false; // v5.85: Tracking flag
RTC_DATA_ATTR volatile int diag_http_zombie_count = 0;    // REL-C01: Missing Definition Fixed 
// --- End RTC Definitions ---

// --- UI & Server Configurations (v5.65 ODR Fix) ---
ui_data_t ui_data[FLD_COUNT] = {
    {1, "STATION", "SIT099", eAlphaNum},             // 0
    {2, "DATE(dd-mm-yyyy)", "08-03-2023", eNumeric}, // 1
    {3, "TIME 24hr:mm", "00:00", eNumeric},          // 2
    {5, "VERSION", FIRMWARE_VERSION, eDisplayOnly},  // 3
    {4, "RF (mm)", "000.0", eLive},                  // 4
    {8, "SIM STATUS", "0", eLive},                   // 5
    {9, "REGISTRATION", "NA", eLive},                // 6
    {10, "LAST LOGGED AT", "0", eNumeric},           // 7
    {6, "SEND STATUS", "YES ?", eDisplayOnly},       // 8
    {15, "SEND LAT/LONG", "YES ?", eDisplayOnly},    // 9
    {7, "RF CALIBRATION", "Yes?", eLive},            // 11
    {25, "RF RESOLUTION", "0.25", eNumeric},         // 12
    {11, "DELETE DATA?", "YES?", eNumeric},          // 13
    {12, "COPY TO SDCARD?", "YES?", eDisplayOnly},   // 14
    {32, "SD FW UPDATE", "PRESS SET", eDisplayOnly}, // v7.01
    {13, "GPRS POWER", "0", eLive},                  // 15
#if USE_NUVOTON_UI == 1
    {29, "MCU POWER", "0", eLive},                   // 16
#endif
    {14, "SOLAR POWER", "0", eLive},                 // 17
    {23, "ENABLE WIFI", "PRESS SET", eDisplayOnly},  // 19
    {21, "LOG (DT TM)", "20260205 08:30", eNumeric}, // 20
    {16, "WIND DIRECTION", "NA", eLive},             // 21
    {17, "INST WIND SPEED", "NA", eLive},            // 22
    {18, "AVG WIND SPEED", "NA", eLive},             // 23
    {19, "TEMPERATURE", "NA", eLive},                // 24
    {20, "HUMIDITY", "NA", eLive},                   // 25
    {24, "ATM PRESSURE", "NA", eLive},                   // 27
    {26, "STATION ALT", "900", eNumeric},            // 28 BME only
    {27, "HTTP FAIL STATS", "                ",
     eLive},                                         // 29 v7.70: HTTP fail counters
#if USE_NUVOTON_UI == 1
    {31, "SYS STATUS", "BOOTING", eDisplayOnly},     // 30
#endif
    {22, "TURN OFF LCD", "YES?", eDisplayOnly}       // 31
};

#if SYSTEM == 0
struct http_params httpSet[7] = {
    {"rtdas.ksndmc.net", "117.216.42.181", "/trg_gprs/update_data_sit_v2", "80", SEC_KS_TRG_OLD, "x-www-form-urlencoded"}, 
    {"rtdas.ksndmc.net", "117.216.42.181", "/trg_gprs/update_data_sit_v3", "80", SEC_KS_TRG_NEW, "x-www-form-urlencoded"}, 
    {BIHAR_ACTIVE_DOMAIN, BIHAR_ACTIVE_IP, BIHAR_ACTIVE_PATH, BIHAR_ACTIVE_PORT, SEC_BIH_GOV, "json"}, 
    {"rtdasbih.spatika.net", "185.250.105.225", "/trg_gprs/upload_bih_trg_data_new", "80", SEC_BIH_SPT, "json"}, 
    {"104.211.5.142", "104.211.5.142", "/esprain", "3002", SEC_EX_SIT, "json"},
    {"104.211.5.142", "104.211.5.142", "/dmc_trg_data", "3003", SEC_EX_SIT, "x-www-form-urlencoded"},
    {"rtdas1.spatika.net", "89.32.144.163", "/hmrtdas/trg_gen", "80", SEC_SPT_GEN, "x-www-form-urlencoded"}, 
};
#endif

#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
struct http_params httpSet[12] = {
    {"rtdas.ksndmc.net", "117.216.42.181", "/trg_gprs/update_data_sit_v2", "80", SEC_KS_TRG_OLD, "x-www-form-urlencoded"}, 
    {"rtdas.ksndmc.net", "117.216.42.181", "/trg_gprs/update_data_sit_v3", "80", SEC_KS_TRG_NEW, "x-www-form-urlencoded"}, 
    {BIHAR_ACTIVE_DOMAIN, BIHAR_ACTIVE_IP, BIHAR_ACTIVE_PATH, BIHAR_ACTIVE_PORT, SEC_BIH_GOV, "json"}, 
    {"rtdasbih.spatika.net", "185.250.105.225", "/trg_gprs/upload_bih_trg_data_new", "80", SEC_BIH_SPT, "json"}, 
    {"104.211.5.142", "104.211.5.142", "/esprain", "3002", SEC_EX_SIT, "json"},
    {"104.211.5.142", "104.211.5.142", "/dmc_trg_data", "3003", SEC_EX_SIT, "x-www-form-urlencoded"},
    {"rtdas.ksndmc.net", "117.216.42.181", "/tws_gprs/update_tws_data_v3", "80", SEC_KS_TWS, "x-www-form-urlencoded"}, 
    {"rtdas.ksndmc.net", "117.216.42.181", "/tws_gprs/update_twsrf_data_v3", "80", SEC_KS_ADDON, "x-www-form-urlencoded"}, 
    {"rtdas.spatika.net", "144.91.104.105", "/tws_gprs/update_tws_data_v2", "80", SEC_KS_TWS, "x-www-form-urlencoded"}, 
    {"rtdas.spatika.net", "144.91.104.105", "/tws_gprs/update_twsrf_data_v2", "80", SEC_KS_ADDON, "x-www-form-urlencoded"}, 
    {"rtdas.spatika.net", "89.32.144.163", "/tws_gprs/twsrf_gen", "80", SEC_SPT_TWS_RF, "x-www-form-urlencoded"}, 
    {"rtdas.spatika.net", "144.91.104.105", "/tws_gprs/update_data_twsrp_v2", "80", SEC_SPT_TWSRP, "x-www-form-urlencoded"}, 
};
#endif
// --- End Configuration Tables ---

// --- Volatile Handlers (v5.65 ODR Fix) ---
volatile bool rtcReady = false;
volatile bool rtcTimeChanged = false;
volatile int wakeup_reason_is = 0;
DRAM_ATTR volatile int lcdkeypad_start = 0;
volatile bool initial_boot_complete = false;
// --- End Volatile Definitions ---

unsigned long last_nuvoton_power_off_time = 0;

// --- System Configuration & Counters (v5.65 ODR Fix) ---
float RF_RESOLUTION = DEFAULT_RF_RESOLUTION;
unsigned long last_key_time = 0;
int cur_file_found = 0;
volatile int data_writing_initiated = 0;
int time_to_deepsleep = 13;
float bat_val = 0.0;
int solar_conn = 0;
int calib_header_drawn = 0;
int unsent_counter = 0;
int http_code = -1;
volatile int signal_strength = SIGNAL_STRENGTH_NO_DATA; // cross-task: GPRS writes, scheduler reads
volatile int signal_lvl = SIGNAL_STRENGTH_NO_DATA;      // cross-task: GPRS writes, scheduler reads
int sd_card_ok = 0;
int cur_mode = 0;
int cur_fld_no = 0;
int last_lcd_state = 0; // v5.70 Final: Global UI state tracker
int badReads = 0;
int prev_wind_count = 0;
char pres_str[20] = "NA";
#include "globals.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// --- End System Definitions ---

void setup() {
#if ENABLE_BROWNOUT_RESET == 0
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); // Disable brownout detector to prevent reset during 2A modem RF transmit surge
#endif
  // v6.56 M-9: with ENABLE_BROWNOUT_RESET 1 the core's default detector (about 2.43 V) stays
  // on: a sagging supply resets cleanly instead of risking a corrupt flash write.
  set_sys_status("BOOTING");

  // Re-configure Watchdog early with a safe 120-second timeout for boot tasks
  esp_task_wdt_config_t wdt_config = {.timeout_ms = 120000,
                                      .idle_core_mask = 0, // Disable Idle Task monitoring to prevent false WDT panics during flash/SD operations
                                      .trigger_panic = true};
  esp_task_wdt_reconfigure(&wdt_config);
  esp_task_wdt_add(NULL);
  esp_task_wdt_reset();

  // Initialize Mutexes first to prevent NULL pointer dereference in early tasks
  i2cMutex = xSemaphoreCreateMutex();
  if (i2cMutex != NULL)
    xSemaphoreGive(i2cMutex);

  serialMutex = xSemaphoreCreateMutex();
  if (serialMutex != NULL)
    xSemaphoreGive(serialMutex);

  fsMutex = xSemaphoreCreateMutex();
  if (fsMutex != NULL)
    xSemaphoreGive(fsMutex);

  modemMutex = xSemaphoreCreateMutex();
  if (modemMutex != NULL)
    xSemaphoreGive(modemMutex);

  // v5.77 Hardened [UI-WAKE]: Instant LCD Activation
  // Unconditionally power on LCD at cold boot/key wakeup, but keep OFF on timer wakeup
  if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) {
      pinMode(32, OUTPUT);
      digitalWrite(32, HIGH);
      gpio_hold_dis(GPIO_NUM_32);
      if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
          wakeup_reason_is = ext0; // v5.77: Pre-anchor reason for task inheritance
      }
      // Create UI task early so INITIALIZING... splash is shown immediately during boot
      if (wired == 1 && lcdkeypad_h == NULL) {
          if (xTaskCreatePinnedToCore(lcdkeypad, "lcdkeypadTask", 6144, NULL, 3, &lcdkeypad_h, 0) != pdPASS) {
              debugln("[BOOT] [ERR] lcdkeypadTask creation failed.");
          }
      }
  }
  
  // v5.85 P10 CRITICAL: Clear power-saving holds from Deep Sleep
  gpio_hold_dis(GPIO_NUM_4);
  gpio_hold_dis(GPIO_NUM_26);
  gpio_hold_dis(GPIO_NUM_32);
  gpio_hold_dis(GPIO_NUM_16); 
  gpio_hold_dis(GPIO_NUM_17);
  rtc_gpio_deinit(GPIO_NUM_4);
  rtc_gpio_deinit(GPIO_NUM_32);
  rtc_gpio_deinit(GPIO_NUM_27); // Re-map keypad to digital IO
  pinMode(27, INPUT_PULLUP);    // v5.85: Force pull-up early for set_wakeup_reason()

  // v5.85: P8 - Serial production guard (saved ~1.5mA)
#if DEBUG == 1
  Serial.begin(115200);
#endif
  // v6.56 OTA: before any task starts. A new image on trial counts its crash restarts here and
  // goes back to the old firmware after too many (the units' bootloader has no rollback).
  ota_boot_init();
  // v5.75: Force-Enable Logs (Clears stale RTC RAM silence flags)
  bearer_recovery_active = false;

#if DEBUG == 1
  delay(1000);
  debugln("\n\n[BOOT] HELLO! System starting... (Debug Enabled)");
#endif

  // Seed the random number generator using internal RNG for better jitter
  srand(esp_random());

#if DEBUG == 1
  delay(1000);
#endif

  initialize_hw(); // sets CPU to 80MHz internally

  // Record Reset Reason and Increment Uptime
  RESET_REASON rr = rtc_get_reset_reason(0);
  diag_last_reset_reason = (int)rr;
  health_note_boot(); // v6.57: fault/watchdog restarts for the daily report
  
  // v7.02: the rain/wind anchors, the last good temperature/humidity/wind direction and the crash and
  // healer flags are kept in the ULP word area (globals.h U_KEEP_*). They survive every reset that keeps
  // the ULP counters; they are started afresh on a power-on, and when the words were not written by this
  // layout (first start of 7.02, or back from an image that does not keep them).
  const bool keep_ok = keep_state_init((int)rr);
  if (!keep_ok) {
    debugf("[BOOT] Restart-safe state started afresh (Reason %d).\n", (int)rr);
  }

  // v7.93 / v7.02: a fresh start (power-on, external reset) clears the day's RTC copies.
  if (rr == POWERON_RESET || rr == EXT_CPU_RESET) {
    debugf("[BOOT] Fresh Start (Reason %d). Initializing RTC variables.\n", (int)rr);
    // v7.02: the kept day total is not cleared here (it is keyed to its day, keep_state.h)

    // v5.50 Bug#10 Fix: Reset diagnostic counters on DELETE DATA (SW_CPU_RESET)
    // so they don't carry stale values into fresh logs (explains netcount=42 issue)
    if (false) { // v6.03: Reason 12 (SW Restart) no longer destructive to preserve continuity
      strcpy(diag_cdm_status, "PENDING");
      diag_pd_count = 0;
      diag_ndm_count = 0;
      diag_net_data_count = 0;
      diag_net_data_count_prev = 0;
      diag_http_success_count = 0;
      diag_http_success_count_prev = 0;
      diag_ftp_success_count = 0;
      diag_ftp_success_count_prev = 0;
      diag_consecutive_http_fails = 0;
      diag_daily_http_fails = 0;
      diag_http_present_fails = 0;
      diag_http_cum_fails = 0;
      diag_rejected_count = 0;
      diag_sent_mask_cur[0] = 0; diag_sent_mask_cur[1] = 0; diag_sent_mask_cur[2] = 0;
      diag_sent_mask_prev[0] = 0; diag_sent_mask_prev[1] = 0; diag_sent_mask_prev[2] = 0;
      last_processed_sample_idx = -1; // Force scheduler re-entry

      // v7.94: Clear physical ULP counters too (Atomic Word Alignment Guaranteed)
      rf_count.val = 0;
      wind_count.val = 0;
      calib_count.val = 0;
      total_wind_pulses_32 = 0;
      last_raw_wind_count = 0;  // P3 fix v5.65: Was a duplicate total_wind_pulses_32=0 — missing reset
      total_rf_pulses_32 = 0;
      last_raw_rf_count = 0;    // v6.08: Reset RF anchor to match rf_count.val = 0
      rtc_daily_cum_rf = 0.0;
      last_valid_wd = 0;

      // v5.60: Time-aware reset for DELETE DATA
      int reset_hr = 10;
      if (diag_rtc_battery_ok) { DateTime now = rtc.now(); reset_hr = now.hour(); }
      if (reset_hr >= 0 && reset_hr < 6) { last_valid_temp = 18.0; last_valid_hum = 90.0; }
      else if (reset_hr >= 6 && reset_hr < 12) { last_valid_temp = 21.0; last_valid_hum = 78.0; }
      else if (reset_hr >= 12 && reset_hr < 18) { last_valid_temp = 24.5; last_valid_hum = 69.0; }
      else { last_valid_temp = 20.0; last_valid_hum = 86.0; }

      debugln("[BOOT] DELETE DATA detected. All diagnostic and sensor counters cleared.");
    }
  } else if (healer_reboot_in_progress) {
    debugln("[BOOT] Maintenance Reboot Recovery. Preserving all Diagnostic & Sensor counters.");
    // healer_reboot_in_progress is reset at the very end of setup
  } else {
    debugf("[BOOT] Preserving counters for reset reason: %d\n", (int)rr);
  }

  // Pre-load essential system data: Try NVS (Preferences) first for robustness
  Preferences prefs;
  prefs.begin("sys-config", false); // Read-Write mode
  char nvs_station[16] = {0};
  size_t nvs_len = prefs.getString("station", nvs_station, sizeof(nvs_station)-1);

  if (nvs_len > 0) {
    trim_whitespace(nvs_station); // v5.63: Strip LCD UI padding spaces
    strncpy(station_name, nvs_station, sizeof(station_name) - 1);
    station_name[sizeof(station_name) - 1] = '\0';

    // Requirement: if it's numeric "00XXXX", treat as "XXXX"
    if (strlen(station_name) == 6 && isDigitStr(station_name) &&
        strncmp(station_name, "00", 2) == 0) {
      char temp[16];
      strcpy(temp, station_name + 2);
      strcpy(station_name, temp);
    }
    live_post_muted = prefs.getBool("muted", false);
    server_mode = prefs.getInt("srv_mode", 0);
    debugf("Server Mode: %d (%s)\n", server_mode, (server_mode == 0 ? "Server 1 Only" : (server_mode == 1 ? "Server 2 Only" : "Dual Broadcast")));
    if (live_post_muted) {
      debugln("[BOOT] Sending stopped by SMS (VARSHA STOP): nothing is sent until VARSHA RESUME.");
    }
    
    // Load Server 2 override from NVS if set
    Preferences pSrv2; pSrv2.begin("srv-1", true);
    String s2_h = pSrv2.getString("host", SERVER2_DOMAIN);
    String s2_p = pSrv2.getString("port", SERVER2_PORT);
    String s2_path = pSrv2.getString("path", SERVER2_PATH);
    String s2_k = pSrv2.getString("key", SERVER2_KEY);
    pSrv2.end();
    strncpy(secondaryServer.serverName, s2_h.c_str(), sizeof(secondaryServer.serverName)-1);
    strncpy(secondaryServer.IP, s2_h.c_str(), sizeof(secondaryServer.IP)-1);
    strncpy(secondaryServer.Port, s2_p.c_str(), sizeof(secondaryServer.Port)-1);
    strncpy(secondaryServer.Link, s2_path.c_str(), sizeof(secondaryServer.Link)-1);
    strncpy(secondaryServer.Key, s2_k.c_str(), sizeof(secondaryServer.Key)-1);
    strcpy(secondaryServer.Format, "json");
    
    strcpy(ftp_station, station_name);
  } else {
    // If NVS empty, try SPIFFS (Legacy/First Run)
    if (SPIFFS.exists("/station.doc")) {
      File fileTemp = SPIFFS.open("/station.doc", FILE_READ);
      if (fileTemp) {
        char temp_buf[32];
        int r = fileTemp.readBytesUntil('\n', temp_buf, sizeof(temp_buf)-1);
        temp_buf[r] = '\0';
        trim_whitespace(temp_buf); // v5.63
        strncpy(station_name, temp_buf, sizeof(station_name) - 1);
        station_name[sizeof(station_name) - 1] = '\0';

        if (strlen(station_name) == 6 && isDigitStr(station_name) &&
            strncmp(station_name, "00", 2) == 0) {
          char t[16];
          strcpy(t, station_name + 2);
          strcpy(station_name, t);
        }
        strcpy(ftp_station, station_name);
        fileTemp.close();

        // Migrate to NVS immediately
        prefs.putString("station", station_name);
        debug("Migrated Station ID from SPIFFS to NVS: ");
        debugln(station_name);
      }
    } else if (SPIFFS.exists("/station.txt")) {
      File fileTemp = SPIFFS.open("/station.txt", FILE_READ);
      if (fileTemp) {
         char temp_buf[32];
         int r = fileTemp.readBytesUntil('\n', temp_buf, sizeof(temp_buf)-1);
         temp_buf[r] = '\0';
         trim_whitespace(temp_buf);
         strncpy(station_name, temp_buf, sizeof(station_name) - 1);
         station_name[sizeof(station_name) - 1] = '\0';

        if (strlen(station_name) == 6 && isDigitStr(station_name) &&
            strncmp(station_name, "00", 2) == 0) {
          char t[16];
          strcpy(t, station_name + 2);
          strcpy(station_name, t);
        }
        strcpy(ftp_station, station_name);
        fileTemp.close();
        // Migrate to NVS immediately
        prefs.putString("station", station_name);
        debug("Migrated Station ID from legacy station.txt to NVS: ");
        debugln(station_name);
      }
    }
  }
  // --- GPS Location Recovery ---
  // v5.82 Platinum: Post-ID Recovery for atomic State-Anchor temp files
  if (strlen(station_name) > 0) {
      char tmpRec[64], txtRec[64];
      snprintf(tmpRec, sizeof(tmpRec), "/lastrecorded_%s.tmp", station_name);
      snprintf(txtRec, sizeof(txtRec), "/lastrecorded_%s.txt", station_name);
      if (!SPIFFS.exists(txtRec) && SPIFFS.exists(tmpRec)) {
          SPIFFS.rename(tmpRec, txtRec);
          debugln("[FS] Recovered stranded lastrecorded.tmp");
      }
  }
  if (!SPIFFS.exists("/prevWindSpeed.txt") && SPIFFS.exists("/prevWS.tmp")) {
      SPIFFS.rename("/prevWS.tmp", "/prevWindSpeed.txt");
      debugln("[FS] Recovered stranded prevWS.tmp");
  }

  loadGPS(); // v5.51: Ensure coordinates are available even after POR
  gprs_bat_load(); // v7.03: has this unit's GPRS battery pin shown real readings? (NVS)

  // --- OTA Failure Tracking (Change namespace) ---
  prefs.end(); // Close sys-config
  prefs.begin("ota-track", false);
  ota_fail_count = prefs.getInt("fail_cnt", 0);
  char last_reason[64] = {0};
  prefs.getString("fail_res", last_reason, sizeof(last_reason)-1);
  strncpy(ota_fail_reason, last_reason, sizeof(ota_fail_reason) - 1);
  ota_fail_reason[sizeof(ota_fail_reason) - 1] = '\0';

  char last_ver[32] = {0};
  prefs.getString("last_ver", last_ver, sizeof(last_ver)-1);
  if (last_ver[0] == '\0') strcpy(last_ver, FIRMWARE_VERSION);

  if (strcmp(last_ver, FIRMWARE_VERSION) != 0) {
    debugln("[BOOT] Version Change! Clearing OTA Fail counters.");
    diag_fw_version_changed = true;
    ota_fail_count = 0;
    strcpy(ota_fail_reason, "NONE");
    prefs.putInt("fail_cnt", 0);
    prefs.putString("fail_res", "NONE");
    prefs.putString("last_ver", FIRMWARE_VERSION);

    // v5.60: Time-aware reset for Version Change
    int ver_hr = 10;
    if (diag_rtc_battery_ok) { DateTime now = rtc.now(); ver_hr = now.hour(); }
    if (ver_hr >= 0 && ver_hr < 6) { last_valid_temp = 18.0; last_valid_hum = 90.0; }
    else if (ver_hr >= 6 && ver_hr < 12) { last_valid_temp = 21.0; last_valid_hum = 78.0; }
    else if (ver_hr >= 12 && ver_hr < 18) { last_valid_temp = 24.5; last_valid_hum = 69.0; }
    else { last_valid_temp = 20.0; last_valid_hum = 86.0; }

    last_valid_wd = 0;
    // v7.02: the kept day total stays (keyed to its day): a version change must not restart the day
  }
  prefs.end();

  // If still empty (neither NVS nor SPIFFS had valid data), check SD Card
  if (strlen(station_name) == 0 && sd_card_ok) {
    if (SD.exists("/station.doc")) {
      File fileTemp = SD.open("/station.doc", FILE_READ);
      if (fileTemp) {
        char temp_buf[32];
        int r = fileTemp.readBytesUntil('\n', temp_buf, sizeof(temp_buf)-1);
        temp_buf[r] = '\0';
        trim_whitespace(temp_buf);
        if (strlen(temp_buf) > 0) {
          strncpy(station_name, temp_buf, sizeof(station_name) - 1);
          station_name[sizeof(station_name) - 1] = '\0';

          if (strlen(station_name) == 6 && isDigitStr(station_name) &&
              strncmp(station_name, "00", 2) == 0) {
            char t[16];
            strcpy(t, station_name + 2);
            strcpy(station_name, t);
          }
          strcpy(ftp_station, station_name);
          debugf("[BOOT] Loaded Station ID from SD: %s\n", station_name);

          // Save to NVS and SPIFFS for future boots
          // Re-open NVS here (prefs.end() was called above)
          Preferences prefs2;
          prefs2.begin("sys-config", false);
          prefs2.putString("station", station_name);
          prefs2.end();
          File sFile = SPIFFS.open("/station.doc", FILE_WRITE);
          if (sFile) {
            sFile.print(station_name);
            sFile.close();
          }
        }
        fileTemp.close();
      }
    }
  }

  // TIER 3: NVS Station Name Garbage Protection
  bool name_valid = (strlen(station_name) >= 2 && strlen(station_name) <= 14);
  for (int i = 0; name_valid && i < strlen(station_name); i++) {
      if (!isalnum(station_name[i]) && station_name[i] != '_') name_valid = false;
  }
  if (!name_valid && strlen(station_name) > 0) {
      debugln("[BOOT] CRITICAL: Invalid station name loaded from NVS/File. Halting corruption.");
      strcpy(station_name, ""); // Force reset below
  }

  // v5.77 Hardened [C-04/N-12]: Universal Station ID Padding
  // Ensure the station_name used for all subsequent logic is strictly 6-digits.
  char raw_unpadded[16] = {0};
  strncpy(raw_unpadded, station_name, 15);
  
  if (strlen(station_name) == 4 && isDigitStr(station_name)) {
      char tmp_pad[16];
      snprintf(tmp_pad, sizeof(tmp_pad), "00%s", station_name);
      strncpy(station_name, tmp_pad, sizeof(station_name) - 1);
      station_name[sizeof(station_name) - 1] = '\0';
      strncpy(ftp_station, station_name, sizeof(ftp_station) - 1);
      ftp_station[sizeof(ftp_station) - 1] = '\0';
      debugf("[BOOT] Canonical ID Enforced: %s\n", station_name);
  }

  // --- Proactive Station Data Migration (REVERSED for 6-Digit Hardening) ---
  // If we have legacy 4-digit files, migrate them to the 6-digit padded format.
  if (strlen(raw_unpadded) == 4 && isDigitStr(raw_unpadded)) {
    char old_prefix_lastrec[32], new_prefix_lastrec[32];
    snprintf(old_prefix_lastrec, sizeof(old_prefix_lastrec), "/lastrecorded_%s.txt", raw_unpadded);
    snprintf(new_prefix_lastrec, sizeof(new_prefix_lastrec), "/lastrecorded_00%s.txt", raw_unpadded);
    
    if (SPIFFS.exists(old_prefix_lastrec) && !SPIFFS.exists(new_prefix_lastrec)) {
      debugln("[BOOT] Migrating legacy lastrecorded to padded format...");
      SPIFFS.rename(old_prefix_lastrec, new_prefix_lastrec);
    }
    
    char old_prefix_closing[32], new_prefix_closing[32];
    snprintf(old_prefix_closing, sizeof(old_prefix_closing), "/closingdata_%s.txt", raw_unpadded);
    snprintf(new_prefix_closing, sizeof(new_prefix_closing), "/closingdata_00%s.txt", raw_unpadded);
    
    if (SPIFFS.exists(old_prefix_closing) && !SPIFFS.exists(new_prefix_closing)) {
      debugln("[BOOT] Migrating legacy closingdata to padded format...");
      SPIFFS.rename(old_prefix_closing, new_prefix_closing);
    }
  }

  if (SPIFFS.exists("/signature.txt")) {
    File fileTemp1 = SPIFFS.open("/signature.txt", FILE_READ);
    if (fileTemp1) {
      char sig_buf[48];
      int r = fileTemp1.readBytesUntil('\n', sig_buf, sizeof(sig_buf)-1);
      sig_buf[r] = '\0';
      strcpy(signature, sig_buf);
      sscanf(signature, "%d-%d-%d,%d:%d", &last_recorded_yy, &last_recorded_mm,
             &last_recorded_dd, &last_recorded_hr, &last_recorded_min);
      fileTemp1.close();
      signature_valid = true;

      // Populate last_logged string for UI display immediately
      snprintf(last_logged, sizeof(last_logged), "%04d-%02d-%02d,%02d:%02d",
               last_recorded_yy, last_recorded_mm, last_recorded_dd,
               last_recorded_hr, last_recorded_min);
    }
  } else {
    File fileTemp1 = SPIFFS.open("/signature.txt", FILE_WRITE);
    if (fileTemp1) {
      snprintf(signature, sizeof(signature), "0000-00-00,00:00\r\n");
      fileTemp1.print(signature);
      fileTemp1.close();
      signature_valid = false;
    }
  }

  // Station Altitude Load (for MSLP calculation) - #1 Fix
  // Only meaningful for KSNDMC_TWS-AP (BME280 pressure sensor enabled)
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  bool is_ap_unit = (strstr(UNIT, "-AP") != NULL);
  if (SPIFFS.exists("/station_alt.txt")) {
    File altF = SPIFFS.open("/station_alt.txt", FILE_READ);
    if (altF) {
      char alt_buf[16];
      int r = altF.readBytes(alt_buf, sizeof(alt_buf)-1);
      alt_buf[r] = '\0';
      float loaded_alt = atof(alt_buf);
      loadGPS(); // v5.83 Fix: Corrected typo (was no-op declaration)
      altF.close();
      if (loaded_alt >= 0.0 && loaded_alt <= 5000.0) {
        station_altitude_m = loaded_alt;
      }
    }
  } else if (is_ap_unit) {
    // First boot of a TWS-AP unit: create file with default 900m
    // (user must update via LCD menu for actual site altitude)
    station_altitude_m = 900.0;
    File altF = SPIFFS.open("/station_alt.txt", FILE_WRITE);
    if (altF) {
      altF.print(station_altitude_m);
      altF.close();
    }
  }
  // Update LCD field display with loaded value
  snprintf(ui_data[FLD_ALTITUDE].bottomRow,
           sizeof(ui_data[FLD_ALTITUDE].bottomRow), "%.0f", station_altitude_m);
  debug("[BOOT] Station Altitude: ");
  debugln(station_altitude_m);
#endif

  // RF Resolution Parameterization Logic
  bool rf_res_changed = false;
  float active_res = 0.5; // Final resolved resolution
  float last_fw_res = 0;  // Last known code hardcode
  float user_res = 0;     // Last saved UI/active resolution
    // v5.83: Using global last_fw_ver[32] for RF documentation


  // 1. Initial Load from Persistent Files
  if (SPIFFS.exists("/rf_fw.txt")) {
    File f = SPIFFS.open("/rf_fw.txt", FILE_READ);
    if (f) { // EX2 FIX: Null handle returns "", toFloat()=0 [INFO] false data wipe!
      last_fw_res = f.readString().toFloat();
      f.close();
    } else {
      last_fw_res = DEFAULT_RF_RESOLUTION; // Safe fallback prevents false
                                           // change detection
    }
  } else {
    last_fw_res = DEFAULT_RF_RESOLUTION;
    File f = SPIFFS.open("/rf_fw.txt", FILE_WRITE);
    if (f) {
      f.print(DEFAULT_RF_RESOLUTION);
      f.close();
    } // EX4 FIX
  }

  // v5.88: Try NVS first (immune to SPIFFS wipes), then fall back to SPIFFS.
  {
    Preferences rfPrefs;
    rfPrefs.begin("sys-config", true); // Read-only
    float nvs_rf_res = rfPrefs.getFloat("rf_res", -1.0f);
    rfPrefs.end();
    if (nvs_rf_res > 0.01f) {
      user_res = nvs_rf_res;
      debug("[BOOT] RF Resolution loaded from NVS: ");
      debugln(user_res);
    }
  }

  // Fall back to SPIFFS only if NVS had no valid value
  if (user_res <= 0.01f) {
    if (SPIFFS.exists("/rf_res.txt")) {
      File f = SPIFFS.open("/rf_res.txt", FILE_READ);
      if (f) {
        char res_buf[16];
        int r = f.readBytes(res_buf, sizeof(res_buf)-1);
        res_buf[r] = '\0';
        user_res = atof(res_buf);
        f.close();
        debug("[BOOT] RF Resolution loaded from SPIFFS: ");
        debugln(user_res);
      } else {
        user_res = DEFAULT_RF_RESOLUTION;
      }
    } else {
      user_res = DEFAULT_RF_RESOLUTION;
      File f = SPIFFS.open("/rf_res.txt", FILE_WRITE);
      if (f) {
        f.print(DEFAULT_RF_RESOLUTION);
        f.close();
      } // EX4 FIX
    }
  }

  // 2. Scenario Resolution: Always trust the user's saved preference.
  // Only fall back to DEFAULT_RF_RESOLUTION if no valid user value exists.
  // v5.87 Fix: Removed version-change override that was incorrectly wiping user's
  // 0.25mm setting every time a new firmware binary was flashed (version bump triggered it).
  if (user_res >= 0.01f) {
    active_res = user_res; // User's saved choice always wins
  } else {
    active_res = DEFAULT_RF_RESOLUTION; // First boot or corrupted file: use compile-time default
  }
  rf_res_changed = false;

  // Cross-sync active_res to BOTH NVS and SPIFFS to ensure full immunity against single-medium wipes
  {
    Preferences rfPrefs;
    rfPrefs.begin("sys-config", false);
    rfPrefs.putFloat("rf_res", active_res);
    rfPrefs.end();

    File f = SPIFFS.open("/rf_res.txt", FILE_WRITE);
    if (f) { f.print(active_res, 2); f.close(); }
  }

  // Update rf_fw.txt to track current compile-time default (for cross-flash detection only)
  {
    File f1 = SPIFFS.open("/rf_fw.txt", FILE_WRITE);
    if (f1) { f1.print(DEFAULT_RF_RESOLUTION); f1.close(); }
  }

  RF_RESOLUTION = active_res; // Apply to system
  debug("Active RF Resolution: ");
  debugln(RF_RESOLUTION);


  // UNIT VERSION

  // UI Suffix: -N for Nuvoton UART LCD, -M for Matrix GPIO/I2C LCD
#if USE_NUVOTON_UI == 1
  #define UI_SUFFIX "-N"
#else
  #define UI_SUFFIX "-M"
#endif

  if ((strstr(UNIT, "KSNDMC_OLD") && (SYSTEM == 0))) {
    strcpy(universalNumber, "9980945474");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TRG8-DMC-%s%s",
             FIRMWARE_VERSION, UI_SUFFIX); // #16: Single source of truth
    strcpy(NETWORK, "KSNDMC");
    strcpy(STATION_TYPE, "TRG");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 0;
  } else if ((strstr(UNIT, "KSNDMC_TRG") && (SYSTEM == 0))) {
    strcpy(universalNumber, "9980945474");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TRGE-DMC-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "KSNDMC");
    strcpy(STATION_TYPE, "TRG");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 1;
  } else if ((strstr(UNIT, "BIHAR_TRG") && (SYSTEM == 0))) {
    strcpy(universalNumber, "9980945474"); // v6.56b: as the LPC Bihar unit (production number, user 2026-11-09)
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TRGE-BIH-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "DES-BIH");
    strcpy(STATION_TYPE, "TRG");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 2;
  } else if ((strstr(UNIT, "BIHAR_TEST") && (SYSTEM == 0))) {
    strcpy(universalNumber, "9741391102");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TRGE-BIH-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "DES-BIH");
    strcpy(STATION_TYPE, "TRG");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 3;
  } else if ((strstr(UNIT, "KSNDMC_TWS") && (SYSTEM == 1))) {
    strcpy(universalNumber, "9980945474");
    if (strstr(UNIT, "-AP")) {
      snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSE-AP-DMC-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    } else {
      snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSE-DMC-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    }
    strcpy(NETWORK, "KSNDMC");
    strcpy(STATION_TYPE, "TWS");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 6; // 6 (KSNDMC TWS)
  } else if ((strstr(UNIT, "KSNDMC_ADDON") && (SYSTEM == 2))) {
    strcpy(universalNumber, "9980945474");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSRFE-DMC-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "KSNDMC");
    strcpy(STATION_TYPE, "TWS-RF");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 7; // 7 (KSNDMC ADDON)
  } else if (((strstr(UNIT, "SPATIKA_GEN") || strstr(UNIT, "SPATIKA_TRG")) && (SYSTEM == 0))) {
    strcpy(universalNumber, "9980945474"); //"9980945474"); // Universal number
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TRGE-GEN-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "SPATIKA");
    strcpy(STATION_TYPE, "TRG");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 6; // 6 (SPATIKA GEN TRG - index 6 confirmed)
  } else if (((strstr(UNIT, "SPATIKA_GEN") || strstr(UNIT, "SPATIKA_TWS")) && (SYSTEM == 1))) {
    strcpy(universalNumber, "9980945474");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSE-GEN-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "SPATIKA");
    strcpy(STATION_TYPE, "TWS");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 8; // 8 (SPATIKA TWS)
  } else if (((strstr(UNIT, "SPATIKA_GEN") || strstr(UNIT, "SPATIKA_ADDON")) && (SYSTEM == 2))) { // EMPRII
    strcpy(universalNumber, "9980945474"); //"9980945474"); // Universal number
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSRFE-GEN-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "SPATIKA");
    strcpy(STATION_TYPE, "TWS-RF");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 10; // 10 (SPATIKA GEN TWS-RF)
  } else if (((strstr(UNIT, "SPATIKA_GEN") || strstr(UNIT, "SPATIKA_TWSRP")) && (SYSTEM == 3))) {
    strcpy(universalNumber, "9980945474");
    snprintf(UNIT_VER, sizeof(UNIT_VER), "TWSRPE-GEN-%s%s", FIRMWARE_VERSION, UI_SUFFIX);
    strcpy(NETWORK, "SPATIKA");
    strcpy(STATION_TYPE, "TWSRP");
    debug("[BOOT] Unit: ");
    debug(UNIT_VER);
    debug(" | Network: ");
    debug(NETWORK);
    debug(" | Type: ");
    debugln(STATION_TYPE);
    http_no = 11; // 11 (SPATIKA GEN TWSRP)
  } else {
    debugln("!!! FATAL: ********** NO UNIT/SYSTEM MATCH FOUND **********");
    debugln("!!! Check UNIT and SYSTEM defines in globals.h!");
    // v5.65: Set invalid sentinel so prepare_data_and_send() can guard against it.
    // Previously http_no stayed at 0 (default int value), silently routing ALL
    // data to the first httpSet entry (KSNDMC endpoint) for any mis-typed UNIT string.
    http_no = -1;
    strncpy(UNIT_VER, "UNCONFIGURED", sizeof(UNIT_VER) - 1);
  }

  // Fail-safe fallback guard: Ensure STATION_TYPE and NETWORK are never empty
  if (STATION_TYPE[0] == '\0') {
#if SYSTEM == 0
    strcpy(STATION_TYPE, "TRG");
#elif SYSTEM == 1
    strcpy(STATION_TYPE, "TWS");
#elif SYSTEM == 2
    strcpy(STATION_TYPE, "TWS-RF");
#elif SYSTEM == 3
    strcpy(STATION_TYPE, "TWSRP");
#endif
  }

  if (NETWORK[0] == '\0') {
    strcpy(NETWORK, "SPATIKA");
  }

  // v5.75 Hardened: [C-03] Server Index Protection
#if SYSTEM == 0
  if (http_no >= 7) { 
    http_no = -1; 
    debugln("!!! FATAL: http_no OOB for SYSTEM 0 !!!"); 
  }
#else
  if (http_no >= 12) { 
    http_no = -1; 
    debugln("!!! FATAL: http_no OOB for SYSTEM 1/2/3 !!!"); 
  }
#endif

  primary_http_no = http_no;
  if (primary_http_no >= 0 && primary_http_no < (int)(sizeof(httpSet)/sizeof(httpSet[0]))) {
    Preferences pSrv1; pSrv1.begin("srv-0", true);
    String s1_h = pSrv1.getString("host", "");
    String s1_p = pSrv1.getString("port", "");
    String s1_path = pSrv1.getString("path", "");
    String s1_k = pSrv1.getString("key", "");
    pSrv1.end();
    if (s1_h.length() > 0) { strncpy(httpSet[primary_http_no].serverName, s1_h.c_str(), sizeof(httpSet[primary_http_no].serverName)-1); strncpy(httpSet[primary_http_no].IP, s1_h.c_str(), sizeof(httpSet[primary_http_no].IP)-1); }
    if (s1_p.length() > 0) strncpy(httpSet[primary_http_no].Port, s1_p.c_str(), sizeof(httpSet[primary_http_no].Port)-1);
    if (s1_path.length() > 0) strncpy(httpSet[primary_http_no].Link, s1_path.c_str(), sizeof(httpSet[primary_http_no].Link)-1);
    if (s1_k.length() > 0) strncpy(httpSet[primary_http_no].Key, s1_k.c_str(), sizeof(httpSet[primary_http_no].Key)-1);
  }

  debugln();

#if SYSTEM == 0
  record_length = RECORD_LENGTH_RF;
#endif

#if SYSTEM == 1
  record_length = RECORD_LENGTH_TWS;
#endif

#if SYSTEM == 2
  record_length = RECORD_LENGTH_TWSRF;
#endif

#if SYSTEM == 3
  record_length = RECORD_LENGTH_TWSRP;
#endif

  set_wakeup_reason();

#if DEBUG == 1
  print_reset_reason(rtc_get_reset_reason(0));
#endif

  // v5.79 STRUCTURAL FIX: The SD OTA block was moved to Line 1700+ 
  // after hardware (SD/SPIFFS) initialization is actually verified.

  if (SPIFFS.exists("/firmware.doc")) {
    // v5.83: Using standardized global last_fw_ver[32]

    File verTemp = SPIFFS.open("/firmware.doc", FILE_READ);
    if (!verTemp) {
      debugln("Failed to open firmware.doc for reading");
    } else { // v7.67: Guard against null file dereference
      char temp_buf[64];
      int r = verTemp.readBytesUntil('\n', temp_buf, sizeof(temp_buf)-1);
      temp_buf[r] = '\0';
      trim_whitespace(temp_buf);
      strncpy(last_fw_ver, temp_buf, sizeof(last_fw_ver)-1);
      verTemp.close();
    }
    char unit_doc[32], last_doc[32];
    unit_doc_name(UNIT_VER, unit_doc, sizeof(unit_doc));
    unit_doc_name(last_fw_ver, last_doc, sizeof(last_doc));
    if (strcmp(unit_doc, last_doc)) {
      debugf("[BOOT] Firmware in SPIFFS: %s\n", last_fw_ver);
      debugf("[BOOT] Current binary: %s\n", UNIT_VER);
      debugln("Updating firmware.doc to current version ...");
      debugln();
      File verTemp1 = SPIFFS.open("/firmware.doc", FILE_WRITE);
      if (!verTemp1) {
        debugln("Failed to open firmware.doc for writing");
      } else { // v7.67: Guard null deref
        verTemp1.print(unit_doc);   // v7.01: in the form 6.64 and older read (unit_doc_name)
        verTemp1.close();
      }
      debug("Firmware ver stored in SPIFFS is ");
      debugln(unit_doc);
      
      // v5.67: Differentiate between a simple OTA patch (TRG -> TRG) and a cross-architecture flash (TWS -> TRG)
      // v7.01: on the old-form names, so TRG9 (6.64) and TRGE (7.01) are the same type
      const char *p1 = strchr(unit_doc, '-');
      const char *p2 = strchr(last_doc, '-');
      bool isCrossFlash = true;
      if (p1 && p2) {
          int len1 = p1 - unit_doc;
          int len2 = p2 - last_doc;
          if (len1 == len2 && strncmp(unit_doc, last_doc, len1) == 0) {
              isCrossFlash = false;
          }
      }

      if (isCrossFlash) {
          debugln("[OTA] CROSS-FLASH DETECTED (Different config type). Automating factory wipe...");
          SPIFFS.remove("/unsent.txt");
          SPIFFS.remove("/unsent_pointer.txt");
          SPIFFS.remove("/ftpunsent.txt");

          File root = SPIFFS.open("/"); 
          File file = root.openNextFile();
          while(file) {
              char n[64];
              strncpy(n, file.name(), sizeof(n)-1); n[sizeof(n)-1] = '\0';
              if (!(strcmp(n, "station.txt") == 0 || strcmp(n, "rf_fw.txt") == 0 || 
                    strcmp(n, "station.doc") == 0 || strcmp(n, "rf_res.txt") == 0 || 
                    strcmp(n, "firmware.doc") == 0 || strcmp(n, "sd_fw_md5.txt") == 0 ||
                    strcmp(n, "sd_fw_img.txt") == 0 ||
                    strcmp(n, "sd_fw_ver.txt") == 0)) {
                  debugf("[OTA] Removing incompatible structure: %s\n", n);
                  char full_path[128];
                  if (n[0] == '/') strncpy(full_path, n, sizeof(full_path)-1);
                  else snprintf(full_path, sizeof(full_path), "/%s", n);
                  full_path[sizeof(full_path)-1] = '\0';
                  SPIFFS.remove(full_path);
              }
              file.close(); file = root.openNextFile();
          }
          root.close();
          debugln("[OTA] Wipe complete.");
          day_cum_wipe(); // v7.02: station type changed, records wiped: the day's total starts at 0
          // v6.56: the rain/wind counters are reset only with a cross-flash (their meaning
          // changes with the station type). A same-type update (OTA or SD) keeps them: the
          // restart is warm and the counters stay valid, and resetting them lost the tips
          // counted since the last slot (OTA installs right after a slot).
          // RF
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
          rf_count.val = 0;
          rf_value = 0;
          total_rf_pulses_32 = 0;      // v5.78: Reset accumulator to prevent jump
          last_raw_rf_count = 0;       // v5.78: Reset anchor to 0
          last_sched_rf_pulses_32 = 0; // v5.78: Reset scheduler anchor
#endif

          // TWS
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
          wind_count.val = 0; // Making the count as 0
          total_wind_pulses_32 = 0;      // v5.78: Reset accumulator to prevent jump
          last_raw_wind_count = 0;       // v5.78: Reset anchor to 0
          last_sched_wind_pulses_32 = 0; // v5.78: Reset scheduler anchor
#endif
      } else {
          debugln("[OTA] Minor version update detected. Preserving backlog data intact.");
      }

    }
  } else {
    // Create firmware.doc if missing (Fresh install)
    debugln("firmware.doc not found, creating default...");
    File verTemp1 = SPIFFS.open("/firmware.doc", FILE_WRITE);
    if (verTemp1) {
      char unit_doc[32];
      unit_doc_name(UNIT_VER, unit_doc, sizeof(unit_doc));   // v7.01: the form 6.64 and older read
      verTemp1.print(unit_doc);
      verTemp1.close();
    }
  }

  // v6.77: Atomic DOTA - Only update if binary AND ready flag exist
  if (SPIFFS.exists("/firmware.bin")) {
    if (!SPIFFS.exists("/firmware.ready")) {
      debugln(
          "[OTA] [ERR] Found partial firmware.bin without ready flag. Deleting.");
      SPIFFS.remove("/firmware.bin");
    } else {
      File firmware = SPIFFS.open("/firmware.bin");
      if (firmware) {
        // v6.81: Verify Magic Byte (0xE9) before starting
        int firstByte = firmware.read();
        if (firstByte != 0xE9) {
          debugf1("[OTA] [ERR] CORRUPT! Magic byte is 0x%02X (Expected 0xE9). "
                  "Aborting.\n",
                  firstByte);
          firmware.close();
          SPIFFS.remove("/firmware.bin");
          SPIFFS.remove("/firmware.ready");
          // v6.56 C-2: was "return;", which left setup() before any task was
          // created; loop() then never slept. The bad file is gone, so restart.
          delay(200);
          ESP.restart();
        }
        firmware.seek(0); // Reset to start for writeStream

        debugln("Found!");
        debugln("Try to update!");
        esp_task_wdt_reset(); // WDT

        Update.onProgress(progressCallBack);

        Update.begin(firmware.size(), U_FLASH);
        Update.writeStream(firmware);
        if (Update.end()) {
          debugln("Update finished!");
          File firm = SPIFFS.open("/firmware.doc", FILE_WRITE);
          if (firm) {
            char unit_doc[32];
            unit_doc_name(UNIT_VER, unit_doc, sizeof(unit_doc));   // v7.01: the form 6.64 and older read
            firm.print(unit_doc);
            firm.close();
          }
          diag_fw_just_updated = true;
          delay(2000);
        } else {
          char err_buf[128];
          strncpy(err_buf, Update.errorString(), sizeof(err_buf) - 1);
          err_buf[sizeof(err_buf) - 1] = '\0';
          debugf1("[OTA] Update FAILED in setup: %s\n", err_buf);

          // Dump first 32 bytes and last 32 bytes for debugging
          firmware.seek(0);
          debug("[OTA DEBUG] First 32 bytes: ");
          for (int i = 0; i < 32; i++)
            debugf1("%02X ", firmware.read());
          debugln();

          int fsize = firmware.size();
          firmware.seek(fsize > 32 ? fsize - 32 : 0);
          debug("[OTA DEBUG] Last 32 bytes: ");
          for (int i = 0; i < 32; i++)
            debugf1("%02X ", firmware.read());
          debugln();

          Preferences p;
          p.begin("ota-track", false);
          int cnt = p.getInt("fail_cnt", 0) + 1;
          p.putInt("fail_cnt", cnt);
          p.putString("fail_res", err_buf);
          p.end();
        }

        firmware.close();

        // ONLY DELETE IF SUCCESSFUL OR CORRUPT MAGIC BYTE (handled earlier)
        if (diag_fw_just_updated) {
          if (SPIFFS.exists("/firmware.bin")) {
            if (SPIFFS.remove("/firmware.bin")) {
              debugln("Firmware removed succesfully!");
            }
          }
          if (SPIFFS.exists("/firmware.ready")) {
            SPIFFS.remove("/firmware.ready");
          }
        } else {
          debugln(
              "Firmware update failed, keeping /firmware.bin for analysis.");
          if (SPIFFS.exists("/firmware.ready")) {
            SPIFFS.remove("/firmware.ready");
          }
        }

        delay(500); // TRG8-3.0.5g reduced from 2secs to 500ms
        if (diag_fw_just_updated) keep_state_invalidate();   // v7.02: another image boots next
        ESP.restart();
      }
    }
  }

  // RF Resolution Change Cleanup
  if (rf_res_changed) {
    debugln("Resolution changed. Cleaning up data files...");
    // 1. Get current date from RTC
    DateTime now = rtc.now();
    int currentDay = now.day();
    int currentMonth = now.month();
    int currentYear = now.year();

    // 2. Determine rf_close_date (same logic as scheduler)
    int rf_day = currentDay, rf_month = currentMonth, rf_year = currentYear;
    int sn = (now.hour() * 4 + now.minute() / 15 + 61) % 96;
    if (sn <= 60) {
      // Inline next_date logic
      int daysInMonth[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
      if ((rf_year % 4 == 0 && rf_year % 100 != 0) || (rf_year % 400 == 0))
        daysInMonth[2] = 29;
      rf_day++;
      if (rf_day > daysInMonth[rf_month]) {
        rf_day = 1;
        rf_month++;
        if (rf_month > 12) {
          rf_month = 1;
          rf_year++;
        }
      }
    }

    // 3. Construct and Delete today's file
    char today_file[50];
    snprintf(today_file, sizeof(today_file), "/%s_%04d%02d%02d.txt",
             station_name, rf_year, rf_month, rf_day);
    if (SPIFFS.exists(today_file)) {
      debug("Deleting present day file: ");
      debugln(today_file);
      SPIFFS.remove(today_file);
    }

    // 4. Delete unsent files
    SPIFFS.remove("/unsent.txt");
    SPIFFS.remove("/ftpunsent.txt");
    SPIFFS.remove("/signature.txt");

    // 5. Reset ULP counters and calibration state
    SPIFFS.remove("/calib.txt");
    calib_year = 0; calib_month = 0; calib_day = 0; calib_sts = 0;
    calib_text[0] = '\0'; // Clear display string so LCD shows "PRESS SET" after reboot
    rf_count.val = 0;
    wind_count.val = 0;
    // v5.57 Fix: Sync 32-bit accumulator anchors immediately after zeroing ULP
    // counters, otherwise the next cycle delta = (new_raw - old_anchor) which
    // can be a huge spurious number (treated as noise, but cleaner to prevent).
    last_raw_rf_count = 0;
    last_sched_rf_pulses_32 = total_rf_pulses_32;
    day_cum_wipe(); // v7.02: resolution changed, today's file deleted: the day's total starts at 0
    debugln("Cleanup complete. Starting fresh.");
  }
  // If the same task caused a stack overflow 3+ consecutive times (persisted in RTC RAM),
  // skip recreating it this boot to break the reboot loop.
  // The counter resets to 0 on a POWERON_RESET (fresh power cycle).
  bool skip_gprs_task      = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "gprsTask",      15) == 0);
  bool skip_scheduler_task = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "schedulerTask", 15) == 0);
  bool skip_rtc_task       = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "rtcReadTask",   15) == 0);
  bool skip_lcd_task       = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "lcdkeypadTask", 15) == 0);
  bool skip_temphum_task   = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "tempHumTask",   15) == 0);
  bool skip_ws_task        = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "windSpeedTask", 15) == 0);
  bool skip_wd_task        = (diag_crash_count >= 3 && strncmp(diag_crash_task_rtc, "windDirectio",  15) == 0); // truncated to 15 chars

  if (diag_crash_count >= 3) {
    debugf("[BOOT] [WARN] CRASH LOOP GUARD: Task '%s' crashed %d times. Skipping task.\n",
           diag_crash_task_rtc, diag_crash_count);
  }

  // v7.95: CRITICAL RACE FIX — Initialize ULP and anchors BEFORE creating tasks.
  // This prevents the scheduler from reading uninitialized ULP RAM or stale 
  // [ULP Preservation]: Preserve ULP pulse counts on Deep Sleep, SW Reset, and HW Reset.
  // Only reset counts to 0 on cold Power-On Reset (POWERON_RESET).
  uint16_t preserved_rf = (rr == POWERON_RESET) ? 0 : rf_count.val;
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  uint32_t preserved_wind = (rr == POWERON_RESET) ? 0 : wind_count.val;
#endif

  debugf("[ULP] Sampling Period set to %dus (%dHz)\n", ULP_WAKEUP_TC, 1000000/ULP_WAKEUP_TC);
  ULP_COUNTING(ULP_WAKEUP_TC);
  debugln("ULP Program loaded and started.");

  // Safely restore the physical counts back into the fresh ULP memory block
  rf_count.val = preserved_rf;
#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  wind_count.val = preserved_wind;
#endif

  // v7.94: FINAL HARDWARE ANCHOR
  // We MUST anchor the 'last_raw' counters to the CURRENT hardware state
  // AFTER any ULP code loads or version-based resets.
  // v7.02: the anchors are kept next to the ULP counters (globals.h U_KEEP_*), so a restart of any kind
  // (ESP.restart on SIM ERROR / no registration / healer, crash, watchdog, brownout, OTA or SD install)
  // goes on from the last slot: no tip is counted twice and none is lost. Before 7.02 they were
  // RTC_DATA_ATTR, which the bootloader reloads as 0 on every reset but a deep-sleep wake, while the
  // counters keep every tip since power-on: the next slot added all of them again (seen 25/11/2026 on
  // 001992 +6 mm and 001982 +5.5 mm every 3 h with the SIM out). Re-anchored to the hardware only when
  // the kept words are not valid (power-on, first start of 7.02, back from another image) or not sane.
  bool anchor_now = !keep_ok;
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
  if (!anchor_now) {
    const uint32_t pending_rf = keep_rf_pending(rf_count.val);
    if (pending_rf > 5000) {   // the slot noise cap: not tips
      debugf("[BOOT] [WARN] Kept rain anchor not sane (%lu tips pending). Re-anchoring.\n",
             (unsigned long)pending_rf);
      anchor_now = true;
    }
  }
#endif
  if (anchor_now) {
    total_wind_pulses_32 = 0;
    last_sched_wind_pulses_32 = 0;
    total_rf_pulses_32 = 0;
    last_sched_rf_pulses_32 = 0;
    last_raw_wind_count = wind_count.val;
    last_raw_rf_count = rf_count.val;
    debugf2("[BOOT] ULP Anchors Synced: Wind=%u, Rain=%u\n", last_raw_wind_count, last_raw_rf_count);
  } else {
    debugf2("[BOOT] Kept ULP Anchors (reason %d). Wind=%u, Rain=%u, tips since last slot=%u\n", (int)rr,
            last_raw_wind_count, last_raw_rf_count, (unsigned)(uint16_t)(rf_count.val - last_raw_rf_count));
  }

  xTaskCreatePinnedToCore(rtcRead, "rtcReadTask", 8192, NULL, 2, &rtcRead_h,
                          1); // Core 1
  if (!skip_scheduler_task) {
    xTaskCreatePinnedToCore(scheduler, "schedulerTask", 14336, NULL, 2,
                            &scheduler_h, 1);
  } else {
    scheduler_h = NULL;
    debugln("[BOOT] schedulerTask SKIPPED (crash-loop guard).");
  }
  if (!skip_gprs_task) {
    xTaskCreatePinnedToCore(gprs, "gprsTask", 16384, NULL, 2, &gprs_h,
                            0); // Core 0
  } else {
    gprs_h = NULL;
    debugln("[BOOT] gprsTask SKIPPED (crash-loop guard). Data-store-only mode.");
    // Advance sync state so sleep logic doesn't wait for GPRS forever
    sync_mode = eHttpStop;
  }

  //    #if DEBUG == 1
  //        xTaskCreatePinnedToCore(stackMonitor, "StackMonitor", 2048, NULL,
  //        1, NULL, 1);
  //    #endif

#if (SYSTEM == 1) || (SYSTEM == 2) || (SYSTEM == 3)
  // #7: Smart Task Creation - Only spawn tasks if sensors were found in
  // initialize_hw
  if ((hdcType != HDC_UNKNOWN || bmeType != BME_UNKNOWN) && !skip_temphum_task) {
    xTaskCreatePinnedToCore(tempHum, "tempHumTask", 4096, NULL, 2, &tempHum_h,
                            1); // Core 1
  } else {
    tempHum_h = NULL;
    if (skip_temphum_task) debugln("[BOOT] tempHumTask SKIPPED (crash-loop guard).");
    else debugln("[BOOT] No T/H sensor (HDC or BME). tempHumTask NOT created.");
  }

  // v5.50: Only spawn bmeTask if Pressure is enabled AND this is a TWS-AP
  // unit
  bool pressure_supported =
      ((SYSTEM == 1 && strstr(UNIT, "KSNDMC_TWS-AP") != NULL) || SYSTEM == 3);
  if (bmeType == BME_280 && ENABLE_PRESSURE_SENSOR == 1 && pressure_supported) {
    xTaskCreatePinnedToCore(bmeTask, "bmeTask", 4096, NULL, 2, &bmeTask_h,
                            1); // Core 1
  } else {
    bmeTask_h = NULL;
    if (bmeType == BME_280) {
      debugln("[BOOT] BME280 found but Pressure Task DISABLED per "
              "configuration/unit type.");
    } else {
      debugln("[BOOT] BME280 not found. bmeTask NOT created.");
    }
  }

  if (!skip_ws_task) {
    xTaskCreatePinnedToCore(windSpeed, "windSpeedTask", 4096, NULL, 2,
                            &windSpeed_h, 1); // Core 1
  } else {
    windSpeed_h = NULL;
    debugln("[BOOT] windSpeedTask SKIPPED (crash-loop guard).");
  }
  if (!skip_wd_task) {
    xTaskCreatePinnedToCore(windDirection, "windDirectionTask", 4096, NULL, 2,
                            &windDirection_h, 1); // Core 1
  } else {
    windDirection_h = NULL;
    debugln("[BOOT] windDirectionTask SKIPPED (crash-loop guard).");
  }
#endif

  if (wired == 1 && !skip_lcd_task) {
    if (lcdkeypad_h == NULL) {
      if (xTaskCreatePinnedToCore(lcdkeypad, "lcdkeypadTask", 6144, NULL, 3,
                                  &lcdkeypad_h, 0) != pdPASS) {
          debugln("[BOOT] [ERR] lcdkeypadTask creation failed.");
      }
    }
    if (wakeup_reason_is != timer) {
      digitalWrite(32, HIGH);
      delay(100);
    }
  } else if (wired == 1) {
    lcdkeypad_h = NULL;
    debugln("[BOOT] lcdkeypadTask SKIPPED (crash-loop guard).");
  }

  //    }

  // attachInterrupt(27, ext0_isr, FALLING); // DISABLE: Conflicts with ULP
  // Counting on Pin 27. ULP handles counting.
  debugln("ULP Counting Enabled (attachInterrupt 27 Disabled).");
  delay(1000);
  set_sys_status("IDLE");
  initial_boot_complete = true;
  show_now = 1;

  // Should be called only after getting the correct RF count from SPIFF. If
  // no RF is present, make rf_count.val = 0 and call this ()

  // REVERTED to AIO9_3.0 logic: Always load/restart ULP on setup to ensure counting is active.
  // v5.66 CRITICAL FIX: We MUST preserve the ULP's counted values before re-loading the code,
  // otherwise the injection permanently zeroes out any physical tips that fell during Deep Sleep
  // or right before an EXT_CPU_RESET crash!

  // Final cleanup of boot flags
  if (healer_reboot_in_progress) {
      set_healer_reboot(false);
  }

  // Pet the watchdog one last time during setup
  esp_task_wdt_reset();
}

volatile bool sd_ota_lcd_active = false;
static int last_lcd_percent = -1;

// v7.01: the SD card firmware update is in sd_fw_update.ino (keypad SD FW UPDATE only)

void progressCallBack(size_t currSize, size_t totalSize) {
  debugf2("CALLBACK:  Update process at %d of %d bytes...\n", currSize,
            totalSize);
  if (sd_ota_lcd_active && totalSize > 0) {
    int percent = (int)((currSize * 100) / totalSize);
    if (percent != last_lcd_percent && percent % 5 == 0) {
      last_lcd_percent = percent;
#if USE_NUVOTON_UI == 1
      char pBuf[17];
      snprintf(pBuf, sizeof(pBuf), "PROGRESS: %3d%%  ", percent);
      lcd.setCursor(0, 1);
      lcd.print(pBuf);
#else
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        char pBuf[17];
        snprintf(pBuf, sizeof(pBuf), "PROGRESS: %3d%%  ", percent);
        lcd.setCursor(0, 1);
        lcd.print(pBuf);
        xSemaphoreGive(i2cMutex);
      }
#endif
    }
  }
  vTaskDelay(1 / portTICK_PERIOD_MS); // Yield CPU to FreeRTOS scheduler & keep system alive during long flash writes
  esp_task_wdt_reset();
}

void initialize_hw() {
  set_sys_status("HW INIT");
  RESET_REASON rr = rtc_get_reset_reason(0);
  if (rr == DEEPSLEEP_RESET) {
      vTaskDelay(500 / portTICK_PERIOD_MS); // Warm wakeup: 500ms sufficient
  } else {
      vTaskDelay(1000 / portTICK_PERIOD_MS); // Cold boot: 1s sufficient for safety
  }

  // Setup Legacy ADC (To prevent driver_ng conflicts in Core 3.x)
  adc1_config_width(ADC_WIDTH_BIT_12);
  adc1_config_channel_atten(ADC1_CHANNEL_5, ADC_ATTEN_DB_11); // GPIO 33 (3.7V Battery)
#if USE_NUVOTON_UI == 1
  adc1_config_channel_atten(ADC1_CHANNEL_0, ADC_ATTEN_DB_11); // GPIO 36 (3.3V SENSOR_VP)
  adc2_config_channel_atten(ADC2_CHANNEL_8, ADC_ATTEN_DB_11); // GPIO 25 (Solar)
  adc2_config_channel_atten(ADC2_CHANNEL_4, ADC_ATTEN_DB_11); // GPIO 13 (2.7V Zener Ref)
  adc2_config_channel_atten(ADC2_CHANNEL_7, ADC_ATTEN_DB_11); // GPIO 27 (KEY_5 button analog check)
  read_and_calibrate_voltages();
#else
  adc2_config_channel_atten(ADC2_CHANNEL_8, ADC_ATTEN_DB_11); // GPIO 25 (Solar)
  // legacy solar startup read
  long solar_sum_init = 0;
  int solar_samples_init = 0;
  for (int i = 0; i < 10; i++) {
     int solar_raw_s;
     if (adc2_get_raw(ADC2_CHANNEL_8, ADC_WIDTH_BIT_12, &solar_raw_s) == ESP_OK) {
        solar_sum_init += solar_raw_s;
        solar_samples_init++;
     }
     delay(2);
  }
  if (solar_samples_init > 0) {
    solar = (float)solar_sum_init / solar_samples_init;
    solar_val = (solar / 4095.0) * 3.3 * 7.80;  // Calibrated solar panel multiplier
  }
#endif

  setCpuFrequencyMhz(80); // Step down early to save power during boot init
  WiFi.mode(WIFI_OFF);    // Ensure WiFi radio is OFF
  btStop();               // Ensure Bluetooth is OFF

#if DEBUG == 1
  Serial.begin(115200);
#endif
  // v7.06: CRITICAL! Expand UART RX buffer to 16KB so that incoming AT+HTTPREAD
  // data does not drop bytes when Update.write() blocks the CPU during flash
  // erase operations.
  SerialSIT.setRxBufferSize(16384);
  SerialSIT.begin(115200, SERIAL_8N1, 16, 17, false);

  Wire.begin(21, 22, 100000); // Increased to 100kHz for efficiency
  Wire.setTimeOut(I2C_TIMEOUT_MS);
  delay(100); // Reduced from 300ms as 100ms is sufficient for bus stability

#if (SYSTEM == 1 || SYSTEM == 2 || SYSTEM == 3)
  // Early init for sensor detection status
  // v6.50: Skip BME for TWS-RF (SYSTEM 2) as requested
  if (SYSTEM != 2) {
    initBME();
  }
  initHDC();
#endif

  // Keep Watchdog clear during mount operations
  esp_task_wdt_reset();

  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(I2C_MUTEX_WAIT_TIME)) == pdTRUE) {
    if (!rtc.begin()) {
      debugln("[BOOT] RTC: HARDWARE FAILED");
      diag_rtc_battery_ok = false;
    } else {
      if (!rtc.isrunning()) {
        debugln("[BOOT] RTC: BATTERY FAILED / CLOCK STOPPED");
        diag_rtc_battery_ok = false;
      } else {
        debugln("[BOOT] RTC: OK");
        diag_rtc_battery_ok = true;
      }
    }
    xSemaphoreGive(i2cMutex);
  }

  pinMode(32, OUTPUT);
  pinMode(26, OUTPUT);
  pinMode(27, INPUT_PULLUP);

  // Early GPRS Power-On: Turn modem VCC HIGH early at start of HW setup
  // so modem power rail & SIM card ATR stabilize in parallel while ESP32 mounts SPIFFS/SD/sensors.
  if (!(low_bat_mode_active && low_bat_skip_count > 0)) {
    digitalWrite(26, HIGH);
    debugln("[PWR] Pre-powering GPRS module for parallel SIM rail stabilization...");
  }

  bool spiffs_mounted = false;
  uint32_t chip_size = ESP.getFlashChipSize();
  hw_tag = (chip_size == 16*1024*1024) ? 'X' : ((chip_size == 8*1024*1024) ? 'H' : 'L');

  // Try normal mount first; if unformatted (-10025), end VFS handle and format automatically
  if (SPIFFS.begin(false, "/spiffs", 10, "spiffs")) {
    spiffs_mounted = true;
  } else {
    debugln("[BOOT] SPIFFS mount failed (-10025). Formatting filesystem...");
    SPIFFS.end();
    vTaskDelay(100 / portTICK_PERIOD_MS);
    if (SPIFFS.begin(true, "/spiffs", 10, "spiffs")) {
      spiffs_mounted = true;
      debugln("[BOOT] SPIFFS Formatted and Mounted Successfully!");
    }
  }

  if (!spiffs_mounted) {
    debugln("[BOOT] CRITICAL: SPIFFS failed to format/mount. Safe-mode enabled.");
    hw_tag = '!';
  } else {
    debugln("[BOOT] SPIFFS: OK");

    // v6.03: Atomic Recovery - Restore stranded .tmp files from power-fail
    if (!SPIFFS.exists("/gps_fix.txt") && SPIFFS.exists("/gps_fix.tmp")) {
        SPIFFS.rename("/gps_fix.tmp", "/gps_fix.txt");
        debugln("[FS] Recovered stranded gps_fix.tmp");
    }
    if (!SPIFFS.exists("/signature.txt") && SPIFFS.exists("/signature.tmp")) {
        SPIFFS.rename("/signature.tmp", "/signature.txt");
        debugln("[FS] Recovered stranded signature.tmp");
    }
    // v7.02: a backlog trim (pruneFile) cut by a power loss between deleting /unsent.txt and
    // renaming its trimmed copy. Recovered here, before anything appends: the scheduler creates
    // a new /unsent.txt first and the copy (the real backlog) was then orphaned for good, and
    // the old pointer made the new file look fully sent. The copy is complete once the
    // original is gone; if both exist the original is intact.
    if (SPIFFS.exists("/unsent.txt.ptr")) {
      if (!SPIFFS.exists("/unsent.txt")) {
        if (SPIFFS.rename("/unsent.txt.ptr", "/unsent.txt")) {
          save_unsent_pointer_locked(0);   // the trimmed copy starts at the first unsent record
          debugln("[FS] Recovered the backlog from an interrupted trim");
        }
      } else {
        SPIFFS.remove("/unsent.txt.ptr");
      }
    }

    // v5.80: Trim Recovery (Adoption of stranded data after power-cut)
    if (!SPIFFS.exists("/unsent.txt") && SPIFFS.exists("/trim.tmp")) {
        SPIFFS.rename("/trim.tmp", "/unsent.txt");
        debugln("[FS] Recovered stranded trim.tmp -> unsent.txt");
    }
    if (!SPIFFS.exists("/ftpunsent.txt") && SPIFFS.exists("/ftptrim.tmp")) {
        SPIFFS.rename("/ftptrim.tmp", "/ftpunsent.txt");
        debugln("[FS] Recovered stranded ftptrim.tmp -> ftpunsent.txt");
    }
    
    // v5.80: Pointer Recovery
    if (!SPIFFS.exists("/unsent_pointer.txt") && SPIFFS.exists("/ptr.tmp")) {
        SPIFFS.rename("/ptr.tmp", "/unsent_pointer.txt");
        debugln("[FS] Recovered stranded ptr.tmp -> unsent_pointer.txt");
    }

    // v5.85: [Emergency Purge] - Clear orphan KWD files if they pile up at boot (Crash Recovery)
    int kwd_count = 0;
    File rootDir = SPIFFS.open("/");
    if (rootDir) {
        File f = rootDir.openNextFile();
        while(f) {
            char n[64];
            strncpy(n, f.name(), sizeof(n)-1); n[sizeof(n)-1] = '\0';
            int nLen = strlen(n);

            if (strstr(n, ".kwd") != NULL || strstr(n, ".swd") != NULL) {
                kwd_count++;
                if (kwd_count > 1) { // v5.85.1: Remove all but 1
                   f.close();
                   char full_path[128];
                   if (n[0] == '/') strncpy(full_path, n, sizeof(full_path)-1);
                   else snprintf(full_path, sizeof(full_path), "/%s", n);
                   full_path[sizeof(full_path)-1] = '\0';
                   SPIFFS.remove(full_path);
                   debugf("[FS] Emergency Boot Purge: %s\n", n);
                } else f.close();
            } else if (nLen >= 17 && (strcmp(n + nLen - 4, ".txt") == 0)) {
                // [HR-M02] Precise Migration Purge: Only target legacy 4-digit ID logs
                int offset = (n[0] == '/') ? 1 : 0;
                if (nLen == (17 + offset) && strncmp(n + offset + 4, "_20", 3) == 0) {
                    f.close();
                    char full_path[128];
                    if (n[0] == '/') strncpy(full_path, n, sizeof(full_path)-1);
                    else snprintf(full_path, sizeof(full_path), "/%s", n);
                    full_path[sizeof(full_path)-1] = '\0';
                    SPIFFS.remove(full_path);
                    debugf("[FS] Legacy Migration Purge: %s\n", n);
                } else f.close();
            } else f.close();
            f = rootDir.openNextFile();
        }
        rootDir.close();
    }
  }

  // v5.88 Fix: Always update the DELETE DATA label, regardless of SPIFFS health.
  // Shows 'H' (healthy 8MB), 'X' (16MB), 'L' (4MB), or '!' (SPIFFS failed/repair needed)
  snprintf(ui_data[FLD_DELETE_DATA].topRow, sizeof(ui_data[FLD_DELETE_DATA].topRow),
           "DELETE DATA?   %c", hw_tag);

  // v5.89: Hardened SD Initialization (Multi-frequency + Pin Fallback)
  int sd_pins[] = {5, 13};
  uint32_t sd_freqs[] = {4000000, 16000000, 40000000};
  bool found_sd = false;
  
  for (int p = 0; p < 2; p++) {
    int cs_pin = sd_pins[p];
    for (int f = 0; f < 3; f++) {
      uint32_t freq = sd_freqs[f];
      SD.end();
      SPI.end();
      SPI.begin(18, 19, 23, cs_pin);
      
      for (int retry = 1; retry <= 3; retry++) {
        if (SD.begin(cs_pin, SPI, freq)) {
          debugf("[BOOT] SD Card: OK on Pin %d @ %dMHz (Attempt %d)\n", cs_pin, (int)(freq / 1000000), retry);
          found_sd = true;
          sd_card_ok = 1;
          break;
        }
        vTaskDelay(50 / portTICK_PERIOD_MS);
      }
      if (found_sd) break;
    }
    if (found_sd) break;
  }

  if (!found_sd) {
    debugln("[BOOT] SD Card: FAILED (Check Pin/Card/Socket)");
    sd_card_ok = 0;
  }

  // Watchdog is already configured at the start of setup() with a safe 120s timeout
  esp_task_wdt_reset();

  if (SYSTEM != 2) {
    if (bmeType == BME_280) {
      debugln("[BOOT] BME280: OK");
    } else {
      debugln("[BOOT] BME280: NOT FOUND");
    }
  }

  if (hdcType != HDC_UNKNOWN) {
    debugln("[BOOT] HDC Sensor: OK");
  } else {
    debugln("[BOOT] HDC Sensor: NOT FOUND");
  }

#if (SYSTEM == 0 || SYSTEM == 2 || SYSTEM == 3)
  debugln("[BOOT] Rainfall Counter: OK");
#endif

  debugln("[BOOT] Hardware Initialized.");

  // v7.01 (24 Nov 2026): firmware on the SD card is installed only from the keypad (SD FW UPDATE, then
  // SET to confirm), as on the LPC units. Up to 6.64 the card was checked at every start, including each
  // 15-minute wake, so a firmware.bin left on the logging card could undo an OTA update by itself.
  if (sd_card_ok && (SD.exists("/firmware.bin") || SD.exists("/FIRMWARE.BIN") || SD.exists("/Firmware.bin"))) {
    debugln("[SD] firmware.bin on the card: installed only from the keypad (SD FW UPDATE).");
  }

  last_activity_time = millis(); // v5.85: Trigger safety heartbeat starting now
  last_key_time = millis(); // v5.79: Prevent UI ghosting on first session
}

void loop() {
  /*
   * eHTTPStop : When SIM error or SIGNAL issue ot REG issue (wont service
   * SMS) but will store current record to unsent_file) eSMSStop : After HTTP
   * is over, SMS starts regardless of whether HTTP went through or not. after
   * SMS, it issues this eExceptionHandled : This is when resync_time is
   * triggered inside rtcTask
   */

  // WiFi is now manually triggered via the LCD menu.
  // We no longer aggressively auto-start the Access Point here on EXT0
  // wakeups.
  bool safe_to_sleep_sync = false;
  
  int snap_min, snap_sec, snap_hr;
  portENTER_CRITICAL(&rtcTimeMux);
  snap_min = current_min;
  snap_sec = current_sec;
  snap_hr  = current_hour;
  portEXIT_CRITICAL(&rtcTimeMux);

  int seconds_to_next_15 = (15 - (snap_min % 15)) * 60 - snap_sec;
  bool too_close_to_slot = (seconds_to_next_15 < 45);

  // v6.08: Unprocessed-Slot Guard
  // If the scheduler just finished processing slot N (duplicate or otherwise)
  // but the RTC has now advanced to slot N+1 that hasn't been logged yet,
  // block sleep so the scheduler loop can run for the new slot.
  // Scenario: boot at xx:58, process sampleNo=12 (dup), RTC ticks to xx:00 
  // (sampleNo=13), loop() wrongly sleeps for 15 min → sample 13 missed.
  {
    int loop_slot_total = (snap_hr * 60 + (snap_min / 15) * 15);
    int loop_sample_idx = (snap_hr * 4 + snap_min / 15 + (60 + 1)) % 96;
    if (loop_sample_idx != last_processed_sample_idx && !too_close_to_slot) {
      too_close_to_slot = true; // New unprocessed slot — keep awake for scheduler
      static int last_printed_slot = -1;
      if (last_printed_slot != loop_sample_idx) {
        last_printed_slot = loop_sample_idx;
        debugf("[PWR] Unprocessed slot %d detected (last=%d). Holding awake for scheduler.\n",
               loop_sample_idx, last_processed_sample_idx);
      }
    }
  }

  portENTER_CRITICAL(&syncMux);
  safe_to_sleep_sync = ((sync_mode == eHttpStop) || (sync_mode == eSMSStop) || (sync_mode == eExceptionHandled)) && !too_close_to_slot;
  bool snap_schedulerBusy = __atomic_load_n(&schedulerBusy, __ATOMIC_ACQUIRE); // v5.74 Fix #2: snapshot inside syncMux for atomicity
  portEXIT_CRITICAL(&syncMux);

  // v5.85: P7 - Dynamic Sleep Optimization (5s -> 2s for timer wakeups)
  uint32_t min_awake_ms = (wakeup_reason_is == ext0) ? 5000 : 2000;
  
  // v5.76.2: Mutex-Aware Sleep Guard (Total Race Prevention)
  // Check the actual semaphore handles to ensure no task is currently holding 
  // the modem or file system, regardless of high-level boolean flag state.
  bool modemIsBusy = (uxSemaphoreGetCount(modemMutex) == 0);
  bool fsIsBusy = (uxSemaphoreGetCount(fsMutex) == 0);

  // v6.56 M-1: hung-task recovery. It used to sit inside the sleep gate, which only
  // opens when both mutexes are free, so "mutex held too long" could never be seen.
  // A lock held without a break for LOCKUP_REBOOT_MS (a normal slot with a full backlog
  // holds the modem for about 5 min) means a task is stuck: restart. Not while someone
  // is using the LCD or WiFi, or during an OTA write.
  {
    static uint32_t busy_since_ms = 0;
    if (!(modemIsBusy || fsIsBusy)) {
      busy_since_ms = 0;
    } else if (busy_since_ms == 0) {
      busy_since_ms = millis() | 1;
    } else if (millis() - busy_since_ms > LOCKUP_REBOOT_MS && !ota_writing_active &&
               !wifi_active && lcdkeypad_start == 0) {
      debugf("[PWR] LOCKUP RECOVERY: %s mutex held for over %lu min. Forcing Reboot...\n",
             modemIsBusy ? "modem" : "fs", (unsigned long)(LOCKUP_REBOOT_MS / 60000));
      set_healer_reboot(true); // Keep the counters across the restart
      vTaskDelay(500 / portTICK_PERIOD_MS);
      ESP.restart();
    }
  }

  // v7.03 (audit H-1): a busy flag stuck without a lock held (httpInitiated, schedulerBusy,
  // health_in_progress, a manual SMS/GPS request, sync_mode) kept the sleep gate below shut, and
  // the 24 h restart and the 5-min safety valve both sit inside that gate: the unit stayed awake
  // until its battery was flat. No real session is this long (OTA ~11 min, backlog ~8 min), and
  // since 7.02 a restart keeps every reading and the rain. Only a time check while awake: costs
  // nothing in deep sleep. A held lock is left to the LOCKUP RECOVERY above.
  if (millis() > AWAKE_MAX_MS && !modemIsBusy && !fsIsBusy && !ota_writing_active &&
      !sd_fw_installing && !wifi_active && (millis() - last_key_time > AWAKE_KEY_IDLE_MS)) {
    debugf("[PWR] AWAKE RECOVERY: awake %lu min with nothing running. Restarting...\n",
           (unsigned long)(millis() / 60000));
    set_healer_reboot(true); // Keep the counters across the restart
    vTaskDelay(500 / portTICK_PERIOD_MS);
    ESP.restart();
  }

  // v5.85: Ghost-UI Safety Override
  // If we woke up by TIMER (scheduled) and all communicating tasks are DONE, 
  // we do not wait for the LCD to timeout (modem current noise can trigger it).
  // v5.79: Hardened Ghost-UI logic to check recently-pressed keys (last_key_time) 
  // AND protect active manual tasks (Calibration, Manual Syncs, OTA).
  bool manualTaskActive;
  portENTER_CRITICAL(&syncMux);
  manualTaskActive = (pending_manual_status || pending_manual_gps || ota_writing_active || (calib_flag == 1) || (cur_mode == eEditOn));
  portEXIT_CRITICAL(&syncMux);

  bool uiIsGhosting = (wakeup_reason_is != ext0 && lcdkeypad_start == 1 && !manualTaskActive && (millis() - last_key_time > 60000) && (millis() > 60000));

  if ((millis() > min_awake_ms) &&
      safe_to_sleep_sync &&
      !modemIsBusy && !fsIsBusy &&
      (lcdkeypad_start == 0 || uiIsGhosting) && (wifi_active == false) &&
      (__atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE) == false) && (health_in_progress == false) &&
      (snap_schedulerBusy == false) && (gprs_started == false || sync_mode == eHttpStop) &&
      (pending_manual_status == false) && (pending_manual_gps == false) &&
      (force_delete_data == false) &&
      (ota_writing_active == false)) {


    // v5.55 SAFETY VALVE: Total Communication Blackout Recovery
    // If the system has failed for 96 consecutive cycles (24 hours), assume 
    // Modem/ESP peripheral state is corrupted and force a hard system reboot.
    // v5.68 Fix: Threshold increased from 8 to 96 to prevent infinite reboot
    // loops during sustained rural cellular network outages.
    // v6.56 M-1: counted per slot (heal_undelivered_slots), not per HTTP failure: a
    // modem that never registers never failed an HTTP send, so it was never counted.
    if (heal_undelivered_slots >= HEAL_REBOOT_SLOTS) {
       debugln("[HEAL] CRITICAL: 96 slots in a row with nothing delivered (24h). Forcing System Recovery Reboot...");
       heal_undelivered_slots = 0; // Once per 24 h at most during a real outage
       diag_consecutive_http_fails = 0;
       set_healer_reboot(true); // v5.55: Protect counters
       vTaskDelay(2000 / portTICK_PERIOD_MS);
       ESP.restart();
    }

    // TIER 2 LIVE RACES: Mid-Slot Deep Sleep Race guard
    // Double-check the system hasn't just woken up in the last microsecond
    vTaskDelay(50 / portTICK_PERIOD_MS);
    
    // v5.78 Hardening: Consolidate Ghost-UI detection (Modem noise on GPIO 27)
    // v5.79: check for last_key_time and protect calibration to survive non-interactive sessions
    bool uiIsGhosting = (wakeup_reason_is != ext0 && lcdkeypad_start == 1 && !manualTaskActive && (millis() - last_key_time > 60000) && millis() > 60000);

    // v5.70: Catch any state changes during the 50ms yield (e.g. OTA started).
    bool sys_busy = false;
    portENTER_CRITICAL(&syncMux);
    bool race_sync_invalid = (sync_mode != eHttpStop && sync_mode != eSMSStop && sync_mode != eExceptionHandled);
    sys_busy = (snap_schedulerBusy || (gprs_started && sync_mode != eHttpStop) || health_in_progress || __atomic_load_n(&httpInitiated, __ATOMIC_ACQUIRE) || 
                force_delete_data || ota_writing_active || (lcdkeypad_start && !uiIsGhosting) || (wakeup_reason_is == ext0) || 
                wifi_active || race_sync_invalid || 
                pending_manual_status || pending_manual_gps);
    portEXIT_CRITICAL(&syncMux);

    if (sys_busy) {
        // v5.85: Final Safety Valve — Forced Duty Cycle Cap to protect battery.
        // Set to exactly 5 minutes 15 seconds (315000ms) to safely align with the 5-minute RF Calibration test.
        bool awake_cap_reached = (millis() > 315000); // 5 mins 15 secs absolute max
        bool idle_cap_reached = (millis() - last_activity_time > 180000); // 3 mins idle

        // v6.56 M-1: the hung-mutex restart moved to the top of loop() (it could
        // not be reached here: this gate needs both mutexes free).

        // v5.85: Ghost-UI Safety Override
        // If we woke up by TIMER (scheduled) and all communicating tasks are DONE, 
        // we should not let a 'ghost' LCD trigger (modem noise) keep the device awake 
        // for the full 3-minute idle timeout. If it's been > 60s and tasks are stop, SHUT DOWN.
        bool scheduled_wake = (wakeup_reason_is != ext0);
        bool forced_sleep_allowed = scheduled_wake && safe_to_sleep_sync && !manualTaskActive && (millis() - last_key_time > 60000) && (millis() > 60000);

        if ((lcdkeypad_start == 0 || forced_sleep_allowed || awake_cap_reached) && (awake_cap_reached || idle_cap_reached) && !too_close_to_slot) {
            debugln("[PWR] SAFETY VALVE: Duty-Cycle Cap or Forced Scheduled Sleep reached. Forcing Sleep...");
            // Force-reset all blockers
            portENTER_CRITICAL(&syncMux);
            gprs_started = false;
            sync_mode = eHttpStop;
            __atomic_store_n(&schedulerBusy, false, __ATOMIC_RELEASE);
            __atomic_store_n(&httpInitiated, false, __ATOMIC_RELEASE);
            health_in_progress = false;
            portEXIT_CRITICAL(&syncMux);
            http_ready = false; 
        } else {
            debugln("[PWR] Race Prevented: System became active during sleep delay. Aborting sleep.");
            return; // Re-enter the loop
        }
    }

    debugln("[PWR] All tasks done. Entering Deep Sleep...");
    esp_task_wdt_reset(); // Final pet before sleep
    start_deep_sleep();
  }

  esp_task_wdt_reset(); // Pet the watchdog for the loopTask
  vTaskDelay(500 / portTICK_PERIOD_MS); // v5.85: P5 - loop polling 100ms -> 500ms
}

void print_reset_reason(RESET_REASON reason) {
  debug("[BOOT] Reset Reason: ");
  switch (reason) {
  case 1:
    debugln("POWERON_RESET");
    break; /**<1, Vbat power on reset*/
  case 3:
    debugln("SW_RESET");
    break; /**<3, Software reset digital core*/
  case 4:
    debugln("OWDT_RESET");
    break; /**<4, Legacy watch dog reset digital core*/
  case 5:
    debugln("DEEPSLEEP_RESET");
    break; /**<5, Deep Sleep reset digital core*/
  case 6:
    debugln("SDIO_RESET");
    break; /**<6, Reset by SLC module, reset digital core*/
  case 7:
    debugln("TG0WDT_SYS_RESET");
    break; /**<7, Timer Group0 Watch dog reset digital core*/
  case 8:
    debugln("TG1WDT_SYS_RESET");
    break; /**<8, Timer Group1 Watch dog reset digital core*/
  case 9:
    debugln("RTCWDT_SYS_RESET");
    break; /**<9, RTC Watch dog Reset digital core*/
  case 10:
    debugln("INTRUSION_RESET");
    break; /**<10, Instrusion tested to reset CPU*/
  case 11:
    debugln("TGWDT_CPU_RESET");
    break; /**<11, Time Group reset CPU*/
  case 12:
    debugln("SW_CPU_RESET");
    break; /**<12, Software reset CPU*/
  case 13:
    debugln("RTCWDT_CPU_RESET");
    break; /**<13, RTC Watch dog Reset CPU*/
  case 14:
    debugln("EXT_CPU_RESET");
    break; /**<14, for APP CPU, reseted by PRO CPU*/
  case 15:
    debugln("RTCWDT_BROWN_OUT_RESET");
    break; /**<15, Reset when the vdd voltage is not stable*/
  case 16:
    debugln("RTCWDT_RTC_RESET");
    break; /**<16, RTC Watch dog reset digital core and rtc module*/
  default:
    debugln("NO_MEAN");
  }

  get_chip_id();
  uint32_t chip_size = ESP.getFlashChipSize(); 
  debugf("[BOOT] Chip ID: %s | Flash: %d MB\n", chip_id, chip_size / (1024 * 1024));
}

// ------------------------------------------------------------------------
// v7.02 restart-safe state (globals.h U_KEEP_*). Called once in setup, right after the reset reason
// is known and before anything reads these words. Returns true when the kept words are valid.
static void seed_th_by_hour() {
  // v5.60: time-of-day anchors for the temperature/humidity rescue until the sensor gives a reading
  int boot_hr = 10; // Default to mid-morning if RTC fails
  if (diag_rtc_battery_ok) {
    DateTime now = rtc.now();
    boot_hr = now.hour();
  }
  if (boot_hr >= 0 && boot_hr < 6) { // Night
    last_valid_temp = 18.0; last_valid_hum = 90.0;
  } else if (boot_hr >= 6 && boot_hr < 12) { // Morning
    last_valid_temp = 21.0; last_valid_hum = 78.0;
  } else if (boot_hr >= 12 && boot_hr < 18) { // Afternoon
    last_valid_temp = 24.5; last_valid_hum = 69.0;
  } else { // Evening
    last_valid_temp = 20.0; last_valid_hum = 86.0;
  }
}

// v7.02: the kept day total also goes to NVS (when it changes), for when the words are lost (power cut,
// install of a new image). Only ever used as a floor for the same MET day, never added.
static float dc_saved_v = -1.0f;
static uint32_t dc_saved_k = 0xFFFFFFFFu;
void day_cum_nvs_save() {
  const float v = rtc_daily_cum_rf;
  const uint32_t k = rtc_daily_cum_day;
  if (v == dc_saved_v && k == dc_saved_k) return;
  Preferences p;
  if (p.begin("daycum", false)) {
    p.putFloat("v", v);
    p.putUInt("k", k);
    p.end();
    dc_saved_v = v;
    dc_saved_k = k;
  }
}
void day_cum_wipe() {
  day_cum_clear();
  day_cum_nvs_save();
}

bool keep_state_init(int reset_reason) {
  const bool ok = keep_words_valid(reset_reason == POWERON_RESET);
  if (!ok) {
    keep_words_reset();   // anchors: set in setup() after the ULP program is loaded
    Preferences p;        // the day total from NVS (power cut, new image)
    if (p.begin("daycum", true)) {
      const uint32_t k = p.getUInt("k", 0);
      const float v = p.getFloat("v", 0.0f);
      p.end();
      if (k != 0 && v >= 0.0f && v <= RF_DAY_MAX) {
        day_cum_store(k, v);
        dc_saved_v = v;
        dc_saved_k = k;
      }
    }
  }
  // Seed when not valid (power-on, first start, garbage): what the TWS rescue uses until the sensor reads
  if (!keep_th_valid()) seed_th_by_hour();
  if (last_valid_wd < 0 || last_valid_wd >= 360) last_valid_wd = 0;
  if (diag_crash_count < 0 || diag_crash_count > 100) diag_crash_count = 0;
  diag_crash_task_rtc[15] = '\0';
  if ((RTC_SLOW_MEM[U_RF_HOLDOFF] & 0xFFFF) > RF_HOLDOFF_TICKS) RTC_SLOW_MEM[U_RF_HOLDOFF] = 0;   // rain hold-off
  return ok;
}

// Before restarting into another firmware image (OTA install or go-back, SD install): that image may
// not keep these words up to date, so this image must not trust them if it is started again later.
void keep_state_invalidate() {
  RTC_SLOW_MEM[U_KEEP_MAGIC] = 0;
}

// ------------------------------------------------------------------------
void ULP_COUNTING(uint32_t us) {
  // Clear ULP variables on Power-On reset only (Reason 1 or 14)
  // This prevents using garbage values from uninitialized RTC RAM.
  RESET_REASON reason = rtc_get_reset_reason(0);
  debug("[ULP] Init. HW Reason: ");
  debugln((int)reason);

  // v7.93: Only wipe on HARD Power-On (1). 
  if (reason == 1) {
    debugln("[ULP] Hard Power-On. Wiping ULP counters.");
    // v7.02: the debounce starts from the pins' real levels (keep_state.h ulp_rain_state_poweron):
    // assuming "high" counted a phantom tip when the bucket rested with its magnet on the reed.
    pinMode(34, INPUT);
    pinMode(35, INPUT);
    ulp_rain_state_poweron(digitalRead(34), digitalRead(35));
  } else {
    debug("[ULP] Warm Boot. Preserving Counters. RF=");
    debugln(rf_count.val);
    // Validate counters to detect memory corruption
    validate_ulp_counters();
  }

  // Force calib_mode_flag = 0 if /calib.txt is absent so normal RF counting is active
  if (!SPIFFS.exists("/calib.txt")) {
    calib_mode_flag.val = 0;
  }

  // RTC_SLOW_MEM[13] = 0; // REMOVED: Potential memory corruption source
  ulp_set_wakeup_period(0, us);
  // v7.02: the program is in ulp_rain_program.h (also run by bench/tests/test_ulp_rain.c)
  const ulp_insn_t ulp_rf[] = {
#include "ulp_rain_program.h"
  };
  static_assert(sizeof(ulp_rf) <= 512, "ULP program over the 512-byte ULP reserve");

  rtc_gpio_init(GPIO_NUM_2);
  rtc_gpio_set_direction(GPIO_NUM_2, RTC_GPIO_MODE_OUTPUT_ONLY);

  rtc_gpio_init(GPIO_NUM_34);
  rtc_gpio_set_direction(GPIO_NUM_34, RTC_GPIO_MODE_INPUT_ONLY);

  rtc_gpio_init(GPIO_NUM_35);
  rtc_gpio_set_direction(GPIO_NUM_35, RTC_GPIO_MODE_INPUT_ONLY);

  // [Task 2.1 Fix]: GPIO 34 & 35 are input-only and physically lack internal pull-up 
  // resistors on ESP32 silicon. rtc_gpio_pullup_en() natively does nothing for them.
  // Hardware PCB *MUST* have external 10k resistors installed, otherwise these lines
  // will float violently and cause false ULP pulse accumulation!

  size_t size = sizeof(ulp_rf) / sizeof(ulp_insn_t);
  ulp_process_macros_and_load(0, ulp_rf, &size);
  ulp_run(0);
}

// AIO_iter3 : Restructuring for scheduler to have all calculation for cumrf
// etc at the beginning.

/* wired = 1 : Integrated system
 * // SENSOR/PERIPHERAL
 * GPIO34 : RF - it if for rainfall monitoring even in deep sleep mode(ULP)
 * GPIO35 : WS - It is used for getting the WS count in deep sleep mode(ULP)
 * GPIO39 : WD - It is used to get analog data from Wind direction sensor
 * AS5600 magnetic encoder wind direction (earlier solar sense) I2C    :
 * Temp/Hum sensor HDC1080/HDC2022  (0x40) I2C    : LCD 16x2 (0x27) I2C    :
 * RTC (0x68)
 * // CONTROL SIGNALS
 * GPIO27 : ext0 - external wakeup for UI or lcdkeypad(for lcdkeypad, it also
 * enables GPIO32 to give 5V supply to LCD GPIO32 : When made HIGH switched on
 * the MOSFET to allow 5V supply to LCD. When set to LOW, it stops 5V supply
 * to the i2c based LCD module GPIO26 : When made HIGH , it provides 3.7V to
 * GPRS module. When set to LOW, it stops 3.7V to GPRS module
 * // SIGNAL STRENGTHS
 * -110 : This signal_strength is given while filling the previous
 * rf_close_date file -111 : This signal_strength is given while filling the
 * initial ones when device starts at mid - day and SPIFFs file was not
 * present. -112 or -115 to -120  : This signal_strength is given to all the
 * filled up values for the current day when there were some initial values in
 * the current rf_close_date file. cur_file is present here -125 to -130 : If
 * signal strength is not good including SIM ERROR, data is stored with this
 * signal range
 * // Sample data stored
 * TRG : length 45 including \r\n :
 * 00,2024-05-21,08:45,0000.0,0000.0,-111,00.0\r\n (inst_rf,cum_rf) TWS :
 * length 53 including \r\n :
 * 00,2024-05-21,08:45,00.00,00.00,00.00,000,-111,00.0\r\n
 * (temp,hum,avg_ws,wd)
 */

// v5.59: Stack Overflow Hook to persistent RTC RAM
extern "C" void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName) {
  if (pcTaskName) {
    // v5.74 Fix #16: Count consecutive crashes of the same task.
    // After 3 crashes, stop recreating it to break the reboot loop.
    if (strncmp(diag_crash_task_rtc, pcTaskName, 15) == 0) {
      diag_crash_count++;
    } else {
      diag_crash_count = 1;
      strncpy(diag_crash_task_rtc, pcTaskName, 15);
      diag_crash_task_rtc[15] = '\0';
    }
    strncpy(diag_crash_task, pcTaskName, 15);
    diag_crash_task[15] = '\0';
  }
  vTaskDelay(100 / portTICK_PERIOD_MS);
  ESP.restart();
}
