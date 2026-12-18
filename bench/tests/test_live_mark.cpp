// v7.06 bench test: the live mark and the backlog writer (global_functions.ino) and the web page rule
// (gprs_http.ino), the real code cut out of the sources. A slot is cut off at every step (restart or power
// cut): the record must reach the server or the backlog, and never be lost. From bench/tests, T any scratch folder:
//   sed -n '/^bool backlog_append_locked/,/---- end of v7.06 live mark/p' ../../global_functions.ino > $T/lm.inc
//   sed -n '/^static bool body_is_foreign_page/,/^}/p' ../../gprs_http.ino > $T/page.inc
//   c++ -std=c++17 -Wall -DSYSTEM=0 -I$T -I../.. test_live_mark.cpp -o $T/t && $T/t
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include "last_record.h"
static int fails;
#define CHECK(c) do { if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define debugln(x) ((void)0)
#define debugf(...) ((void)0)
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define BACKLOG_MAX_RECORDS 2976
typedef int SemaphoreHandle_t;
static int fsMutex = 1, held, lock_busy;   // v7.07: liveMarkMutex (any other handle) is always free here
static int xSemaphoreTake(int h, int) { if (h != fsMutex) return 1; if (lock_busy) return 0; CHECK(!held); held = 1; return 1; }
static void xSemaphoreGive(int h) { if (h != fsMutex) return; CHECK(held); held = 0; }
static std::map<std::string, std::string> fs;
static int write_fails;
enum { FILE_READ, FILE_APPEND };
struct File {
  std::string p; size_t pos = 0; bool ok = false;
  explicit operator bool() const { return ok; }
  size_t size() { return fs[p].size(); }
  void seek(size_t o) { pos = o; }
  int readBytes(char *b, size_t n) { std::string &s = fs[p]; size_t k = std::min(n, s.size() - pos); memcpy(b, s.data() + pos, k); pos += k; return (int)k; }
  size_t print(const char *s) { if (write_fails) return 0; fs[p] += s; return strlen(s); }
  void close() {}
};
struct {
  bool exists(const char *p) { return fs.count(p) > 0; }
  bool remove(const char *p) { return fs.erase(p) > 0; }
  File open(const char *p, int m) { File f; f.p = p; f.ok = m == FILE_APPEND || fs.count(p); if (m == FILE_APPEND) fs[p]; return f; }
} SPIFFS;
static std::map<std::string, uint64_t> nvs;
struct Preferences {
  bool begin(const char *, bool ro) { return !ro || nvs.count("m"); }
  void end() {}
  uint64_t getULong64(const char *k, uint64_t d) { return nvs.count(k) ? nvs[k] : d; }
  void putULong64(const char *k, uint64_t v) { nvs[k] = v; }
};
static void pruneFile(const char *, size_t, bool) {}
static void trim_whitespace(char *s) { size_t n = strlen(s); while (n && strchr(" \r\n\t", s[n - 1])) s[--n] = 0; }
static const int record_length = 47;
static char station_name[8] = "1922";
static int last_unsent_sampleNo = -1;
static long unsent_pointer_count = 0, diag_backlog_total = 0;
bool backlog_append_locked(const char *line);
#include "lm.inc"
#include "page.inc"

static std::string rec(int slot) { char b[80]; snprintf(b, sizeof b, "%02d,2026-12-16,10:%02d,000.50,012.50,-071,03.90\r\n", slot, slot % 60); return b; }
static int count(const std::string &h, const std::string &n) { int c = 0; for (size_t i = 0; (i = h.find(n, i)) != std::string::npos; i += n.size()) c++; return c; }
static const uint32_t DAY = 20261217;
static const char *DF = "/1922_20261217.txt";

int main() {
  liveMarkMutex = 2;
  // cut off at each step; the next start is in the same slot or the next one
  for (int step = 0; step <= 5; step++) for (int same = 0; same < 2; same++) {
    fs.clear(); nvs.clear(); fs[DF] = rec(5) + rec(6);
    last_unsent_sampleNo = -1;
    int server = 0;
    live_mark_recover(DAY, 7);
    if (step >= 1) live_mark_set(DAY, 7);
    if (step == 2) fs[DF] += rec(7).substr(0, 20);          // power cut in the middle of the write
    if (step >= 3) fs[DF] += rec(7);
    if (step >= 4) server++;                                // the send got through
    if (step >= 5) live_mark_clear(7);
    last_unsent_sampleNo = -1;                              // restart
    live_mark_recover(DAY, same ? 7 : 8);
    const int queued = count(fs["/unsent.txt"], rec(7));
    if (step < 3) CHECK(queued == 0);                       // not written: the slot itself is filled again
    else if (step == 5) CHECK(queued == 0 && server == 1);  // delivered: nothing twice
    else CHECK(queued == 1);                                // written, not known delivered: queued, same characters
    CHECK(last_unsent_sampleNo == ((queued && same) ? 7 : -1));
    live_mark_recover(DAY, 9);                              // once only
    CHECK(count(fs["/unsent.txt"], rec(7)) == queued && !held);
  }
  // another slot's mark stays; a day change; a wiped day file
  nvs.clear(); fs.clear(); fs[DF] = rec(94) + rec(95);
  live_mark_set(DAY, 95); live_mark_clear(94);
  live_mark_recover(20261218, 0);
  CHECK(count(fs["/unsent.txt"], rec(95)) == 1 && last_unsent_sampleNo == -1);
  fs.clear(); live_mark_set(DAY, 3); live_mark_recover(DAY, 4); CHECK(!fs.count("/unsent.txt") && live_mark_read() == 0);
  // lock busy or write failed: the mark is kept
  fs[DF] = rec(3); live_mark_set(DAY, 3);
  lock_busy = 1; live_mark_recover(DAY, 4); lock_busy = 0; CHECK(live_mark_read() != 0);
  write_fails = 1; live_mark_recover(DAY, 4); write_fails = 0; CHECK(live_mark_read() != 0);
  live_mark_recover(DAY, 4); CHECK(count(fs["/unsent.txt"], rec(3)) == 1 && live_mark_read() == 0);

  // an old pointer without its backlog: gone with the first new record; kept while the backlog is there
  fs.clear(); fs["/unsent_pointer.txt"] = "4700"; fs["/unsent_ptr.tmp"] = "4700"; unsent_pointer_count = 4700;
  CHECK(backlog_append_locked(rec(1).c_str()) && !fs.count("/unsent_pointer.txt") && !fs.count("/unsent_ptr.tmp") && unsent_pointer_count == 0);
  fs["/unsent_pointer.txt"] = "47";
  CHECK(backlog_append_locked(rec(2).c_str()) && fs["/unsent_pointer.txt"] == "47");

  const char *const K = "rtdas.ksndmc.net";
  CHECK(!body_is_foreign_page("Success", K) && !body_is_foreign_page("", K) && !body_is_foreign_page("{\"status\":\"OK\"}", K));
  CHECK(!body_is_foreign_page("<html><body>Success</body></html>", K) && !body_is_foreign_page("<string>Success</string>", K));
  CHECK(body_is_foreign_page("<!DOCTYPE html><html><body>Please recharge</body></html>", K) && body_is_foreign_page("<html>x", K));
  CHECK(body_is_foreign_page("<html>Unsuccessful", K));
  CHECK(!body_is_foreign_page("<html>ok", "rtdasbmsk.spatika.net")); // its answers are not known: as before
  printf(fails ? "%d FAILED\n" : "ALL PASS\n", fails);
  return fails != 0;
}
