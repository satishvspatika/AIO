// v7.06: the result of AT+CIPOPEN (gprs_http.ino cipopen_ok), the real code cut out of the source.
// From bench/tests, with T any scratch folder:
//   sed -n '/^static bool cipopen_ok/,/^}/p' ../../gprs_http.ino > $T/cip.inc
//   c++ -std=c++17 -Wall -I$T test_cipopen.cpp -o $T/t && $T/t
#include <cstdio>
#include <cstring>
#include "cip.inc"
int main() {
  const struct { const char *s; bool ok; } t[] = {
    {"+CIPOPEN: 0,0\r\n", true}, {"+CIPOPEN: 0,0", true}, {"+CIPOPEN: 0,1\r\n", false},
    {"+CIPOPEN: 0,4\r\n", false}, {"+CIPOPEN: 0,10\r\n", false}, {"+CIPOPEN: 0,", false}};
  int bad = 0;
  for (const auto &x : t)
    if (cipopen_ok(x.s) != x.ok) { printf("FAIL: %s\n", x.s); bad++; }
  puts(bad ? "FAILED" : "cipopen: all OK");
  return bad != 0;
}
