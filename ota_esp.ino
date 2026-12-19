/* v6.56: Firmware over the air, the LPC way (AIO_LPC ota.c, server lpc_ota.py).
 *
 * Once a day after the slot's record has gone (every slot while a download is under way, or
 * every slot on a bench unit with /ota_now.txt), the unit asks the server
 *   GET /lpc/check?id=E<stn>&p=<type>&cc=00000000&v=<version>&c=<running image>&s=<0|1|3>&t=<failed>
 *       &w=<0 | b<battery V> | q<records waiting>> (v6.60: can it download now, for the office page)
 *       [&e=<C|N|B|T|K|D>] (v6.61: with s=3, why that image was given up)
 * and gets "OTA NONE" or "OTA FW <bytes> <file crc> <image id>". It then fetches the .bin in
 * pieces of up to OTA_PIECE_MAX bytes (smaller after failures),
 *   GET /lpc/fw?id=E<stn>&c=<file crc>&o=<offset>&n=<bytes>  ->  "@<crc32 of piece>\n" + piece
 * each checked, straight into the spare app partition. How far it got is kept in NVS, so a
 * download goes on at the next slot. When the whole file is in, its CRC-32 is checked, the
 * bootloader is told to boot it (esp_ota_set_boot_partition checks the image too) and the unit
 * restarts.
 *
 * The new image runs on trial. It is kept once it has delivered a record. It goes back to the old
 * firmware (the slot it was installed from) after OTA_MAX_TRIAL_CRASHES crash restarts, or if it
 * has delivered nothing after OTA_CONFIRM_SLOTS slots. This is done by the firmware itself (the
 * bootloader on the units in the field has no rollback, and OTA cannot change a bootloader), very
 * early in setup(), so an image that crashes later in start-up is still caught.
 * The next check tells the server what happened (s=3, t=<image> for "went back").
 *
 * The image is known by the first 4 bytes of its ELF SHA-256 (esp_app_desc_t), which the server
 * reads from the uploaded .bin. The station type is compiled into the AIOOTA1 block below, from
 * UNIT_CFG, SYSTEM and USE_NUVOTON_UI, by the same rules as UNIT_VER.
 */
#include "globals.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include <Preferences.h>
#include "mbedtls/md.h"     // v7.06: signed office commands

#define OTA_PIECE_MAX 4096U             // server allows up to 4096
#define OTA_PIECE_MIN 1024U             // after failed pieces the size halves down to this
#define OTA_STOP_BEFORE_SLOT_S 120      // no new piece this close to the next slot boundary (the unit
                                        // wakes 2 min after it, so the next slot's record is not delayed)
#define OTA_INSTALL_NEEDS_S 120         // check + restart need this much before the boundary
#define OTA_CONFIRM_SLOTS 8             // a new image that delivers nothing in 2 h on the network goes back
#define OTA_TRIAL_MAX_SLOTS 80          // v7.07: ... or in 20 h at all (before the 24 h healer restart)
#define OTA_MAX_TRIAL_CRASHES 3         // crash restarts (panic, watchdog) of a new image before it goes back
// v7.03 (user, 08/12/2026): no GPRS battery check for a download (some units have no divider, so the
// reading can be meaningless). v7.04 (user): nor does Survival Mode keep the modem off in a slot the
// OTA needs (ota_wants_slot).
#define OTA_RESP_MAX (OTA_PIECE_MAX + 1024) // headers + "@xxxxxxxx\n" + piece

// ---------------------------------------------------------------- station type (compile time)
static constexpr bool cx_has(const char *s, const char *w) {
  for (; *s; s++) {
    const char *a = s, *b = w;
    while (*a && *b && *a == *b) { a++; b++; }
    if (!*b) return true;
  }
  return false;
}
// Same order and rules as the UNIT_VER selection in setup(). 0 = no OTA type.
static constexpr int ota_type_of(const char *u, int sys, int nuv) {
  return (cx_has(u, "KSNDMC_OLD") && sys == 0) ? 0
       : (cx_has(u, "KSNDMC_TRG") && sys == 0) ? 10 + !nuv
       : ((cx_has(u, "BIHAR_TRG") || cx_has(u, "BIHAR_TEST")) && sys == 0) ? 12 + !nuv
       : (cx_has(u, "KSNDMC_TWS") && sys == 1) ? (cx_has(u, "-AP") ? 16 : 14) + !nuv
       : (cx_has(u, "KSNDMC_ADDON") && sys == 2) ? 18 + !nuv
       : ((cx_has(u, "SPATIKA_GEN") || cx_has(u, "SPATIKA_TRG")) && sys == 0) ? 20 + !nuv
       : ((cx_has(u, "SPATIKA_GEN") || cx_has(u, "SPATIKA_TWS")) && sys == 1) ? 22 + !nuv
       : ((cx_has(u, "SPATIKA_GEN") || cx_has(u, "SPATIKA_ADDON")) && sys == 2) ? 24 + !nuv
       : ((cx_has(u, "SPATIKA_GEN") || cx_has(u, "SPATIKA_TWSRP")) && sys == 3) ? 26 + !nuv
       : 0;
}

struct OtaIdent {
  char magic[8];      // "AIOOTA1\0": the server finds the block by this
  int32_t type;
  char version[16];
};
extern "C" const OtaIdent aio_ota_ident __attribute__((used, aligned(4))) = {
    "AIOOTA1", ota_type_of(UNIT_CFG, SYSTEM, USE_NUVOTON_UI), FIRMWARE_VERSION};
// Read through a volatile pointer: a direct read is folded to a constant at compile time and the
// linker then drops the block, which the server needs to find in the .bin.
static const OtaIdent *volatile ota_ident_ref = &aio_ota_ident;
static int ota_type() { return ota_ident_ref->type; }

// Arduino core: the new image is confirmed by us (ota_confirm_step), not at start-up
bool verifyRollbackLater() { return true; }

// ---------------------------------------------------------------- state
// struct OtaState: in globals.h (v6.64), so Arduino's generated prototypes see it
static OtaState st;
// v6.61: why an image was given up (the office page words them; DWLR and LPC send the same letters)
#define OTA_WHY_CRASH   'C'   // crashed again and again on trial: went back
#define OTA_WHY_NODATA  'N'   // delivered no record for 2 h on trial: went back
#define OTA_WHY_NOBOOT  'B'   // the new image did not start (the boot check refused it)
#define OTA_WHY_TYPE    'T'   // for another station type: not installed
#define OTA_WHY_CHECK   'K'   // failed the unit's image check: not installed
#define OTA_WHY_DAMAGED 'D'   // arrived damaged 3 times (whole-file CRC): not fetched again
#define OTA_MAX_REFETCH 3
static Preferences ota_prefs;
static uint8_t ota_buf[OTA_RESP_MAX + 16];
static int ota_buf_len = 0;
static bool ota_sock_open = false;
// v7.06: office commands (office_cmd_step). Declared here: the update check and SEND STATUS clear the count
static int ota_http_tries = 2;                        // connections tried per request (1 for a slot's first command question)
static RTC_DATA_ATTR uint8_t office_cmd_misses = 0;   // questions in a row with no answer from the office

// v6.64: into o, with its own Preferences handle, so the keypad check (GPRS task) can read the saved
// state while the scheduler task's ota_confirm_step() has st and ota_prefs in use
static void ota_read_state(OtaState &o) {
  o = {0, 0, 0, 0, '-', 0, 0, 0};
  Preferences p;
  if (p.begin("espota", true)) {
    o.file_crc = p.getUInt("fcrc", 0);
    o.image_id = p.getUInt("icrc", 0);
    o.size = p.getUInt("size", 0);
    o.have = p.getUInt("have", 0);
    o.phase = (char)p.getUChar("phase", '-');
    o.prev = p.getUInt("prev", 0);
    o.crashes = p.getUInt("crashes", 0);
    o.why = (char)p.getUChar("why", 0);
    p.end();
  }
  if (!strchr("-DITF", o.phase)) o.phase = '-';
}

