// v7.06: a wrong office address (office_srv.h). From bench/tests: c++ -std=c++17 -Wall -I../.. test_office_srv.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include "office_srv.h"
static int bad = 0;
#define CHECK(c, t) do { if (!(c)) { printf("FAIL: %s\n", t); bad++; } } while (0)
struct R { int drop_at = 0, mark_at = 0, builtin = 0, custom = 0; osrv_t o{0, 0}; bool worked; };
// n tries; custom(i), office(i): does each answer at try i
template <class A, class B> static R sim(int n, bool worked, A custom, B office) {
  R r; r.worked = worked;
  for (int i = 1; i <= n; i++) {
    const bool b = osrv_builtin_turn(&r.o, r.worked);
    (b ? r.builtin : r.custom)++;
    const int d = osrv_note(&r.o, r.worked, b, b ? office(i) : custom(i));
    if (d == OSRV_MARK_WORKED) { r.worked = true; if (!r.mark_at) r.mark_at = i; }
    if (d == OSRV_DROP) { r.drop_at = i; break; }
  }
  return r;
}
int main() {
  auto yes = [](int) { return true; }; auto no = [](int) { return false; };
  R r = sim(50, false, no, yes);   CHECK(r.drop_at == 5 && r.custom == 4, "wrong address: dropped at the 5th try");
  r = sim(50, false, yes, yes);    CHECK(r.mark_at == 1 && r.builtin == 0, "good address: kept, built-in never asked");
  r = sim(500, true, no, no);      CHECK(!r.drop_at && r.custom > 200 && r.builtin > 200, "both silent: in turn, nothing dropped");
  r = sim(500, true, no, yes);     CHECK(!r.drop_at && r.builtin > 400 && r.custom > 12 + 50, "worked before: kept, tried again now and then");
  r = sim(100, true, [](int i) { return i > 40; }, yes);
  CHECK(!r.drop_at && r.o.misses == 0, "worked before, back after a while: used again");
  r = sim(100, false, [](int i) { return i > 20; }, [](int i) { return i > 60; });
  CHECK(!r.drop_at && r.mark_at > 0 && r.mark_at < 25, "no network at first, then good: kept");
  r = sim(200000, true, no, no);   CHECK(r.o.misses >= OSRV_WORKED, "a very long silence: the count stays in range");
  osrv_t o = {4, 0};               CHECK(!osrv_builtin_turn(&o, true) && osrv_builtin_turn(&o, false), "limits");
  puts(bad ? "FAILED" : "office_srv: all OK");
  return bad != 0;
}
