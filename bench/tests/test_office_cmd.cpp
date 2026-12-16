// v7.06 bench test: the office command step (ota_esp.ino office_cmd_step), the real code cut out of the source,
// talking to a running lpc_ota.py over HTTP. From bench/tests, with T any scratch folder:
//   sed -n '/^#define OFFICE_CMD_MAX/,/^void ota_slot_step/p' ../../ota_esp.ino | sed '$d' > $T/cmd.inc
//   c++ -std=c++17 -Wall -I$T test_office_cmd.cpp -o $T/t
//   $T/t <port> <slot> [late|gpsfail|down|up|lowbat|batok|loseans|reached] ...   a slot step per number
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#define RTC_DATA_ATTR
#define ENABLE_ESP_OTA 1
#define ENABLE_OFFICE_CMD 1
#define OFFICE_CMD_EVERY 1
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
static char UNIT[15] = "KSNDMC_TRG";
static int ota_http_tries = 2, office_cmd_misses = 0, low_bat = 0, real_port = 0, lose_answers = 0;
static bool gprs_bat_low_known(float v) { return low_bat && v > 3.6f; }
static double lati = 0, longi = 0;
static int ota_type() { return 11; }
static int seconds_to_boundary() { return secs; }
static uint32_t running_image_id() { return 0x75F8B1FA; }
static void ota_station_id(char *o, size_t n) { snprintf(o, n, "E001982"); }
static const char *ota_server_host() { return "devctl.spatika.net"; }
static int ota_server_port() { return 80; }
static int sms_office_number_count() { return 5; }
static void ota_sock_close() { sock_open = 0; }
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
  std::string c = "curl -s -m 5 -w '\\n%{http_code}' 'http://127.0.0.1:" + std::to_string(port) + path + "'";
  FILE *p = popen(c.c_str(), "r");
  size_t n = fread(buf, 1, sizeof buf - 1, p); pclose(p); buf[n] = 0;
  char *e = strrchr(buf, '\n');
  if (!e || (*status = atoi(e + 1)) == 0) return -1;
  *e = 0; *body = (uint8_t *)buf; return (int)strlen(buf);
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
    if (!strcmp(v[i], "batok")) { low_bat = 0; continue; }
    if (!strcmp(v[i], "reached")) { office_cmd_misses = 0; continue; }   // as the update check / SEND STATUS
    requests = 0;
    office_cmd_step(atoi(v[i]));
    printf("SLOT %s requests=%d update=%d lock=%d\n", v[i], requests, (int)office_update_asked, taken);
    if (taken || ota_http_tries != 2) return 1;
  }
}