static void ota_load() {
  ota_read_state(st);
}

static void ota_save() {
  if (ota_prefs.begin("espota", false)) {
    ota_prefs.putUInt("fcrc", st.file_crc);
    ota_prefs.putUInt("icrc", st.image_id);
    ota_prefs.putUInt("size", st.size);
    ota_prefs.putUInt("have", st.have);
    ota_prefs.putUChar("phase", (uint8_t)st.phase);
    ota_prefs.putUInt("prev", st.prev);
    ota_prefs.putUInt("crashes", st.crashes);
    ota_prefs.putUChar("why", (uint8_t)st.why);
    ota_prefs.end();
  }
}

// v7.01: the spare app slot has two writers: the office OTA (ota_slot_step, GPRS task) and the keypad SD FW
// UPDATE (keypad task). Each claims it under spare_mux, so the two never run at the same time: an SD install
// cannot start while an OTA check, download or install is under way, and no OTA step starts during an SD install.
static portMUX_TYPE spare_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool ota_step_running = false;
// v7.07: the trial check (ota_confirm_step, scheduler task) uses the same state st: never both at once
static volatile bool ota_confirm_running = false;
static bool spare_claim_for_ota() {
  portENTER_CRITICAL(&spare_mux);
  const bool ok = !sd_fw_installing && !ota_confirm_running;
  if (ok) ota_step_running = true;
  portEXIT_CRITICAL(&spare_mux);
  return ok;
}
struct OtaStepRelease {
  ~OtaStepRelease() { ota_step_running = false; }
};
bool spare_claim_for_sd() {
  portENTER_CRITICAL(&spare_mux);
  const bool ok = !ota_step_running && !ota_writing_active;
  if (ok) sd_fw_installing = true;
  portEXIT_CRITICAL(&spare_mux);
  return ok;
}

static void ota_write_state(const OtaState &o) {
  Preferences p;
  if (p.begin("espota", false)) {
    p.putUInt("fcrc", o.file_crc);
    p.putUInt("icrc", o.image_id);
    p.putUInt("size", o.size);
    p.putUInt("have", o.have);
    p.putUChar("phase", (uint8_t)o.phase);
    p.putUInt("prev", o.prev);
    p.putUInt("crashes", o.crashes);
    p.putUChar("why", (uint8_t)o.why);
    p.end();
  }
}

// v7.01: the keypad SD FW UPDATE has written the spare app slot (called with the slot claimed).
// installed: the card's image boots next. Any OTA download or trial ends, so the next start is not taken
// for an OTA image that "did not start"; the office sees the card's image at the next check.
// Not installed (called before writing starts): the spare slot no longer holds what OTA put there. A
// download starts again from 0 (resuming would be refused as damaged at the end); an image on trial is
// kept, as the old firmware it could go back to is gone.
void ota_sd_wrote_spare(bool installed) {
  OtaState o;
  ota_read_state(o);
  if (installed) {
    o = {0, 0, 0, 0, '-', 0, 0, 0};
  } else if (o.phase == 'D') {
    o.have = 0;
  } else if (o.phase == 'T' || o.phase == 'I') {
    o.phase = '-';
    o.crashes = 0;
  } else {
    return;
  }
  ota_write_state(o);
}

// ---------------------------------------------------------------- server address
// Built in (OTA_SERVER_HOST / OTA_SERVER_TCP_PORT), or set by SMS (VARSHA SET_OTA_SERVER host [port],
// OFF for the built-in one; v6.57, as the LPC unit's OTASRV.DAT). Kept in NVS "ota-srv".
static char ota_srv_host[48] = "";
static int ota_srv_port = 0;
// v7.06: a set address that does not answer: the built-in office is asked too (office_srv.h)
static bool ota_srv_custom = false, ota_srv_worked = false, ota_srv_fallback = false;
RTC_DATA_ATTR static osrv_t ota_srv_try = {0, 0};
// v7.06: after an office command or a SEND STATUS the next slots ask for commands too: someone is at work on this
// station
#define OFFICE_CMD_FOLLOW 4
RTC_DATA_ATTR static uint8_t office_cmd_follow = 0;

static void ota_server_load() {
  if (ota_srv_port) return;
  snprintf(ota_srv_host, sizeof(ota_srv_host), "%s", OTA_SERVER_HOST);
  ota_srv_port = OTA_SERVER_TCP_PORT;
  ota_srv_custom = ota_srv_worked = ota_srv_fallback = false;
  Preferences p;
  if (p.begin("ota-srv", true)) {
    char h[48] = "";
    p.getString("host", h, sizeof(h));
    const int port = p.getInt("port", 0);
    ota_srv_worked = p.getBool("ok", false);
    p.end();
    ota_srv_custom = h[0] && port > 0 && port < 65536;
    ota_srv_fallback = ota_srv_custom && osrv_builtin_turn(&ota_srv_try, ota_srv_worked);
    if (ota_srv_fallback) debugf("[OTA] %s does not answer: the built-in office is asked this time.\n", h);
    if (ota_srv_custom && !ota_srv_fallback) {
      snprintf(ota_srv_host, sizeof(ota_srv_host), "%s", h);
      ota_srv_port = port;
    }
  }
}

const char *ota_server_host() { ota_server_load(); return ota_srv_host; }
int ota_server_port() { ota_server_load(); return ota_srv_port; }

// host NULL: back to the built-in address
bool ota_server_set(const char *host, int port) {
  Preferences p;
  if (!p.begin("ota-srv", false)) return false;
  bool ok;
  if (host) {
    if (p.isKey("ok")) p.remove("ok");   // v7.06: not known to work yet
    ok = p.putString("host", host) > 0 && p.putInt("port", port) > 0;
  } else {
    ok = p.clear();
  }
  p.end();
  ota_srv_try = {0, 0};
  ota_srv_port = 0;            // read again at the next use
  return ok;
}

// v7.06: an address set from the office is in use (the keypad's OFFICE SETTINGS)
bool ota_server_is_set() {
  Preferences p;
  if (!p.begin("ota-srv", true)) return false;
  const bool set = p.isKey("host");
  p.end();
  return set;
}

// v7.06: did the office asked just now answer as the office does?
static void ota_server_note(bool ok) {
  if (!ota_srv_custom) return;
  switch (osrv_note(&ota_srv_try, ota_srv_worked, ota_srv_fallback, ok)) {
  case OSRV_MARK_WORKED: {
    Preferences p;
    if (p.begin("ota-srv", false)) {
      ota_srv_worked = p.putBool("ok", true) > 0;
      p.end();
    }
    break;
  }
  case OSRV_ASK_BUILTIN:         // at the next slot, not after the hour or the half day the commands wait then
    office_cmd_misses = 0;
    if (office_cmd_follow == 0) office_cmd_follow = 1;
    break;
  case OSRV_DROP:
    debugln("[OTA] The office address that was set never answered, the built-in one does: back to it.");
    ota_server_set(NULL, 0);
    break;
  default:
    break;
  }
}

static uint32_t ota_crc32(uint32_t crc, const uint8_t *p, size_t n) {   // zlib's CRC-32
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xEDB88320UL & (0UL - (crc & 1UL)));
  }
  return ~crc;
}

static uint32_t running_image_id() {
  const esp_app_desc_t *d = esp_app_get_description();
  return ((uint32_t)d->app_elf_sha256[0] << 24) | ((uint32_t)d->app_elf_sha256[1] << 16) |
         ((uint32_t)d->app_elf_sha256[2] << 8) | d->app_elf_sha256[3];
}

static int seconds_to_boundary() {
  int mi, se;
  portENTER_CRITICAL(&rtcTimeMux);
  mi = current_min;
  se = current_sec;
  portEXIT_CRITICAL(&rtcTimeMux);
  return (15 - (mi % 15)) * 60 - se;
}

