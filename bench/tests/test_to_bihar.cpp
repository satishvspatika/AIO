// v7.06: a unit changed to Bihar (AIO9_5.0.ino unit_doc_name, changed_to_bihar), the real code cut out of the
// source. From bench/tests, with T any scratch folder:
//   sed -n '/^static void unit_doc_name/,/^}/p;/^static bool changed_to_bihar/,/^}/p;/^static const char .unit_network/,/^}/p;/^static bool changed_network/,/^}/p' ../../AIO9_5.0.ino > $T/bih.inc
//   c++ -std=c++17 -Wall -I$T test_to_bihar.cpp -o $T/t && $T/t
#include <cstdio>
#include <cstring>
#include "bih.inc"
int main() {
  const struct { const char *now, *last; bool want; } t[] = {
    {"TRGE-BIH-7.06-M", "TRG9-DMC-7.04-M", true},   {"TRGE-BIH-7.06-M", "TRGE-GEN-7.04-M", true},
    {"TRGE-BIH-7.06-M", "TRG8-DMC-4.0.2", true},    {"TRGE-BIH-7.06-N", "TWSRF9-DMC-6.50-N", true},
    {"TRGE-BIH-7.06-M", "TRG9-BIH-7.04-M", false},  {"TRGE-BIH-7.06-M", "TRG9-BIH-6.20", false},
    {"TRGE-BIH-7.06-M", "TRGE-BIH-7.06-N", false},  {"TRGE-BIH-7.06-M", "", false},
    {"TRGE-BIH-7.06-M", "garbage", false},          {"TRGE-DMC-7.06-M", "TRG9-BIH-7.04-M", false},
    {"TRGE-DMC-7.06-M", "TRG9-GEN-7.04-M", false}};
  int bad = 0;
  for (const auto &x : t) {
    char n[32], l[32];
    unit_doc_name(x.now, n, sizeof(n));
    unit_doc_name(x.last, l, sizeof(l));
    if (changed_to_bihar(n, l) != x.want) { printf("FAIL: %s after %s\n", x.now, x.last); bad++; }
  }
  const struct { const char *now, *last; bool want; } w[] = { // any change of network: the office's settings are cleared
    {"TRG9-BIH-7.06-M", "TRG9-DMC-7.04-M", true},  {"TRG9-DMC-7.06-M", "TRG9-BIH-7.04-M", true},
    {"TWS9-DMC-7.06-M", "TRG9-GEN-7.04-M", true},  {"TRG9-DMC-7.06-M", "TRG8-DMC-4.0.2", false},
    {"TRG9-DMC-7.06-M", "", false},                {"TRG9-DMC-7.06-M", "garbage", false}};
  for (const auto &x : w) {
    if (changed_network(x.now, x.last) != x.want) { printf("FAIL: network of %s after %s\n", x.now, x.last); bad++; }
  }
  puts(bad ? "FAILED" : "to_bihar: all OK");
  return bad != 0;
}
