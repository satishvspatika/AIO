// v7.06 bench test: SET_SERVER_1 (server1.h and the real send code cut out of gprs_http.ino / gprs_health.ino) with a
// pretend modem that opens real connections to dummy_servers.py. Run by test_server1.sh.
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstdarg>
#include <chrono>
#include <map>
#include <string>
#include <cstdio>
#include <cstdlib>
#include "server1.h"
#include "sms_cmd.h"
#define DEBUG 1
static bool loud = false;
static void debugf(const char *f, ...) { if (loud) { va_list a; va_start(a, f); vprintf(f, a); va_end(a); } }
#define debugln(x) debugf("%s\n", x)
static unsigned long skew = 0;
static unsigned long millis() { return skew + std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
#define vTaskDelay(x) usleep(1000)
#define portTICK_PERIOD_MS 1
#define esp_task_wdt_reset()
#define BIHAR_ACTIVE_DOMAIN "localhost"
struct http_params { char serverName[64], IP[64], Link[64], Port[8], Key[15], Format[22]; };
static struct http_params httpSet[3], secondaryServer;
static int http_no = 1, primary_http_no = 1, server_mode = 0, success_count = 0, diag_rejected_count = 0;
static unsigned long diag_http_time_total = 0;
static char diag_http_fail_reason[32], modem_response_buf[2048], http_data[350], httpPostRequest[200];
static bool rtc_daily_sync_done = false;
static int clock_sets = 0, method2 = 0;
static void sync_rtc_from_server_tm(const char *, bool force) { clock_sets += force; }
static void sync_rtc_from_http_header(const char *) {}
static std::map<std::string, std::string> nvs; static bool nvs_fails = false;
struct Preferences {
  bool begin(const char *, bool ro) { return ro || !nvs_fails; } void end() {}
  bool isKey(const char *k) { return nvs.count(k); }
  size_t getBytes(const char *k, void *o, size_t n) { const std::string &v = nvs[k]; memcpy(o, v.data(), v.size() < n ? v.size() : n); return v.size(); }
  size_t putBytes(const char *k, const void *v, size_t n) { nvs[k] = std::string((const char *)v, n); return n; }
};
static bool net_up = true;
static struct Modem {
  std::string rx; int fd = -1; int want = 0;
  void shut() { if (fd >= 0) close(fd); fd = -1; }
  void println(const char *c) {
    char host[64]; int port, n;
    if (!strcmp(c, "AT+NETOPEN?")) rx += net_up ? "+NETOPEN: 1\r\nOK\r\n" : "+NETOPEN: 0\r\nOK\r\n";
    else if (!strcmp(c, "AT+NETOPEN")) rx += "ERROR\r\n+NETOPEN: 2\r\n";
    else if (sscanf(c, "AT+CIPOPEN=0,\"TCP\",\"%63[^\"]\",%d", host, &port) == 2) {
      shut(); fd = socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
      const bool local = !strcmp(host, "localhost") || !strcmp(host, "127.0.0.1");
      if (!local || connect(fd, (sockaddr *)&a, sizeof a)) { shut(); rx += "OK\r\n+CIPOPEN: 0,4\r\n"; } else rx += "OK\r\n+CIPOPEN: 0,0\r\n";
    } else if (sscanf(c, "AT+CIPSEND=0,%d", &n) == 1) rx += ">";
    else if (!strncmp(c, "AT+HTTPINIT", 11)) { method2++; rx += "ERROR\r\n"; }
    else { if (!strcmp(c, "AT+CIPCLOSE=0")) shut(); rx += "OK\r\n"; }
  }
  void write(const uint8_t *d, int n) { if (fd >= 0) ::write(fd, d, n); }
  int available() {
    if (fd >= 0 && rx.empty()) {
      pollfd p{fd, POLLIN, 0};
      if (poll(&p, 1, 1) > 0) { char b[512]; int n = read(fd, b, sizeof b); if (n > 0) rx.assign(b, n); else { shut(); rx = "\r\n+IPCLOSE: 0,1\r\n"; } }
    }
    return rx.size();
  }
  int read1() { int c = (unsigned char)rx[0]; rx.erase(0, 1); return c; }
  int read(int f, void *b, size_t n) { return ::read(f, b, n); }
  int read() { return read1(); }
} SerialSIT;
static bool waitForResponseNoFlush(const char *w, unsigned long ms) {
  const unsigned long t = millis();
  while (millis() - t < ms) {
    while (SerialSIT.available()) { size_t l = strlen(modem_response_buf); if (l > 2000) return false; modem_response_buf[l] = SerialSIT.read(); modem_response_buf[l + 1] = 0;
      if (strstr(modem_response_buf, w)) return true; }
    usleep(500);
  }
  return false;
}
static bool waitForResponse(const char *w, unsigned long ms) { modem_response_buf[0] = 0; return waitForResponseNoFlush(w, ms > 300 ? 300 : ms); }
static bool http_stack_prepare() { method2++; return false; }
extern srv1_t srv1; extern srv1_addr_t srv1_built_in; void server1_use();   // as globals.h
#include "srv_a.inc"      // body_is_foreign_page .. srv1_tried
#include "srv_b.inc"      // server1_load .. server1_set
#include "srv_c.inc"      // cipopen_ok .. Method 1 of send_at_cmd_data
#include "srv_d.inc"      // server1_first_try

static int P, bad = 0, rec = 0;
static void T(bool ok, const char *what) { printf("%s %s\n", ok ? "ok   " : "FAIL ", what); bad += !ok; }
static void boot() { // a wake from deep sleep: everything but flash is new
  memset(httpSet, 0, sizeof httpSet);
  http_params &h = httpSet[1];
  strcpy(h.serverName, "localhost"); strcpy(h.IP, "127.0.0.1"); strcpy(h.Link, "/old/path"); snprintf(h.Port, 8, "%d", P); strcpy(h.Key, "OLDKEY"); strcpy(h.Format, "json");
  memset(&srv1, 0x55, sizeof srv1);
  server1_load();
}
static int slot(bool wake = true) { // one slot as in send_http_data; the number of the record
  if (wake) boot();
  rec++;
  server1_use();
  srv1_trial_slot = srv1.state == SRV1_TRIAL && !(server_mode == 1 && secondaryServer.serverName[0]);
  srv1_tried = false;
  snprintf(http_data, sizeof http_data, "{\"StnNo\":\"00001981\",\"Rec\":\"%d\",\"ApiKey\":\"%s\"}", rec, httpSet[1].Key);
  success_count = 0;
  if (srv1_trial_slot) server1_first_try();
  if (success_count == 0) success_count = send_at_cmd_data(http_data, false);
  if (success_count == 0) success_count = send_at_cmd_data(http_data, false);
  if (success_count > 1) success_count = 0;
#include "srv_e.inc"      // what follows prepare_data_and_send in send_http_data
  srv1_trial_slot = false;
  return rec;
}
static bool no_record_slot() { // a slot with no new record: where the backlog would go. True: to the old server
  boot();
  server1_use();
  srv1_trial_slot = srv1.state == SRV1_TRIAL; srv1_tried = false; success_count = 2;
#include "srv_e.inc"
  return !strcmp(httpSet[1].Link, "/old/path") && !strcmp(httpSet[1].Key, "OLDKEY") && atoi(httpSet[1].Port) == P;
}
static std::string D;
static std::string got(const char *srv, int r) { // the line of record r in that server's log, if it stored it
  FILE *f = fopen((D + "/" + srv + ".log").c_str(), "r"); char l[600]; std::string out; if (!f) return out;
  const std::string w = "\"Rec\":\"" + std::to_string(r) + "\"";
  while (fgets(l, sizeof l, f)) if (!strncmp(l, "took", 4) && strstr(l, w.c_str())) out += l;
  fclose(f); return out;
}
static int set(int at, const char *path = "", const char *key = "", const char *host = "127.0.0.1") { return server1_set(host, P + at, path, key); }
enum { OLD, GOOD, JSON, PAGE, BLANK, MISSING, REJECT, CLOSE, FLAKY, NOBODY = 60 };
int main(int c, char **v) {
  D = v[1]; P = atoi(v[2]); loud = c > 3;
  boot(); int r = slot();
  T(got("old", r).size() && srv1.state == SRV1_BUILTIN, "nothing set: the firmware's own server");
  // a good new server: kept at once, the old one no longer used
  T(set(GOOD, "/new", "NEWKEY") == 1 && srv1.state == SRV1_TRIAL, "set: on trial"); T(set(GOOD, "/new", "NEWKEY") == 0, "the same again: already");
  r = slot(); std::string g = got("good", r);
  T(g.find("took /new ") == 0 && g.find("NEWKEY") != std::string::npos && srv1.state == SRV1_KEPT, "stored by the new one with its path and key: kept"); T(got("old", r).empty(), "not sent to the old one too");
  r = slot(); T(got("good", r).size() && got("old", r).empty(), "next wake: the new one"); slot(false); T(got("good", rec).size(), "awake over a slot: the new one");
  // each wrong server: the same slot's record goes to the old one, then the new one is given up
  const struct { int at; const char *what; } wrong[] = {{PAGE, "a web page with 200 OK"}, {BLANK, "200 OK but not stored"}, {MISSING, "404"}, {REJECT, "rejected"}, {CLOSE, "closes without an answer"}, {NOBODY, "nobody there"}};
  for (auto &w : wrong) {
    server1_set("", 0, "", ""); clock_sets = method2 = 0; set(w.at, "", "WRONGKEY"); bool all = true, oldkey = true, trial = true;
    for (int i = 1; i <= SRV1_STRIKES; i++) { r = slot(i % 2); std::string o = got("old", r); all &= o.size() > 0; oldkey &= o.find("OLDKEY") != std::string::npos && o.find("/old/path") != std::string::npos; trial &= (srv1.state == (i < SRV1_STRIKES ? SRV1_TRIAL : SRV1_RETURNED)); }
    char m[120]; snprintf(m, sizeof m, "%s: no record lost", w.what); T(all, m); snprintf(m, sizeof m, "%s: old path and key with the old server", w.what); T(oldkey, m);
    snprintf(m, sizeof m, "%s: given up in slot 4, not before", w.what); T(trial, m); snprintf(m, sizeof m, "%s: clock not touched, no second way tried", w.what); T(clock_sets == 0 && method2 == 0, m);
    r = slot(); T(got("old", r).size() && srv1.state == SRV1_RETURNED && !strcmp(httpSet[1].IP, "127.0.0.1"), "   afterwards the old one alone");
  }
  server1_set("", 0, "", ""); set(CLOSE, "/x", "K"); char name[70]; snprintf(name, sizeof name, "nowhere.invalid"); server1_set(name, 80, "/x", "K"); r = slot(); T(got("old", r).size() && srv1.strikes == 1, "a name that does not exist: old one in the same slot");
  server1_set("", 0, "", ""); set(FLAKY); r = slot(); T(got("flaky", r).size() && srv1.state == SRV1_KEPT, "closes twice, then stores: kept"); T(got("flaky", r).find("/old/path") != std::string::npos && got("flaky", r).find("OLDKEY") != std::string::npos, "path and key left out: as in the firmware");
  server1_set("", 0, "", ""); set(BLANK, "/b", "B"); T(no_record_slot() && srv1.state == SRV1_TRIAL && !srv1.strikes && !srv1.silent, "on trial, no new record: the backlog goes to the old one, no strike");
  set(GOOD, "/new", "NEWKEY"); slot(); T(srv1.state == SRV1_KEPT && !no_record_slot(), "kept, no new record: the backlog goes to the new one");
  server1_set("", 0, "", ""); set(JSON); r = slot(); T(got("json", r).size() && srv1.state == SRV1_KEPT, "Bihar's answer: kept");
  // from one kept address to another: back to the kept one, not the firmware's
  set(MISSING, "/z"); for (int i = 0; i < SRV1_STRIKES; i++) { r = slot(); if (got("json", r).empty()) T(false, "goes to the kept one"); } T(srv1.state == SRV1_RETURNED && atoi(srv1.now.port) == P + JSON, "back to the last proven one");
  set(GOOD); set(MISSING); r = slot(); T(got("json", r).size(), "two new ones in a row: the proven one is still the old one"); set(JSON); T(srv1.state == SRV1_KEPT, "the proven one set by name: no trial"); 
  T(server1_set("", 0, "", "") == 1 && server1_set("", 0, "", "") == 0, "OFF, OFF again"); r = slot(); T(got("old", r).size(), "OFF: the firmware's own");
  // the old server gone already, the new one wrong; then no data connection
  set(NOBODY); { snprintf(srv1.old.host, 64, "127.0.0.1"); snprintf(srv1.old.port, 8, "%d", P + 61); server1_save(); }
  for (int i = 1; i < SRV1_SILENT; i++) slot(); T(srv1.state == SRV1_TRIAL && srv1.strikes == 0, "neither answers: 15 slots on trial"); slot(); T(srv1.state == SRV1_RETURNED, "16th: given up");
  server1_set("", 0, "", ""); set(GOOD); net_up = false; for (int i = 0; i < 20; i++) slot(); T(srv1.state == SRV1_TRIAL && !srv1.strikes && !srv1.silent, "no data connection: not the new server's fault"); net_up = true; r = slot(); T(got("good", r).size(), "connection back: kept");
  // server 2 only: the trial waits. Flash write failed. New firmware with another server. Damaged flash.
  server1_set("", 0, "", ""); set(MISSING); server_mode = 1; strcpy(secondaryServer.serverName, "x"); slot(); T(srv1.state == SRV1_TRIAL && !srv1.strikes, "server 2 only: the trial waits"); server_mode = 0;
  server1_set("", 0, "", ""); nvs_fails = true; T(set(GOOD) == -1 && srv1.state == SRV1_BUILTIN, "flash write failed: nothing changed"); nvs_fails = false;
  set(GOOD); slot(); const std::string keep = nvs["v"]; P += 1; boot(); T(!srv1.now.host[0], "firmware with another server: its own is used"); P -= 1; nvs["v"] = keep; boot(); T(srv1.state == SRV1_KEPT, "same firmware server: still set");
  nvs["v"] = keep.substr(0, 50); boot(); T(!srv1.now.host[0], "cut in flash: the firmware's own"); std::string x = keep; for (size_t i = 8; i < x.size(); i++) x[i] = 'A'; nvs["v"] = x; boot(); T(!srv1.now.host[0], "damaged in flash: the firmware's own");
  puts(bad ? "server1: FAILED" : "server1: all OK"); return bad != 0;
}