static void ota_station_id(char *out, size_t n) {
  char digits[16] = "";
  const char *src = (strlen(ftp_station) > 0) ? ftp_station : station_name;
  if (strlen(src) == 4 && isDigitStr(src)) snprintf(digits, sizeof(digits), "00%s", src);
  else snprintf(digits, sizeof(digits), "%s", src);
  snprintf(out, n, "E%.10s", digits);
}

// ---------------------------------------------------------------- one HTTP GET (keep-alive)
// Reads the modem stream: "+IPD<n>\r\n" followed by n raw bytes (binary safe), anything else is a
// URC. Returns the body length, or -1. *status gets the HTTP status.
static void ota_sock_close() {
  if (ota_sock_open) {
    SerialSIT.println("AT+CIPCLOSE=0");
    waitForResponse("OK", 2000);
  }
  ota_sock_open = false;
}

static bool ota_sock_connect() {
  if (!tcp_net_open()) return false;   // v7.06 (gprs_http.ino): the wait here matched the question's own answer
  SerialSIT.println("AT+CIPCLOSE=0");
  waitForResponse("OK", 1000);
  char cmd[96];
  snprintf(cmd, sizeof(cmd), "AT+CIPOPEN=0,\"TCP\",\"%s\",%d", ota_server_host(), ota_server_port());
  SerialSIT.println(cmd);
  ota_sock_open = tcp_open_result(20000); // v7.06: a refused connection is known at once (gprs_http.ino)
  return ota_sock_open;
}

static int ota_http_get(const char *path, const uint8_t **body, int *status) {
  *status = 0;
  *body = NULL;
  for (int attempt = 0; attempt < ota_http_tries; attempt++) {
    if (!ota_sock_open && !ota_sock_connect()) continue;
    char req[900];             // v6.57: the day check carries the health report
    const int len = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: aio9\r\n\r\n", path,
                             ota_server_host());
    if (len <= 0 || len >= (int)sizeof(req)) return -1;
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "AT+CIPSEND=0,%d", len);
    flushSerialSIT();
    SerialSIT.println(cmd);
    if (!waitForResponse(">", 5000)) {
      ota_sock_close();
      continue;
    }
    SerialSIT.write((const uint8_t *)req, len);

    // Collect the HTTP response from +IPD frames
    ota_buf_len = 0;
    char line[48];
    int ll = 0;
    int ipd_left = 0;
    bool closed = false;
    int hdr_end = -1, content_len = -1;
    const uint32_t t0 = millis();
    uint32_t last_wdt = t0;
    while (millis() - t0 < 20000) {
      if (!SerialSIT.available()) {
        vTaskDelay(2 / portTICK_PERIOD_MS);
        continue;
      }
      const uint8_t c = (uint8_t)SerialSIT.read();
      if (ipd_left > 0) {
        if (ota_buf_len < OTA_RESP_MAX) ota_buf[ota_buf_len++] = c;
        ipd_left--;
      } else if (c == '\n') {
        line[ll] = '\0';
        if (strncmp(line, "+IPD", 4) == 0) ipd_left = atoi(line + 4);
        else if (strstr(line, "+IPCLOSE") || strstr(line, "CLOSED")) closed = true;
        ll = 0;
      } else if (c != '\r' && ll < (int)sizeof(line) - 1) {
        line[ll++] = (char)c;
      }
      if (hdr_end < 0 && ota_buf_len >= 4) {
        ota_buf[ota_buf_len] = 0;
        const char *e = strstr((const char *)ota_buf, "\r\n\r\n");
        if (e) {
          hdr_end = (e - (const char *)ota_buf) + 4;
          const char *cl = strstr((const char *)ota_buf, "Content-Length:");
          if (!cl) cl = strstr((const char *)ota_buf, "content-length:");
          content_len = cl ? atoi(cl + 15) : -1;
        }
      }
      if (hdr_end >= 0 && content_len >= 0 && ota_buf_len >= hdr_end + content_len) break;
      if (closed && ipd_left == 0) break;
      if (millis() - last_wdt > 2000) { esp_task_wdt_reset(); last_wdt = millis(); }   // v6.61: was % 2000 == 0 (hit by luck)
    }
    esp_task_wdt_reset();
    if (closed) ota_sock_open = false;
    if (hdr_end < 0 || strncmp((const char *)ota_buf, "HTTP/1.", 7) != 0) {
      ota_sock_close();
      continue;   // nothing usable: reconnect once
    }
    *status = atoi((const char *)ota_buf + 9);
    const int blen = (content_len >= 0) ? content_len : ota_buf_len - hdr_end;
    if (hdr_end + blen > ota_buf_len) {
      ota_sock_close();
      continue;   // cut short
    }
    *body = ota_buf + hdr_end;
    if (strstr((const char *)ota_buf, "Connection: close")) ota_sock_close();
    return blen;
  }
  return -1;
}

// ---------------------------------------------------------------- trial, confirm, go back
// Back to the firmware the new image was installed from: boot that slot, mark this image failed
// here, restart. esp_ota_set_boot_partition checks the old image before switching.
static void ota_go_back(const char *why, char code) {
  const esp_partition_t *prev = NULL;
  esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
  for (; it != NULL; it = esp_partition_next(it)) {
    const esp_partition_t *p = esp_partition_get(it);
    if (p->address == st.prev && p != esp_ota_get_running_partition()) prev = p;
  }
  esp_partition_iterator_release(it);
  st.phase = 'F';
  st.why = code;
  st.have = 0;
  ota_save();
  if (!prev || esp_ota_set_boot_partition(prev) != ESP_OK) {
    debugf("[OTA] New image %s, but the old slot cannot be booted: staying on this one.\n", why);
    return;
  }
  debugf("[OTA] New image %s: going back to the old firmware.\n", why);
  keep_state_invalidate();   // v7.02: the old image may not keep the rain/wind anchors
  delay(300);
  esp_restart();
}

#ifndef OTA_BUILD_TAG
#define OTA_BUILD_TAG ""
#endif
// First thing in setup(): starts the trial of a freshly installed image, counts its crash restarts,
// and goes back after too many.
void ota_boot_init() {
  ota_load();
  const uint32_t running = running_image_id();
  debugf("[OTA] Running image %08lX (type %d)%s%s\n", (unsigned long)running, ota_type(),
         OTA_BUILD_TAG[0] ? " build tag " : "", OTA_BUILD_TAG);
  if (st.phase == 'I') {
    if (running == st.image_id) {
      st.phase = 'T';
      st.crashes = 0;
      ota_save();
      heal_slot_delivered = false;    // RTC counters: the old firmware's last slot must not count
      heal_undelivered_slots = 0;
      debugln("[OTA] New image installed: on trial until it delivers a record.");
    } else {
      st.phase = 'F';                 // the switch did not happen (refused at boot)
      st.why = OTA_WHY_NOBOOT;
      ota_save();
      debugln("[OTA] The new image did not start: not taken again.");
    }
    return;
  }
  if (st.phase != 'T') return;
  if (running != st.image_id) {       // went back already (bootloader or another path)
    st.phase = 'F';
    st.why = OTA_WHY_NOBOOT;
    ota_save();
    return;
  }
  const esp_reset_reason_t r = esp_reset_reason();
  // v7.06: also a restart the firmware made itself (a hang ended by the lock or awake recovery, no memory
  // for a task). Those were not counted, and they also set the undelivered-slot count back to 0: an image
  // that hung in every slot was never given up. Restarts asked for by keypad or SMS don't count.
  if (r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
      (r == ESP_RST_SW && !fault_guard_was_asked())) {
    st.crashes++;
    ota_save();
    debugf("[OTA] New image crashed (%u of %u allowed).\n", (unsigned)st.crashes, (unsigned)OTA_MAX_TRIAL_CRASHES);
    if (st.crashes >= OTA_MAX_TRIAL_CRASHES) ota_go_back("crashed or hung", OTA_WHY_CRASH);
  }
}

