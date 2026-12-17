// cc -Wall -I../.. test_sd_search.c -o /tmp/t && /tmp/t
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
#include "sd_search.h"
int main(void) {
  uint8_t m = 0, s = 0;
  for (int i = 0; i < 3; i++) { assert(sd_search_kind(true, m, &s) == SD_FULL); sd_search_result(false, &m, &s); }
  int n = 0, looks = 0;                       // a day with no card: 24 short looks, no full search
  for (int i = 0; i < 96; i++) { int k = sd_search_kind(true, m, &s); assert(k != SD_FULL); if (k) { looks++; sd_search_result(false, &m, &s); } else n++; }
  assert(looks == 24 && n == 72);
  assert(sd_search_kind(false, m, &s) == SD_SHORT);          // key wake: looks
  sd_search_result(true, &m, &s);                            // found: full search again if it fails later
  assert(m == 0 && sd_search_kind(true, m, &s) == SD_FULL);
  sd_search_result(false, &m, &s); assert(sd_search_kind(true, m, &s) == SD_FULL);   // one failure does not drop it
  puts("sd_search: all OK");
}
