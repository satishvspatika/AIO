// v7.06 (user, 16 Dec 2026: battery): how hard to look for the SD card at a start. With no card fitted the full
// search took 15 s at every 15-min wake. Plain C so it can be tested on a PC (bench/tests/test_sd_search.c).
#ifndef SD_SEARCH_H
#define SD_SEARCH_H
#include <stdint.h>

#define SD_MISSES_MAX 3    // searches in a row that found nothing before the card counts as not fitted
#define SD_LOOK_EVERY 4    // then a short look at every 4th timer wake (once an hour): a card put in later is found

enum { SD_SKIP = 0, SD_SHORT = 1, SD_FULL = 2 };

// misses, skipped: kept in RTC memory, 0 after a power-on or a restart
static inline int sd_search_kind(bool timer_wake, uint8_t misses, uint8_t *skipped) {
  if (misses < SD_MISSES_MAX) return SD_FULL;
  if (!timer_wake) return SD_SHORT;                  // a key: somebody is there, perhaps with a card
  if (++*skipped < SD_LOOK_EVERY) return SD_SKIP;
  *skipped = 0;
  return SD_SHORT;
}

static inline void sd_search_result(bool found, uint8_t *misses, uint8_t *skipped) {
  if (found) *misses = *skipped = 0;
  else if (*misses < SD_MISSES_MAX) (*misses)++;
}
#endif