// Every slot (from the scheduler, never inside a critical section: this reads flash).
// v7.07 (bench 001981, 18 Dec): a confirm the office has not heard of yet. The slot that confirms (here, or the
// scheduler at the start of the next slot) makes the update step check in once more so the page shows "Updated"
// at once; cleared by the office's answer. Before: the update step's own confirm was refused by the lock it holds
// itself, the scheduler confirmed next slot, and with the trial over no check went: "On trial" up to 12 h.
// Counts the tries left (OTA_CONFIRM_SLOTS): with the office down for days it was asked in every slot; after that
// the twice-a-day check tells it.
static RTC_DATA_ATTR uint8_t ota_kept_to_report = 0;

// REQUIRES: ota_step_running or ota_confirm_running set by the caller (st is not shared then)
static void ota_confirm_locked() {
  ota_load();
  if (st.phase != 'T') return;
  if (heal_slot_delivered) {
    st.phase = '-';
    st.crashes = 0;
    ota_save();
    esp_ota_mark_app_valid_cancel_rollback();   // for a bootloader that does have rollback
    ota_kept_to_report = OTA_CONFIRM_SLOTS;
    debugln("[OTA] New firmware delivered data: confirmed.");
  } else if (trial_missed_slots >= OTA_CONFIRM_SLOTS) {
    ota_go_back("on the network 2 h, delivered nothing", OTA_WHY_NODATA);
  } else if (heal_undelivered_slots >= OTA_TRIAL_MAX_SLOTS) {   // v7.07: also when it never reaches a network
    ota_go_back("delivered nothing in 20 h", OTA_WHY_NODATA);
  }
}

void ota_confirm_step() {
  if (sd_fw_installing) return;        // v7.01: the slot it would go back to is being written from the SD card
  portENTER_CRITICAL(&spare_mux);      // v7.07: not while the GPRS task is in an update step (next slot then)
  const bool mine = !ota_step_running;
  if (mine) ota_confirm_running = true;
  portEXIT_CRITICAL(&spare_mux);
  if (!mine) return;
  struct Done { ~Done() { ota_confirm_running = false; } } done;
  ota_confirm_locked();
}

// ---------------------------------------------------------------- the slot step
// 22/11/2026 (v6.60): can a download run now? Sent in every check as w= so the office page can say why
// an offered file is not coming ("0" ready, "b3.62" battery low, "q5" records still to send), and used
// for the same decision after an offer, so the page and the unit never disagree.
static void ota_wait_code(char *out, size_t n) {
  const int q = get_total_backlogs(false);
  if (q > 0) snprintf(out, n, "q%d", q);
  else snprintf(out, n, "0");
}

// v7.04: the twice-a-day check slots (and the hourly retries while the health report is due)
static bool ota_check_slot(int slot) {
  if (OTA_CHECK_EVERY_SLOT) return true;
  char id[16];
  ota_station_id(id, sizeof(id));
  const int offset = atoi(id + 1) % 4;
  if (slot == OTA_DAY_SLOT + offset || slot == OTA_NIGHT_SLOT + offset) return true;
  // v6.61: the day check did not get through: asked again hourly until the health report has gone,
  // rather than lose that day's report
  return health_report_due() && slot > OTA_DAY_SLOT + offset && (slot - OTA_DAY_SLOT - offset) % 4 == 0;
}

static bool ota_due(int slot) {
  if (st.phase == 'D' || st.phase == 'I' || st.phase == 'T') return true;   // T: on trial (v6.56c)
  if (SPIFFS.exists("/ota_now.txt")) return true;                           // bench unit: every slot
  return ota_check_slot(slot);
}

// v7.04 (user): OTA has no battery check. True when this slot's OTA work needs the modem (a download,
// install or trial under way, or a check due): the scheduler then does not make it a Survival Mode
// slot, so a unit whose battery pin reads low (or has nothing on it) can still be updated. Called by
// the scheduler task: reads the saved state with its own handle (st belongs to the GPRS task).
bool ota_wants_slot(int slot) {
#if ENABLE_ESP_OTA == 1
  if (ota_type() == 0) return false;
  OtaState o;
  ota_read_state(o);
  if (o.phase == 'D' || o.phase == 'I' || o.phase == 'T') return true;
  return ota_check_slot(slot);
#else
  (void)slot;
  return false;
#endif
}

static void ota_download(const char *stn, const esp_partition_t *part) {
  // Resume at a sector start: the sector there is erased again
  st.have -= st.have % 4096;
  if (st.have > st.size) st.have = 0;
  debugf("[OTA] Downloading %u bytes from %u\n", (unsigned)st.size, (unsigned)st.have);
  ota_writing_active = true;
  int bad = 0, since_save = 0, good_run = 0;
  uint32_t piece = OTA_PIECE_MAX;     // adapts: halves after a failed piece, doubles after 16 good ones
  char path[160];
  while (st.have < st.size && bad < 4) {
    if (seconds_to_boundary() < OTA_STOP_BEFORE_SLOT_S || pending_manual_status || pending_manual_gps) break;
    esp_task_wdt_reset();
    // A piece never crosses a 4 KB sector boundary (each sector is erased when its first piece arrives)
    uint32_t n = piece - (st.have % piece);
    if (n > st.size - st.have) n = st.size - st.have;
    snprintf(path, sizeof(path), "/lpc/fw?id=%s&c=%08lX&o=%lu&n=%lu", stn, (unsigned long)st.file_crc,
             (unsigned long)st.have, (unsigned long)n);
    int status = 0;
    const uint8_t *body = NULL;
    const int blen = ota_http_get(path, &body, &status);
    if (blen > 0 && status == 404) {
      debugln("[OTA] The server no longer has that file: download dropped.");
      st.phase = '-';
      st.have = 0;
      break;
    }
    if (blen != (int)n + 10 || status != 200 || body[0] != '@' || body[9] != '\n' ||
        strtoul((const char *)body + 1, NULL, 16) != ota_crc32(0, body + 10, n)) {
      bad++;
      good_run = 0;
      if (piece > OTA_PIECE_MIN) piece /= 2;
      continue;
    }
    if (st.have % 4096 == 0 && esp_partition_erase_range(part, st.have, 4096) != ESP_OK) {
      debugln("[OTA] Flash erase failed.");
      bad = 4;
      break;
    }
    if (esp_partition_write(part, st.have, body + 10, n) != ESP_OK) {
      debugln("[OTA] Flash write failed.");
      bad = 4;
      break;
    }
    bad = 0;
    st.have += n;
    if (++good_run >= 16 && piece < OTA_PIECE_MAX) {
      piece *= 2;
      good_run = 0;
    }
    if (++since_save >= 16) {      // every 16 pieces
      ota_save();
      since_save = 0;
      debugf("[OTA] %u of %u bytes\n", (unsigned)st.have, (unsigned)st.size);
    }
  }
  ota_writing_active = false;
  ota_save();
  if (st.have < st.size) {
    debugf("[OTA] Stopped at %u of %u (%s): goes on next slot\n", (unsigned)st.have, (unsigned)st.size,
           bad >= 4 ? "no good reply" : "slot time");
  }
}

// 21/11/2026 (v6.59): the station type in the downloaded image's AIOOTA1 block (the first one, as the
// server reads it), or -1 if it has none. OTA keeps the unit's own type; only an SD card update changes it.
static int32_t ota_image_type(const esp_partition_t *part, uint32_t size) {
  const char *magic = ota_ident_ref->magic;        // the unit's own block: no second copy of the marker in the image
  const uint32_t keep = sizeof(OtaIdent) - 1;       // overlap so a block across two reads is found
  for (uint32_t off = 0; off < size; off += 2048 - keep) {
    const uint32_t n = (size - off > 2048) ? 2048 : size - off;
    if (esp_partition_read(part, off, ota_buf, n) != ESP_OK) return -1;
    for (uint32_t i = 0; i + sizeof(OtaIdent) <= n; i++) {
      if (memcmp(ota_buf + i, magic, 8) == 0) {
        int32_t t;
        memcpy(&t, ota_buf + i + 8, 4);
        return t;
      }
    }
    if ((off & 0x3FFFF) < 2048) esp_task_wdt_reset();
    if (n < 2048) break;
  }
  return -1;
}

