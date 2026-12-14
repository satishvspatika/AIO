/* v7.01 (24 Nov 2026): firmware from the SD card, from the keypad only, as on the LPC units.
 *
 * MENU field SD FW UPDATE:
 *   SET      reads the card and shows the firmware on it (fw_version.txt, else the version in its
 *            AIOOTA1 block), or why it cannot be installed.
 *   SET      again installs it and restarts. CLEAR, UP or DOWN leaves it as it is.
 *
 * Any version may be installed, older or newer (going back is the operator's decision). Refused: no
 * card, no firmware.bin, not an ESP32 app image, too big for the app slot, built for the other display
 * (Nuvoton/Matrix), or the image the unit already runs. A firmware for another station type is shown as
 * "TYPE CHG? SET=OK" before it is installed.
 *
 * Up to 6.64 the card was checked at every start, including each 15-minute wake, and installed by itself.
 * A firmware.bin left on the logging card could then undo an OTA update, and a unit that had once
 * installed a card (and then got other firmware by OTA) ignored that card for good. Nothing on the card is
 * remembered now: the unit installs exactly what the operator confirms.
 *
 * The install refuses within SD_FW_MIN_SECONDS_TO_SLOT of the next 15-minute slot and during an OTA download
 * (v7.04: no battery check). While it runs, ota_writing_active keeps the unit awake and holds the scheduler, and
 * sd_fw_installing keeps an OTA download out of the spare slot. The old firmware stays in its slot and keeps
 * booting until Update.end() has checked the new image and switched to it.
 */
#include "globals.h"
#include <Update.h>
#include "esp_ota_ops.h"

#define SD_FW_MIN_SECONDS_TO_SLOT 180   // as the LPC FW_MIN_SECONDS_TO_SLOT

volatile bool sd_fw_installing = false;

int ota_sd_file_ui(File &f, const char *sd_ver, int32_t *blk_type, char *blk_ver, size_t blk_n);   // ota_esp.ino
void ota_sd_wrote_spare(bool installed);                                                           // ota_esp.ino
bool spare_claim_for_sd();                                                                         // ota_esp.ino

static int sd_fw_step = 0;                // 0: SET reads the card, 1: SET installs what was shown
static uint32_t sd_fw_shown_ms = 0;       // when the 1st SET showed it
#define SD_FW_CONFIRM_MS 60000UL
static char sd_fw_path[16] = "";
static uint32_t sd_fw_size = 0;
static uint32_t sd_fw_image = 0;          // first 4 bytes of the ELF SHA-256, as the office OTA ID

static void sd_fw_rows(const char *top, const char *bottom) {
  snprintf(ui_data[FLD_SD_FW].topRow, sizeof(ui_data[FLD_SD_FW].topRow), "%s", top);
  snprintf(ui_data[FLD_SD_FW].bottomRow, sizeof(ui_data[FLD_SD_FW].bottomRow), "%s", bottom);
}

static void sd_fw_lcd(const char *top, const char *bottom) {
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(2000)) == pdTRUE) {
    char l0[17], l1[17];
    snprintf(l0, sizeof(l0), "%-16s", top);
    snprintf(l1, sizeof(l1), "%-16s", bottom);
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print(l0);
    lcd.setCursor(0, 1);
    lcd.print(l1);
    xSemaphoreGive(i2cMutex);
  }
}

// CLEAR, UP, DOWN: back to the start, nothing installed
void sd_fw_keypad_reset() {
  sd_fw_step = 0;
  sd_fw_rows("SD FW UPDATE", "PRESS SET");
}

// The card is mounted at every start; a card put in later is mounted here
static bool sd_fw_mount() {
  if (sd_card_ok) return true;
  const int pins[] = {5, 13};
  for (int p = 0; p < 2; p++) {
    SD.end();
    SPI.end();
    SPI.begin(18, 19, 23, pins[p]);
    if (SD.begin(pins[p], SPI, 4000000)) {
      sd_card_ok = 1;
      debugf("[SD FW] SD card mounted on pin %d\n", pins[p]);
      return true;
    }
  }
  return false;
}

// First 4 bytes of the image's ELF SHA-256 (esp_app_desc_t, right after the image and first segment
// headers), or 0 if the file is not an ESP32 app image
static uint32_t sd_fw_file_image(File &f) {
  uint8_t h[256];
  f.seek(0);
  const int n = f.read(h, sizeof(h));
  f.seek(0);
  if (n < 180 || h[0] != 0xE9) return 0;
  const uint32_t desc_magic = h[32] | (h[33] << 8) | (h[34] << 16) | ((uint32_t)h[35] << 24);
  if (desc_magic != 0xABCD5432) return 0;   // ESP_APP_DESC_MAGIC_WORD
  return ((uint32_t)h[176] << 24) | ((uint32_t)h[177] << 16) | ((uint32_t)h[178] << 8) | h[179];
}

