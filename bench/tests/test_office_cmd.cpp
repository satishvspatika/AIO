// v7.06 bench test: the office command step (ota_esp.ino office_cmd_step), the real code cut out of the source,
// talking to a running lpc_ota.py over HTTP. From bench/tests, with T any scratch folder:
//   sed -n '/^#define OFFICE_CMD_MAX/,/^void ota_slot_step/p' ../../ota_esp.ino | sed '$d' > $T/cmd.inc
//   c++ -std=c++17 -Wall -I$T test_office_cmd.cpp -o $T/t
//   $T/t <port> <slot> [late|gpsfail|down|up|lowbat|batok|loseans|getans|reached|forge|replay|follow] ...   a slot step
//   per number. Signed commands: key below; forge = the answer altered on the way, replay = the last signed command given again.
//   test_office_cmd.sh runs the whole exchange.
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <map>
#include <cctype>
#include <CommonCrypto/CommonHMAC.h>
#define RTC_DATA_ATTR
#define ENABLE_ESP_OTA 1
#define ENABLE_OFFICE_CMD 1
#define OFFICE_CMD_EVERY 4
#define OTA_DAY_SLOT 17
#define OFFICE_CMD_FOLLOW 4
static uint8_t office_cmd_follow = 0;
#define SEC_OFFICE_CMD "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define MBEDTLS_MD_SHA256 0
static int mbedtls_md_info_from_type(int) { return 0; }
static int mbedtls_md_hmac(int, const uint8_t *k, size_t kn, const uint8_t *t, size_t tn, uint8_t *out) {
  CCHmac(kCCHmacAlgSHA256, k, kn, t, tn, out);
  return 0;
}
static uint32_t esp_random() { return arc4random(); }
static std::map<std::string, std::string> nvs;
struct Preferences {
  bool begin(const char *, bool) { return true; }
  void end() {}
  unsigned long getULong(const char *k, unsigned long d) { return nvs.count(k) ? strtoul(nvs[k].c_str(), 0, 10) : d; }
  bool getBool(const char *k, bool d) { return nvs.count(k) ? nvs[k] == "1" : d; }
  void getString(const char *k, char *o, size_t n) { snprintf(o, n, "%s", nvs[k].c_str()); }
  size_t putULong(const char *k, unsigned long v) { nvs[k] = std::to_string(v); return 4; }
  size_t putBool(const char *k, bool v) { nvs[k] = v ? "1" : "0"; return 1; }
  size_t putString(const char *k, const char *v) { nvs[k] = v; return strlen(v); }
};
static char ota_srv_host[48] = ""; static int ota_srv_port = 0;
static std::string saved_host = "devctl.spatika.net";   // what NVS holds
static int runs = 0;
static int sock_open_now();
static bool remote_change_run(const char *text, char *out, size_t n) {
  runs++;
  printf("RUN %s\n", text);
  if (!strncmp(text, "SET_OTA_SERVER ", 15)) { saved_host = std::string(text + 15, strcspn(text + 15, " ")); ota_srv_port = 0; }
  if (!strncmp(text, "SIM_NUMBER", 10)) {   // v7.07: as sim_number_find answers
    printf("SOCK %s\n", sock_open_now() ? "OPEN" : "CLOSED");
    snprintf(out, n, "STN 001982 SIM 9480012345 (USSD) ICCID 89917190324928135642 BSNL. TEST SMS SENT to 9980945474");
    return true;
  }
  snprintf(out, n, "STN 001982 DID %s & 100%% +/ok", text);
  return strstr(text, "DEL_NUM") == nullptr;
}
#define FIRMWARE_VERSION "7.06"
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define debugf(...) printf(__VA_ARGS__)
#define debugln(x) printf("%s\n", x)
static int modemMutex, taken = 0, secs = 700, gps_ok = 1, requests = 0, port = 0, sock_open = 0;
static int xSemaphoreTake(int, int) { taken++; return pdTRUE; }
static void xSemaphoreGive(int) { taken--; }
static bool pending_manual_status = false, pending_manual_gps = false, live_post_muted = false;
static int server_mode = 2;
static struct { char serverName[64] = "rtdas.example.net"; char Port[6] = "8085"; } secondaryServer;
#include "../../server1.h"
static srv1_addr_t srv1_built_in = {"built.example.net", "/p", "80", "k"};
static srv1_t srv1 = {0, SRV1_TRIAL, 0, 0, {"rec.example.net", "/p", "8085", "k"}, {}};
static char UNIT[15] = "KSNDMC_TRG";
static int ota_http_tries = 2, office_cmd_misses = 0, low_bat = 0, real_port = 0, lose_answers = 0, forge = 0, replay = 0;
static std::string last_set;
static bool gprs_bat_low_known(float v) { return low_bat && v > 3.6f; }
static double lati = 0, longi = 0;
static int ota_type() { return 11; }
static int seconds_to_boundary() { return secs; }
static uint32_t running_image_id() { return 0x75F8B1FA; }
static void ota_station_id(char *o, size_t n) { snprintf(o, n, "E001982"); }
static const char *ota_server_host() {
  if (!ota_srv_port) { snprintf(ota_srv_host, sizeof ota_srv_host, "%s", saved_host.c_str()); ota_srv_port = 80; }
  return ota_srv_host;
}
static int ota_server_port() { ota_server_host(); return ota_srv_port; }
static int sms_office_number_count() { return 5; }
static void ota_server_note(bool ok) { printf("NOTE %d\n", ok); }   // v7.06: once a step, before any command runs
static void ota_sock_close() { sock_open = 0; }
static int sock_open_now() { return sock_open; }
static bool get_gps_coordinates(bool) {
  if (sock_open) { printf("FAIL: location asked with the office socket open\n"); exit(1); }
  if (gps_ok) { lati = 12.97160; longi = 77.59460; }
  return gps_ok;
}
static void hd_add(char *o, size_t n, const char *k, const char *v) {
  size_t l = strlen(o);
  l += snprintf(o + l, n - l, "&%s=", k);
  for (; *v && l + 4 < n; v++) {
    if (*v == ' ') { memcpy(o + l, "%20", 3); l += 3; } else o[l++] = *v;
  }
  o[l] = 0;
}
static void hd_addf(char *o, size_t n, const char *k, const char *f, ...) {
  char v[48]; va_list a; va_start(a, f); vsnprintf(v, sizeof v, f, a); va_end(a); hd_add(o, n, k, v);
}
static void health_append_hourly(char *o, size_t n) { hd_add(o, n, "u", getenv("HOURLY") ? getenv("HOURLY") : "4.05,20261219,21,0"); }
static void health_append_status(char *o, size_t n) {
  for (auto kv : {"hs=NO_GPS.RAIN_SPIKE", "bv=4.07", "sv=10.48", "sig=-85", "net=2", "op=Airtel", "q=1", "sd=0", "rst=1",
                  "wdt=0", "clk=0", "pon=2", "last=2026-12-16 11:30", "now=2026-12-16 11:33"}) {
    std::string s(kv); size_t e = s.find('='); hd_add(o, n, s.substr(0, e).c_str(), s.substr(e + 1).c_str());
  }
}
static int ota_http_get(const char *path, const uint8_t **body, int *status) {
  static char buf[4096];
  const bool answer = strstr(path, "&a=") != nullptr;
  if (ota_http_tries != (answer ? 2 : 1)) { printf("FAIL: connections allowed\n"); exit(1); }
  if (answer && lose_answers) { requests++; *status = 0; *body = nullptr; return -1; }
  requests++; sock_open = 1; *status = 0; *body = nullptr;
  printf("%s to %s\n", answer ? "ANSWER" : "ASK", ota_server_host());
  std::string c = "curl -s -m 5 -w '\\n%{http_code}' 'http://127.0.0.1:" + std::to_string(port) + path + "'";
  FILE *p = popen(c.c_str(), "r");
  size_t n = fread(buf, 1, sizeof buf - 1, p); pclose(p); buf[n] = 0;
  char *e = strrchr(buf, '\n');
  if (!e || (*status = atoi(e + 1)) == 0) return -1;
  *e = 0;
  if (replay && !last_set.empty()) snprintf(buf, sizeof buf, "%s", last_set.c_str());
  if (strstr(buf, " SET ")) last_set = buf;
  if (forge && strstr(buf, "SET_SERVER_MODE 1")) strstr(buf, "MODE 1")[5] = '2';
  *body = (uint8_t *)buf; return (int)strlen(buf);
}
#include "cmd.inc"
int main(int c, char **v) {
  port = real_port = atoi(v[1]);
  for (int i = 2; i < c; i++) {
    if (!strcmp(v[i], "late")) { secs = 200; continue; }
    if (!strcmp(v[i], "gpsfail")) { gps_ok = 0; continue; }
    if (!strcmp(v[i], "down")) { port = 1; continue; }
    if (!strcmp(v[i], "up")) { port = real_port; continue; }
    if (!strcmp(v[i], "lowbat")) { low_bat = 1; continue; }
    if (!strcmp(v[i], "loseans")) { lose_answers = 1; continue; }
    if (!strcmp(v[i], "getans")) { lose_answers = 0; continue; }
    if (!strcmp(v[i], "forge")) { forge = 1; continue; }
    if (!strcmp(v[i], "replay")) { replay = 1; continue; }
    if (!strcmp(v[i], "follow")) { office_cmd_follow = 4; continue; }
    if (!strcmp(v[i], "batok")) { low_bat = 0; continue; }
    if (!strcmp(v[i], "reached")) { office_cmd_misses = 0; continue; }   // as the update check / SEND STATUS
    requests = 0;
    office_cmd_step(atoi(v[i]));
    printf("SLOT %s requests=%d update=%d lock=%d runs=%d\n", v[i], requests, (int)office_update_asked, taken, runs);
    if (taken || ota_http_tries != 2) return 1;
  }
}