// 22/11/2026 (v6.62): the display a firmware file on the SD card is built for: 1 Nuvoton, 0 Matrix, -1 not
// known or not AIO9 firmware. An SD card may change the station type (TRG, BIHAR TRG, TWS...), never the
// hardware: Nuvoton firmware on a Matrix unit (or the reverse) leaves it with no display or keypad.
// From the AIOOTA1 block (types 10-27: even Nuvoton, odd Matrix; 28-31 DWLR boards, refused). Firmware
// without a block, type 0, or a type added later: the "-N"/"-M" ending of fw_version.txt decides.
// v7.01: also gives the block's station type and version (type -1, version "" without a block), and reads
// with its own buffer: it now runs from the keypad, while the GPRS task may be using ota_buf.
int ota_sd_file_ui(File &f, const char *sd_ver, int32_t *blk_type, char *blk_ver, size_t blk_n) {
  const char *magic = ota_ident_ref->magic;        // no second copy of the marker in this image
  const uint32_t keep = sizeof(OtaIdent) - 1;
  const uint32_t size = f.size();
  int32_t type = -1;
  if (blk_ver && blk_n) blk_ver[0] = '\0';
  uint8_t *buf = (uint8_t *)malloc(2048);
  if (buf) {
    for (uint32_t off = 0; off < size && type < 0; off += 2048 - keep) {
      if (!f.seek(off)) break;
      const int n = f.read(buf, 2048);
      if (n <= 0) break;
      for (int i = 0; i + (int)sizeof(OtaIdent) <= n; i++) {
        if (memcmp(buf + i, magic, 8) == 0) {
          OtaIdent id;
          memcpy(&id, buf + i, sizeof(id));
          type = id.type;
          if (blk_ver && blk_n) snprintf(blk_ver, blk_n, "%.*s", (int)sizeof(id.version), id.version);
          break;
        }
      }
      if ((off & 0x3FFFF) < 2048) esp_task_wdt_reset();
      if (n < 2048) break;
    }
    free(buf);
  }
  f.seek(0);
  if (blk_type) *blk_type = type;
  if (type >= 10 && type <= 27) return (type & 1) ? 0 : 1;
  if (type >= 28 && type <= 31) return -1;          // DWLR board firmware (28 SPATIKA, 30 KSNDMC; 29/31 kept for it)
  // No block, type 0, or an AIO9 type added after this firmware: fw_version.txt decides
  const size_t len = sd_ver ? strlen(sd_ver) : 0;
  if (len >= 2 && sd_ver[len - 2] == '-') {
    if (sd_ver[len - 1] == 'N' || sd_ver[len - 1] == 'n') return 1;
    if (sd_ver[len - 1] == 'M' || sd_ver[len - 1] == 'm') return 0;
  }
  return -1;
}

static void ota_install(const esp_partition_t *part) {
  if (seconds_to_boundary() < OTA_INSTALL_NEEDS_S) {
    debugln("[OTA] File complete: installing next slot (too close to the boundary).");
    return;
  }
  // The whole file, as written, against the file CRC the server gave
  uint32_t crc = 0;
  for (uint32_t off = 0; off < st.size; off += 2048) {
    const uint32_t n = (st.size - off > 2048) ? 2048 : st.size - off;
    if (esp_partition_read(part, off, ota_buf, n) != ESP_OK) {
      crc = ~st.file_crc;
      break;
    }
    crc = ota_crc32(crc, ota_buf, n);
    if ((off & 0x3FFFF) == 0) esp_task_wdt_reset();
  }
  if (crc != st.file_crc) {
    // v6.61: at most OTA_MAX_REFETCH times: a flash fault must not mean a 1.3 MB download every slot
    if (++st.crashes >= OTA_MAX_REFETCH) {
      debugln("[OTA] Whole-file CRC wrong again: not fetched again.");
      st.phase = 'F';
      st.why = OTA_WHY_DAMAGED;
    } else {
      debugln("[OTA] Whole-file CRC wrong: downloading again.");
    }
    st.have = 0;
    ota_save();
    return;
  }
  const int32_t itype = ota_image_type(part, st.size);
  if (itype != ota_type()) {
    // firmware of another station type (or none): not over the air. Change type with an SD card update.
    debugf("[OTA] Image is for station type %ld, this unit is %d: refused (use an SD card to change type).\n",
           (long)itype, ota_type());
    st.phase = 'F';
    st.why = OTA_WHY_TYPE;
    ota_save();
    return;
  }
  const esp_err_t r = esp_ota_set_boot_partition(part);   // checks the image as well
  if (r != ESP_OK) {
    debugf("[OTA] Image refused by the bootloader check (%d): not taken again.\n", (int)r);
    st.phase = 'F';
    st.why = OTA_WHY_CHECK;
    ota_save();
    return;
  }
  st.phase = 'I';
  st.prev = esp_ota_get_running_partition()->address;   // to go back to if the new image fails
  st.crashes = 0;
  ota_save();
  debugf("[OTA] Image %08lX checked and set to boot: restarting.\n", (unsigned long)st.image_id);
  ota_sock_close();
  // No file write in flight when the power goes
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(10000)) == pdTRUE) {
    vTaskDelay(500 / portTICK_PERIOD_MS);
  }
  digitalWrite(26, LOW);   // modem off
  vTaskDelay(1500 / portTICK_PERIOD_MS);
  keep_tips_handover(st.image_id);   // v7.07
  keep_state_invalidate();   // v7.02: the new image re-anchors (an older one would not keep the words)
  ESP.restart();
}

// v7.07: the rain tips counted since the last slot are handed to the image being installed (NVS "keep-tip"):
// the install restart re-anchors, which lost up to 15 min of rain at every update. Only the image with that
// ID takes them; any image of 7.07 or later that finds them clears them, so they are never added twice or
// by another image (an older image never reads them).
void keep_tips_handover(uint32_t to_image) {
#if (SYSTEM == 0) || (SYSTEM == 2) || (SYSTEM == 3)
  const uint32_t pending = keep_rf_pending(rf_count.val);
  Preferences p;
  if (!p.begin("keep-tip", false)) return;
  if (pending > 0 && pending <= 5000) {
    p.putUInt("img", to_image);
    p.putUInt("rf", pending);
    debugf("[OTA] %lu rain tips since the last slot handed to the new image.\n", (unsigned long)pending);
  } else {
    p.clear();
  }
  p.end();
#endif
}

// At boot, when the kept anchors are not valid: tips handed over by the image that installed this one.
uint32_t keep_tips_take() {
  uint32_t rf = 0;
  Preferences p;
  if (p.begin("keep-tip", true)) {
    const bool there = p.isKey("img");
    const uint32_t img = p.getUInt("img", 0);
    rf = p.getUInt("rf", 0);
    p.end();
    if (!there) return 0;
    if (img != running_image_id() || rf > 5000) rf = 0;
    if (p.begin("keep-tip", false)) {
      p.clear();
      p.end();
    }
  }
  return rf;
}