static uint32_t sd_fw_running_image() {
  const esp_app_desc_t *d = esp_app_get_description();
  return ((uint32_t)d->app_elf_sha256[0] << 24) | ((uint32_t)d->app_elf_sha256[1] << 16) |
         ((uint32_t)d->app_elf_sha256[2] << 8) | d->app_elf_sha256[3];
}

static int sd_fw_seconds_to_slot() {
  int mi, se;
  portENTER_CRITICAL(&rtcTimeMux);
  mi = current_min;
  se = current_sec;
  portEXIT_CRITICAL(&rtcTimeMux);
  return (15 - (mi % 15)) * 60 - se;
}

// fw_version.txt ("TRGE-BIH-7.01-M", "7.01", "v7.01") names version v as a whole part: v at the start or
// after '-'/'v', and followed by the end or '-' ("7.0" is not in "7.01", "6.56" is not in "6.56b")
static bool sd_fw_name_has(const char *name, const char *v) {
  const size_t n = strlen(v);
  for (const char *p = name; (p = strstr(p, v)) != NULL; p++) {
    const bool start_ok = (p == name) || p[-1] == '-' || p[-1] == 'v' || p[-1] == 'V';
    const bool end_ok = p[n] == '\0' || p[n] == '-';
    if (start_ok && end_ok) return true;
  }
  return false;
}

// First SET: read the card. True if it holds firmware that can be installed (the rows then show it).
static bool sd_fw_read_card() {
  sd_fw_lcd("SD FW UPDATE", "READING CARD...");
  if (!sd_fw_mount()) {
    sd_fw_rows("SD FW UPDATE", "NO SD CARD");
    return false;
  }
  const char *names[] = {"/firmware.bin", "/FIRMWARE.BIN", "/Firmware.bin"};
  sd_fw_path[0] = '\0';
  for (int i = 0; i < 3; i++) {
    if (SD.exists(names[i])) {
      snprintf(sd_fw_path, sizeof(sd_fw_path), "%s", names[i]);
      break;
    }
  }
  if (!sd_fw_path[0]) {
    sd_fw_rows("SD FW UPDATE", "NO FIRMWARE.BIN");
    return false;
  }

  char ver[40] = "";
  const char *ver_path = SD.exists("/fw_version.txt") ? "/fw_version.txt"
                       : (SD.exists("/FW_VERSION.TXT") ? "/FW_VERSION.TXT" : NULL);
  if (ver_path) {
    File v = SD.open(ver_path, FILE_READ);
    if (v) {
      const int r = v.readBytesUntil('\n', ver, sizeof(ver) - 1);
      ver[r] = '\0';
      trim_whitespace(ver);
      v.close();
    }
  }

  File f = SD.open(sd_fw_path, FILE_READ);
  if (!f) {
    sd_fw_rows("SD FW UPDATE", "CANNOT READ FILE");
    return false;
  }
  sd_fw_size = f.size();
  const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
  sd_fw_image = sd_fw_file_image(f);
  if (sd_fw_size < 0x1000 || sd_fw_image == 0) {
    f.close();
    debugf("[SD FW] %s is not an ESP32 app image (%u bytes)\n", sd_fw_path, (unsigned)sd_fw_size);
    sd_fw_rows("SD FW REFUSED:", "NOT A FIRMWARE");
    return false;
  }
  if (!part || sd_fw_size > part->size) {
    f.close();
    sd_fw_rows("SD FW REFUSED:", "FILE TOO BIG");
    return false;
  }
  int32_t blk_type = -1;
  char blk_ver[17] = "";
  const int ui = ota_sd_file_ui(f, ver, &blk_type, blk_ver, sizeof(blk_ver));
  f.close();

  // What the operator is asked to confirm: fw_version.txt ("TRGE-BIH-7.01-M"), else the block's version
  char top[17];
  if (ver[0]) snprintf(top, sizeof(top), "%s", ver);
  else if (blk_ver[0]) snprintf(top, sizeof(top), "SD FW %s", blk_ver);
  else snprintf(top, sizeof(top), "SD FW (NO NAME)");
  debugf("[SD FW] Card: %s, %u bytes, image %08lX, type %ld, version '%s' / '%s'\n", sd_fw_path,
         (unsigned)sd_fw_size, (unsigned long)sd_fw_image, (long)blk_type, ver, blk_ver);

  if (ver[0] && blk_ver[0] && !sd_fw_name_has(ver, blk_ver)) {   // fw_version.txt names other firmware
    sd_fw_rows("SD FW REFUSED:", "NAME MISMATCH");
    return false;
  }
  if (ui < 0) {                            // no AIO9 type and no -N/-M name (or a DWLR board's firmware)
    sd_fw_rows("SD FW REFUSED:", "NOT AIO9 FW");
    return false;
  }
  if (ui != USE_NUVOTON_UI) {              // Nuvoton firmware on a Matrix unit or the reverse
    sd_fw_rows("SD FW REFUSED:", "OTHER HARDWARE");
    return false;
  }
  if (sd_fw_image == sd_fw_running_image()) {
    sd_fw_rows(top, "ALREADY RUNNING");
    return false;
  }
  // AIO9 types 10-27 with another type than this unit's: a station type change, said before SET
  const int32_t my_type = ota_ident_ref->type;
  sd_fw_rows(top, (blk_type >= 10 && blk_type <= 27 && my_type != 0 && blk_type != my_type) ? "TYPE CHG? SET=OK"
                                                                                           : "SET: INSTALL");
  return true;
}

