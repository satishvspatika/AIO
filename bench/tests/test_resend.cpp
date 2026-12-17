// v7.06: RESEND (sms_remote.ino resend_range), the real code cut out of the source, with the flash as a map.
//   sed -n '/^static int resend_range/,/^}/p' ../../sms_remote.ino > $T/resend.inc
//   c++ -std=c++17 -Wall -I$T -I../.. test_resend.cpp -x c ../../sms_cmd.c -o $T/t && $T/t
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include "sms_cmd.h"
static std::map<std::string, std::string> fs;
struct File {
  std::string s; size_t p = 0; bool ok = false;
  explicit operator bool() const { return ok; }
  size_t size() { return s.size(); }
  int available() { return (int)(s.size() - p); }
  int readBytesUntil(char c, char *b, size_t n) {
    size_t k = 0;
    while (p < s.size() && k < n) { char x = s[p++]; if (x == c) break; b[k++] = x; }
    return (int)k;
  }
  void close() {}
};
#define FILE_READ 0
struct { File open(const char *n, int) { File f; auto i = fs.find(n); if (i != fs.end()) { f.s = i->second; f.ok = true; } return f; } } SPIFFS;
#define pdMS_TO_TICKS(x) x
#define pdTRUE 1
static int lock_ok = 1, held = 0, fsMutex;
static int xSemaphoreTake(int, int) { if (!lock_ok) return 0; held++; return 1; }
static void xSemaphoreGive(int) { held--; }
static void esp_task_wdt_reset() {}
static void vTaskDelay(int) {}
#define BACKLOG_MAX_RECORDS 2880
static int record_length = 46, fail_from = 9999, appended = 0;
static char station_name[16] = "001981";
static void next_date(int *d, int *m, int *y) {
  static const int n[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (++*d > n[*m]) { *d = 1; if (++*m > 12) { *m = 1; ++*y; } }
}
static void trim_whitespace(char *s) { size_t n = strlen(s); while (n && (unsigned char)s[n - 1] <= ' ') s[--n] = 0; }
static bool backlog_append_locked(const char *l) { if (++appended > fail_from) return false; fs["/unsent.txt"] += l; return true; }
#include "resend.inc"
static int bad = 0;
#define T(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); bad++; } } while (0)
static std::string rec(int n, const char *t, const char *rest) { char b[96]; snprintf(b, sizeof b, "%02d,%s,%s\r\n", n, t, rest); return b; }
int main() {
  int s, f;
  std::string day;   // rain day of 17 Dec: 16 Dec 08:45 to 17 Dec 08:30
  for (int i = 0; i < 96; i++) {
    const int q = (8 * 60 + 45 + i * 15), mi = q % 1440;
    char t[24]; snprintf(t, sizeof t, "2026-12-%02d,%02d:%02d", q >= 1440 ? 17 : 16, mi / 60, mi % 60);
    day += rec(i, t, i < 10 ? "000.00,000.00,-106,04.08" : i == 20 ? "000.00,000.00,-103,04.08" : "000.50,002.00,-085,04.09");
  }
  fs["/001981_20261217.txt"] = day;
  T(resend_range(202612162245ULL, 202612162245ULL, &s, &f) == 1 && s == 0 && f == 0);
  T(fs["/unsent.txt"] == "56,2026-12-16,22:45,000.50,002.00,-085,04.09\r\n");             // character for character
  fs.erase("/unsent.txt");
  T(resend_range(202612162230ULL, 202612170015ULL, &s, &f) == 8);                              // over midnight
  fs.erase("/unsent.txt");
  T(resend_range(202612160845ULL, 202612170830ULL, &s, &f) == 86 && s == 10);                  // fillers left out
  fs.erase("/unsent.txt");
  fs["/001981_20261218.txt"] = rec(0, "2026-12-17,08:45", "000.00,000.00,-060,04.1") + rec(1, "2026-12-17,09:00", "000.00,000.00,-060,04.1");
  T(resend_range(202612170815ULL, 202612170900ULL, &s, &f) == 4);                              // over 08:45: two files
  T(resend_range(202612180900ULL, 202612180900ULL, &s, &f) == 0);                              // nothing there
  fs["/001981_20261218.txt"] += "02,2026-1";                                                  // cut record: left alone
  T(resend_range(202612170815ULL, 202612171500ULL, &s, &f) == 4);
  appended = 0; fail_from = 2;
  T(resend_range(202612170815ULL, 202612170900ULL, &s, &f) == 2 && f == 2);                    // flash full
  fail_from = 9999;
  fs["/unsent.txt"] = std::string(2800 * 46, 'x');
  T(resend_range(202612170815ULL, 202612170900ULL, &s, &f) == -2);                             // would push the oldest out
  lock_ok = 0;
  T(resend_range(202612170815ULL, 202612170900ULL, &s, &f) == -1);
  T(held == 0);
  printf(bad ? "FAILED: %d\n" : "resend: all OK\n", bad);
  return bad != 0;
}