// v6.64 (23 Nov 2026): SEND STATUS on the keypad also reaches the office page: the unit's check marked
// k=1 with what it sees now (battery, signal, network, operator, records waiting, SD card). The office keeps
// it apart from the daily health report and answers OTA NONE: the button never starts a download. A
// technician on site sees at once whether the unit reaches the office server. Called with modemMutex held
// and the modem on the network (gprs_core.ino, keypad SEND STATUS). True if the office answered.
bool ota_keypad_status() {
#if ENABLE_ESP_OTA == 1
  if (ota_type() == 0) return false;
  OtaState ks;                 // the saved state, read into our own copy (st belongs to the slot path)
  ota_read_state(ks);
  char stn[16], wait[12];
  ota_station_id(stn, sizeof(stn));
  ota_wait_code(wait, sizeof(wait));
  const bool failed = (ks.phase == 'F');
  static char path[400];
  snprintf(path, sizeof(path), "/lpc/check?id=%s&p=%d&cc=00000000&v=%s&c=%08lX&s=%c&t=%08lX&w=%s&k=1", stn,
           ota_type(), FIRMWARE_VERSION, (unsigned long)running_image_id(),
           ks.phase == 'D' ? '1' : failed ? '3' : ks.phase == 'T' ? '2' : '0',
           (unsigned long)(failed ? ks.image_id : 0), wait);
  hd_addf(path, sizeof(path), "bv", "%.2f", li_bat_val);
  if (signal_strength < 0 && signal_strength > -120) hd_addf(path, sizeof(path), "sig", "%d", (int)signal_strength);
  hd_add(path, sizeof(path), "net", isLTE ? "4" : "2");
  if (carrier[0]) hd_add(path, sizeof(path), "op", carrier);
  hd_addf(path, sizeof(path), "q", "%d", get_total_backlogs(false));
  hd_add(path, sizeof(path), "sd", sd_card_ok ? "1" : "0");
  int status = 0;
  const uint8_t *body = NULL;
  ota_srv_port = 0;   // v7.06: which office this time
  const int blen = ota_http_get(path, &body, &status);
  const bool ok = blen >= 4 && status == 200 && strncmp((const char *)body, "OTA ", 4) == 0;
  ota_server_note(ok);
  ota_sock_close();
  if (ok) {
    office_cmd_misses = 0;                     // v7.06: the office can be reached: commands are asked for again,
    office_cmd_follow = OFFICE_CMD_FOLLOW;     // and in each of the next slots
  }
  debugf("[OTA] SEND STATUS: %s (HTTP %d)\n", ok ? "the office answered" : "no answer from the office", status);
  return ok;
#else
  return false;
#endif
}

// ---------------------------------------------------------------- commands from the office page (v7.06)
// User, 16/12/2026: the VARSHA commands from the office page, as SMS is unreliable. Once an hour (OFFICE_CMD_EVERY
// slots, spread by station number) and for OFFICE_CMD_FOLLOW slots after a command or a SEND STATUS, after the
// slot's record, the unit asks
//   GET /lpc/cmd?id=E<stn>&p=<type>&v=<version>                       ->  "CMD NONE" or "CMD <n> <NAME>"
// runs it, and gives its answer with the next request, which may bring the next command:
//   GET /lpc/cmd?id=E<stn>&p=<type>&v=<version>&a=<n>&r=OK|UNKNOWN[&<field>=<value>...]
// The office gives a command again until it is answered (8 times at most), so a lost answer costs only a repeat: the
// commands below are safe to repeat and change no setting. An office server from before this answers
// 404: no commands. SMS stays as it was.
//   STATUS  health_append_status()          CONFIG  versions, servers, modes
//   GPS     a fresh location                UPDATE  the OTA check now (ota_slot_step, same slot)
//
// Commands that change something (user, 16/12/2026: all the SMS ones): the link is plain HTTP, so they are signed
// with a key only the office and the firmware have (SEC_OFFICE_CMD, secrets.h). The unit's question carries a new
// random number each time (z=); the office signs its command together with it:
//   "CMD <n> SET <made at> <HMAC-SHA256> <text>"      signed: "AIO9CMD1|<id>|<z>|<n>|<made at>|<text>"
// so a command made up, altered, for another station or recorded earlier is refused (r=BADSIG). The text is that
// of the SMS without VARSHA and runs the same code (remote_change_run, sms_remote.ino). Its number is kept in
// NVS before it runs: given again (the answer was lost, or the unit restarted) it is answered, not run again.
// Answer: &a=<n>&r=OK|FAIL&g=<HMAC, first 32>&m=<what happened>   signed: "AIO9ANS1|<n>|<made at>|<r>|<m>"
#define OFFICE_CMD_MAX 4            // commands a slot
#define OFFICE_CMD_NEEDS_S 180      // not started this close to the next slot boundary
#define OFFICE_CMD_GPS_NEEDS_S 300  // a location takes up to 1.5 min: left for the next slot if later
// Battery (user, 16/12/2026). The modem is on for the slot's record anyway; a question adds a few seconds. Where
// the office can't be reached (a SIM that blocks it, no network) a try takes up to about 40 s: one connection
// only, and after this many questions in a row with no answer none is asked until the office has answered the
// twice-a-day update check or a SEND STATUS. Nothing is asked on a GPRS battery known to be below the limit.
#define OFFICE_CMD_QUIET_AFTER 4
#define OFFICE_CMD_MIN_BATTERY_V 3.7f   // only where the unit is known to have the divider (gprs_bat_low_known)
static bool office_update_asked = false;

// ---- v7.06 office command parse
// "CMD 12 STATUS": the command's number in *id, its name in name. False: no command (or not understood).
static bool office_cmd_parse(const char *answer, unsigned long *id, char *name, size_t n) {
  char w[16] = "";
  unsigned long v = 0;
  if (sscanf(answer, "CMD %lu %15[A-Z_]", &v, w) != 2 || v == 0) return false;
  *id = v;
  snprintf(name, n, "%s", w);
  return true;
}

static bool office_can_sign() { return strlen(SEC_OFFICE_CMD) >= 32; }

static bool office_hmac(const char *text, char out[65]) {
  uint8_t mac[32];
  out[0] = '\0';
  if (!office_can_sign() ||
      mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const uint8_t *)SEC_OFFICE_CMD,
                      strlen(SEC_OFFICE_CMD), (const uint8_t *)text, strlen(text), mac) != 0) {
    return false;
  }
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", mac[i]);
  return true;
}

// "CMD <n> SET <made at> <64 hex> <text>", signed for this station and this question. False: not to be run.
static bool office_set_check(const char *answer, const char *stn, const char *z, unsigned long *at, const char **text) {
  static char said[320];
  char sig[65] = "", want[65];
  unsigned long n = 0;
  int pos = 0;
  if (sscanf(answer, "CMD %lu SET %lu %64[0-9a-f] %n", &n, at, sig, &pos) != 3 || pos == 0 || strlen(sig) != 64) {
    return false;
  }
  *text = answer + pos;
  const int len = snprintf(said, sizeof(said), "AIO9CMD1|%s|%s|%lu|%lu|%s", stn, z, n, *at, *text);
  if (len <= 0 || len >= (int)sizeof(said) || !office_hmac(said, want)) return false;
  uint8_t diff = 0;
  for (int i = 0; i < 64; i++) diff |= (uint8_t)(sig[i] ^ want[i]);
  return diff == 0;
}

// Runs a checked command once and puts the answer at the end of path.
static void office_set_run(unsigned long id, unsigned long at, const char *text, char *path, size_t n) {
  static char msg[200], said[280];
  char sig[65];
  bool ok = false;
  Preferences p;
  msg[0] = '\0';
  if (!p.begin("cmd-cfg", false)) {
    snprintf(msg, sizeof(msg), "NOT DONE: flash write failed");
  } else if (p.getULong("n", 0) == id && p.getULong("at", 0) == at) {
    debugf("[CMD] Office command %lu was done already: answered again.\n", id);
    ok = p.getBool("ok", false);
    p.getString("msg", msg, sizeof(msg));
    p.end();
  } else {
    const bool noted = p.putString("msg", "NO RESULT: the unit restarted while doing it") > 0 && p.putBool("ok", false) > 0 &&
                       p.putULong("at", at) > 0 && p.putULong("n", id) > 0;
    p.end();
    if (!noted) {
      snprintf(msg, sizeof(msg), "NOT DONE: flash write failed");
    } else {
      ok = remote_change_run(text, msg, sizeof(msg));
      if (p.begin("cmd-cfg", false)) {
        p.putString("msg", msg);
        p.putBool("ok", ok);
        p.end();
      }
    }
  }
  msg[160] = '\0';
  debugf("[CMD] %s: %s\n", ok ? "Done" : "Not done", msg);
  snprintf(said, sizeof(said), "AIO9ANS1|%lu|%lu|%s|%s", id, at, ok ? "OK" : "FAIL", msg);
  office_hmac(said, sig);
  size_t l = strlen(path);
  l += snprintf(path + l, n - l, "&a=%lu&r=%s&g=%.32s&m=", id, ok ? "OK" : "FAIL", sig);
  for (const char *c = msg; *c && l + 4 < n; c++) {
    if (isalnum((unsigned char)*c) || *c == '.' || *c == '-' || *c == '_') {
      path[l++] = *c;
      path[l] = '\0';
    } else {
      l += snprintf(path + l, n - l, "%%%02X", (unsigned char)*c);
    }
  }
}