static int sd_fw_last_pct = -1;
static void sd_fw_progress(size_t done, size_t total) {
  extern hw_timer_t *lcd_timer;
  if (lcd_timer) timerWrite(lcd_timer, 0);   // the screen stays on while it installs
  last_key_time = millis();
  esp_task_wdt_reset();
  if (total > 0) {
    const int pct = (int)(((uint64_t)done * 100) / total);
    if (pct != sd_fw_last_pct && pct % 5 == 0) {
      sd_fw_last_pct = pct;
      char b[17];
      snprintf(b, sizeof(b), "PROGRESS: %3d%%  ", pct);
      // Nuvoton (serial) and Matrix (I2C) alike under i2cMutex, as everywhere in the keypad code
      if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        lcd.setCursor(0, 1);
        lcd.print(b);
        xSemaphoreGive(i2cMutex);
      }
    }
  }
  vTaskDelay(1);
}

// Second SET: install what the first SET showed. Restarts on success; otherwise the rows say why.
static void sd_fw_install() {
  if (sd_fw_seconds_to_slot() < SD_FW_MIN_SECONDS_TO_SLOT) {
    sd_fw_rows("SLOT DUE SOON", "TRY IN 5 MIN");
    return;
  }
  // v7.04: no battery check (was: refused below 3.5 V on a unit marked "divider fitted"). The install
  // does not use the modem or the GPRS battery, the ESP32 has its own battery, and some units have
  // nothing on the battery pin.
  // Claims the spare app slot (ota_esp.ino): refused while an OTA check, download or install runs, and
  // no OTA step starts until it is released (sd_fw_installing = false)
  if (!spare_claim_for_sd()) {
    sd_fw_rows("OTA RUNNING", "TRY IN 5 MIN");
    return;
  }
  File f = SD.open(sd_fw_path, FILE_READ);
  if (!f || f.size() != sd_fw_size || sd_fw_file_image(f) != sd_fw_image) {   // card changed since the 1st SET
    if (f) f.close();
    sd_fw_installing = false;
    sd_fw_rows("CARD CHANGED", "PRESS SET AGAIN");
    return;
  }
  ota_writing_active = true;               // awake, scheduler held (as for an OTA write)
  sd_ota_lcd_active = true;                // the keypad's own drawing stays off the LCD
  sd_fw_last_pct = -1;
  sd_fw_lcd("SD FW UPDATING..", "PROGRESS:   0%");
  debugf("[SD FW] Installing %s (%u bytes, image %08lX) from the keypad\n", sd_fw_path, (unsigned)sd_fw_size,
         (unsigned long)sd_fw_image);

  // Before the first byte is written (a power cut part way must not leave OTA resuming into this slot):
  // an OTA download there starts again from 0, an OTA image on trial is kept (its way back is overwritten)
  ota_sd_wrote_spare(false);
  Update.onProgress(sd_fw_progress);
  const bool began = Update.begin(sd_fw_size, U_FLASH);
  bool ok = began && (Update.writeStream(f) == sd_fw_size);
  if (ok) ok = Update.end();               // checks the whole image and only then makes it the one to boot
  f.close();
  if (ok) {
    ota_sd_wrote_spare(true);
    diag_fw_just_updated = true;
    debugln("[SD FW] Installed. Restarting.");
    sd_fw_lcd("SD FW SUCCESS!", "REBOOTING...");
    delay(2000);
    // v7.04: no file write in flight when it restarts (as ota_install): a backlog pointer or day-file
    // write by another task could otherwise be cut half done
    if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
      vTaskDelay(200 / portTICK_PERIOD_MS);
    }
    keep_state_invalidate();   // v7.02: the new image re-anchors (an older one would not keep the words)
    ESP.restart();
  }
  debugf("[SD FW] Install failed: %s\n", Update.errorString());
  if (began) {
    Update.abort();                        // the running firmware stays the one to boot
  }
  ota_writing_active = false;
  sd_ota_lcd_active = false;
  sd_fw_installing = false;                // OTA may use the spare slot again
  sd_fw_rows("SD FW FAILED!", began ? "CHECK BINARY" : "CANNOT START");
}

// SET on the SD FW UPDATE field (keypad task)
void sd_fw_keypad_set() {
  // The 2nd SET must follow the 1st within SD_FW_CONFIRM_MS, or the card is read again
  if (sd_fw_step == 1 && millis() - sd_fw_shown_ms > SD_FW_CONFIRM_MS) sd_fw_step = 0;
  if (sd_fw_step == 0) {
    sd_fw_step = sd_fw_read_card() ? 1 : 0;
    sd_fw_shown_ms = millis();
  } else {
    sd_fw_step = 0;
    sd_fw_install();
  }
}
