// v7.06: rests between failed starts (pure C: also built by bench/tests/test_fault_guard.c).
#ifndef FAULT_GUARD_H
#define FAULT_GUARD_H
#include <stdint.h>

// Restarts in a row without one normal sleep between them, whatever caused them (crash, watchdog, a
// restart the firmware asked for). Before 7.06 only stack overflows were counted: any other fault that came back
// at every start restarted the unit without a pause until its battery was flat.
// Kept in RTC_NOINIT memory (a reset does not reload it); a power-on starts it at 0.
#define FG_MAGIC 0x46473032UL // "FG02"
#define FG_REST_AT 4          // this many: sleep 15 min before trying again
#define FG_REST_AT_EARLY 8    // still failing before that point of setup() is reached: rest at its very start
// slept: this start is a wake from sleep. asked: the next restart is wanted (keypad, SMS), not a fault.
typedef struct { uint32_t magic, n, slept, asked; } fault_guard_t;

// Once per start. slept: woken from deep sleep (not a restart).
static inline uint32_t fg_boot(fault_guard_t *g, int poweron, int slept) {
  if (poweron || g->magic != FG_MAGIC || g->n > 1000) {
    g->magic = FG_MAGIC;
    g->n = 0;
  } else if (!slept) {
    g->n++;
  }
  g->slept = slept ? 1 : 0;
  g->asked = 0;
  return g->n;
}
// A rest is due at this point of setup(). The count then stands one below, so the next failed start
// rests again at once: one try every 15 min until a start works. Never on a wake from sleep: that is the
// try itself (a rest at the early point left the count at 7, so the wake after it rested at the late one).
static inline int fg_rest_due(fault_guard_t *g, int early) {
  const uint32_t at = early ? FG_REST_AT_EARLY : FG_REST_AT;
  if (g->slept || g->n < at) return 0;
  g->n = at - 1;
  return 1;
}
// The unit got as far as a normal sleep, or is restarting into another firmware image
static inline void fg_clear(fault_guard_t *g) {
  g->magic = FG_MAGIC;
  g->n = 0;
  g->asked = 0;
}
// A restart somebody asked for is about to happen. fg_asked: was the last one (read before fg_boot)?
static inline void fg_ask(fault_guard_t *g) {
  fg_clear(g);
  g->asked = 1;
}
static inline int fg_asked(const fault_guard_t *g) { return g->magic == FG_MAGIC && g->asked == 1; }

// The clock chip does not answer, or has no valid time and the network gave none. How long to sleep before
// trying again; rests: how many of these sleeps in a row so far. no_answer: a chip that does not answer gets
// two quick restarts first (a short sleep also takes the power off the display, which shares its wires).
static inline uint32_t clock_rest_seconds(uint32_t rests, int no_answer) {
  if (no_answer && rests < 2) return 5;
  return rests < 6 ? 900 : 3600;
}
#endif