// The start of a question, with a new random number in z
static void office_cmd_question(char *out, size_t n, const char *stn, char z[17]) {
  snprintf(z, 17, "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
  snprintf(out, n, "/lpc/cmd?id=%s&p=%d&v=%s", stn, ota_type(), FIRMWARE_VERSION);
  if (office_can_sign()) {
    // v7.07: h = the question signed ("AIO9Q1|<id>|<z>"): the office hands a signed command (and counts the
    // offer) only to the unit itself; anyone could ask before, read the text and use up its 8 offers
    char said[48], sig[65];
    snprintf(said, sizeof(said), "AIO9Q1|%s|%s", stn, z);
    office_hmac(said, sig);
    const size_t l = strlen(out);
    snprintf(out + l, n - l, "&z=%s&h=%.16s", z, sig);
  }
  health_append_hourly(out, n);   // u=: battery, slots sent today, records waiting
}

// Once an hour, the slot by station number (as the update check), and while somebody is at work on this station
static bool office_cmd_slot(int slot, const char *stn) {
  if (office_cmd_follow > 0) {
    office_cmd_follow--;
    return true;
  }
  return (slot + 192 - OTA_DAY_SLOT % 96 - atoi(stn + 1) % 4) % OFFICE_CMD_EVERY == 0;
}
static bool office_cmd_low_slot(int slot, const char *stn) {   // of the hourly ones, every 4th
  return (slot + 192 - OTA_DAY_SLOT % 96 - atoi(stn + 1) % 4) % (4 * OFFICE_CMD_EVERY) == 0;
}
// ---- end of v7.06 office command parse

void office_cmd_step(int slot) {
#if ENABLE_ESP_OTA == 1 && ENABLE_OFFICE_CMD == 1
  office_update_asked = false;
  if (ota_type() == 0 || seconds_to_boundary() < OFFICE_CMD_NEEDS_S) return;
  char stn[16];
  ota_station_id(stn, sizeof(stn));
  if (!office_cmd_slot(slot, stn)) return;
  if (office_cmd_misses >= OFFICE_CMD_QUIET_AFTER) {
    debugln("[CMD] Office not reached lately: not asked until an update check or SEND STATUS gets through.");
    return;
  }
  // v7.06: every 4 hours, not never: a unit stopped from the office whose battery reads low for good (a divider gone
  // bad) could not be started again from the office
  if (gprs_bat_low_known(OFFICE_CMD_MIN_BATTERY_V) && !office_cmd_low_slot(slot, stn)) {
    debugln("[CMD] GPRS battery low: office asked for commands every 4 hours only.");
    return;
  }
  if (xSemaphoreTake(modemMutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
    debugln("[CMD] Modem busy: office not asked this slot.");
    return;
  }
  char z[17], asked_z[17];
  static char path[760], answer[320];
  ota_srv_port = 0;   // v7.06: which office this time (ota_server_load)
  office_cmd_question(path, sizeof(path), stn, z);
  for (int done = 0;; done++) {
    int status = 0;
    const uint8_t *body = NULL;
    ota_http_tries = done ? 2 : 1;   // an answer is worth a second connection: lost, the command runs again
    const int blen = ota_http_get(path, &body, &status);
    ota_http_tries = 2;
    // Before any command runs: SET_OTA_SERVER changes the address
    if (done == 0) ota_server_note(status == 200 && blen >= 4 && strncmp((const char *)body, "CMD ", 4) == 0);
    if (blen < 0 || status == 0) {
      office_cmd_misses++;
      debugf("[CMD] No answer from the office (%u in a row).\n", (unsigned)office_cmd_misses);
      break;
    }
    office_cmd_misses = 0;
    char name[16];
    unsigned long id = 0;
    const int alen = blen < (int)sizeof(answer) - 1 ? blen : (int)sizeof(answer) - 1;
    snprintf(answer, sizeof(answer), "%.*s", alen, (const char *)body);
    answer[strcspn(answer, "\r\n")] = '\0';
    if (status != 200 || !office_cmd_parse(answer, &id, name, sizeof(name))) {
      debugln("[CMD] No command from the office.");
      break;
    }
    if (done >= OFFICE_CMD_MAX || pending_manual_status || pending_manual_gps ||
        seconds_to_boundary() < OFFICE_CMD_NEEDS_S) {
      debugln("[CMD] The office has another command: next slot.");
      break;
    }
    debugf("[CMD] Office command %lu: %s\n", id, name);
    office_cmd_follow = OFFICE_CMD_FOLLOW;
    snprintf(asked_z, sizeof(asked_z), "%s", z);
    office_cmd_question(path, sizeof(path), stn, z);   // the answer goes with the next question
    if (strcmp(name, "SET") == 0) {
      unsigned long at = 0;
      const char *text = "";
      if (office_set_check(answer, stn, asked_z, &at, &text)) {
        // SET_OTA_SERVER: the answer still goes to the office that gave the command; the new one from the end
        // of this step
        char host_now[sizeof(ota_srv_host)];
        snprintf(host_now, sizeof(host_now), "%s", ota_server_host());
        const int port_now = ota_server_port();
        if (strncmp(text, "SIM_NUMBER", 10) == 0) ota_sock_close();   // v7.07: USSD and SMS want the modem to themselves
        office_set_run(id, at, text, path, sizeof(path));
        snprintf(ota_srv_host, sizeof(ota_srv_host), "%s", host_now);
        ota_srv_port = port_now;
      } else {
        debugln("[CMD] Signature wrong: command refused.");
        const size_t l = strlen(path);
        // v7.07: gb = this answer signed ("AIO9BAD1|<id>"): a BADSIG without it cancelled any command
        char said[32], sig[65];
        snprintf(said, sizeof(said), "AIO9BAD1|%lu", id);
        office_hmac(said, sig);
        snprintf(path + l, sizeof(path) - l, "&a=%lu&r=BADSIG&gb=%.32s", id, sig);
      }
      continue;
    }
    const size_t plen = strlen(path);
    snprintf(path + plen, sizeof(path) - plen, "&a=%lu&r=OK", id);
    if (strcmp(name, "STATUS") == 0) {
      health_append_status(path, sizeof(path));
    } else if (strcmp(name, "CONFIG") == 0) {
      hd_addf(path, sizeof(path), "img", "%08lX", (unsigned long)running_image_id());
      hd_add(path, sizeof(path), "unit", UNIT);
      hd_addf(path, sizeof(path), "mode", "%d", server_mode);
      const srv1_addr_t *a1 = srv1_now(&srv1, &srv1_built_in);
      hd_addf(path, sizeof(path), "s1", "%.38s:%.6s", a1->host, a1->port);
      hd_addf(path, sizeof(path), "s1t", "%d", (int)srv1.state);   // 0 built-in, 1 on trial, 2 kept, 3 new one given up
      if (secondaryServer.serverName[0]) {
        hd_addf(path, sizeof(path), "s2", "%.38s:%.6s", secondaryServer.serverName, secondaryServer.Port);
      }
      hd_addf(path, sizeof(path), "srv", "%.38s:%d", ota_server_host(), ota_server_port());
      hd_addf(path, sizeof(path), "nums", "%d", sms_office_number_count());
      hd_add(path, sizeof(path), "stop", live_post_muted ? "1" : "0");
    } else if (strcmp(name, "GPS") == 0) {
      if (seconds_to_boundary() < OFFICE_CMD_GPS_NEEDS_S) {
        debugln("[CMD] Too late in the slot for a location: next slot.");
        break;
      }
      ota_sock_close();                           // the location needs the modem's data context to itself
      const bool fresh = get_gps_coordinates(true);
      const bool have = (lati != 0.0 || longi != 0.0);
      if (have) hd_addf(path, sizeof(path), "gps", "%.5f,%.5f", lati, longi);
      hd_add(path, sizeof(path), "fix", fresh ? "NEW" : have ? "SAVED" : "NONE");
    } else if (strcmp(name, "UPDATE") == 0) {
      office_update_asked = true;                 // ota_slot_step, called next
    } else {
      snprintf(path + plen, sizeof(path) - plen, "&a=%lu&r=UNKNOWN", id);
    }
  }
  ota_sock_close();
  ota_srv_port = 0;   // read again at the next use: SET_OTA_SERVER may have changed it
  xSemaphoreGive(modemMutex);
#else
  (void)slot;
#endif
}

void ota_slot_step(int slot) {
#if ENABLE_ESP_OTA == 1
  const bool asked = office_update_asked;   // v7.06: CHECK FOR UPDATE from the office page
  office_update_asked = false;
  // v6.61: a unit stopped by SMS (VARSHA STOP) still checks in: the office sees it (health "STOPPED")
  // instead of a station gone silent, and can still update it
  if (ota_type() == 0) return;
  if (!spare_claim_for_ota()) {        // v7.01: the keypad SD FW UPDATE is writing the spare slot
    debugln("[OTA] SD card firmware update running: OTA step put off.");
    return;
  }
  OtaStepRelease release_on_return;
  // A new image on trial that has just delivered this slot's record is confirmed now, so the check
  // below already reports it kept (otherwise the office showed "On trial" for one more slot).
  // v6.56c: while a new image is on trial the unit checks every slot, and once more in the slot it is
  // confirmed, so the office sees "On trial" and then "Updated" at once instead of at the next
  // twice-a-day check (up to 12 h later).
  ota_load();
  const bool was_on_trial = (st.phase == 'T');
  ota_confirm_locked();   // v7.07: this step holds the claim (ota_confirm_step would refuse)
  ota_load();
  const uint32_t running = running_image_id();
  if (!was_on_trial && !asked && !ota_kept_to_report && !ota_due(slot)) return;
  if (xSemaphoreTake(modemMutex, pdMS_TO_TICKS(10000)) != pdTRUE) {
    debugln("[OTA] Modem busy: check put off.");
    return;
  }
  char stn[16];
  static char path[760];
  ota_station_id(stn, sizeof(stn));
  const bool failed = (st.phase == 'F');
  char wait[12];
  ota_wait_code(wait, sizeof(wait));
  snprintf(path, sizeof(path), "/lpc/check?id=%s&p=%d&cc=00000000&v=%s&c=%08lX&s=%c&t=%08lX&w=%s", stn,
           ota_type(), FIRMWARE_VERSION, (unsigned long)running,
           st.phase == 'D' ? '1' : failed ? '3' : st.phase == 'T' ? '2' : '0',   // 2: new image on trial
           (unsigned long)(failed ? st.image_id : 0), wait);
  if (failed && st.why) {                         // v6.61: why it was given up
    const size_t l = strlen(path);
    snprintf(path + l, sizeof(path) - l, "&e=%c", st.why);
  }
  // v6.57: the daily health report rides on the day check (health_day.ino), as on the LPC units
  const bool with_report = health_report_due();
  if (with_report) health_append_report(path, sizeof(path));
  int status = 0;
  const uint8_t *body = NULL;
  ota_srv_port = 0;   // v7.06: which office this time (ota_server_load)
  const int blen = ota_http_get(path, &body, &status);
  ota_server_note(blen >= 4 && status == 200 && strncmp((const char *)body, "OTA ", 4) == 0);
  char answer[80] = "";
  if (ota_kept_to_report && st.phase != 'T') ota_kept_to_report--;   // one try used; an answer ends it below
  if (blen > 0 && status == 200) {
    snprintf(answer, sizeof(answer), "%.*s", blen < 79 ? blen : 79, (const char *)body);
    if (with_report && strncmp(answer, "OTA ", 4) == 0) health_report_sent();
    if (strncmp(answer, "OTA ", 4) == 0) office_cmd_misses = 0;   // v7.06: commands are asked for again
    if (strncmp(answer, "OTA ", 4) == 0 && st.phase != 'T') ota_kept_to_report = 0;   // v7.07: the office knows
  }
  // v7.04: a unit stopped by SMS (VARSHA STOP) sends no records, so a new image on trial could never
  // deliver one: it stayed on trial for good (neither kept nor given back) and checked every slot. For
  // such a unit an answer from the office is the proof the new image works: it is kept. No answer in
  // OTA_CONFIRM_SLOTS checks in a row: it goes back to the old image, as for a unit that delivers nothing.
  static RTC_DATA_ATTR uint8_t muted_trial_misses = 0;
  if (st.phase != 'T' || !live_post_muted) {
    muted_trial_misses = 0;
  } else if (strncmp(answer, "OTA ", 4) == 0) {
    muted_trial_misses = 0;
    st.phase = '-';
    st.crashes = 0;
    ota_save();
    esp_ota_mark_app_valid_cancel_rollback();
    ota_kept_to_report = OTA_CONFIRM_SLOTS;   // v7.07: this check still said "on trial": the next slot's says kept
    debugln("[OTA] New firmware (sending stopped by SMS) reached the office: confirmed.");
  } else if (++muted_trial_misses >= OTA_CONFIRM_SLOTS) {
    muted_trial_misses = 0;
    ota_sock_close();
    xSemaphoreGive(modemMutex);
    ota_go_back("sending stopped and no office answer in 2 h", OTA_WHY_NODATA);
    return;
  }
  if (strncmp(answer, "OTA ", 4) != 0) {
    debugf("[OTA] No answer from %s (HTTP %d)\n", ota_server_host(), status);
  } else {
    unsigned long size = 0, fcrc = 0, icrc = 0;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (strncmp(answer, "OTA FW ", 7) != 0 || sscanf(answer + 7, "%lu %8lx %8lx", &size, &fcrc, &icrc) != 3) {
      debugln("[OTA] Nothing new.");
      if (st.phase == 'D') {
        st.phase = '-';
        st.have = 0;
        ota_save();
      }
    } else if (!part || size < 1000 || size > part->size || icrc == running) {
      debugln("[OTA] Offer ignored (size, no spare slot, or already running).");
    } else if (failed && st.image_id == icrc) {
      debugln("[OTA] The offered firmware failed here before: not taken.");
    } else if (st.phase == 'T') {
      // v6.61: a new image on trial keeps its trial (and its way back) until it has delivered a record
      debugln("[OTA] New firmware on trial: another download waits until it is confirmed.");
    } else if (wait[0] == 'q') {   // v7.04: the battery wait ('b') removed: no battery check for updates
      debugf("[OTA] Download put off: %s record(s) still to send first.\n", wait + 1);
    } else {
      if (st.phase != 'D' || st.file_crc != fcrc || st.size != size) {
        st = {(uint32_t)fcrc, (uint32_t)icrc, (uint32_t)size, 0, 'D', 0, 0, 0};
        ota_save();
      }
      ota_download(stn, part);
      if (st.phase == 'D' && st.have >= st.size) ota_install(part);
    }
  }
  ota_sock_close();
  xSemaphoreGive(modemMutex);
#else
  (void)slot;
#endif
}
