// v7.06 (user, 17 Dec 2026): the main server's address changed from the office (SET_SERVER_1), so that a server
// that moves needs no new firmware. A new address is on trial until it has stored a record: each slot's record goes
// there first and, if it is not taken, to the old server in the same slot, so a wrong address loses nothing.
//   the old server took the record and the new one did not, SRV1_STRIKES slots: back to the old one
//   neither took it (the old server may be gone already), SRV1_SILENT slots: back to the old one too
// Plain C++ without Arduino: host test bench/tests/test_server1.cpp
#ifndef SERVER1_H
#define SERVER1_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define SRV1_STRIKES 4    // an hour
#define SRV1_SILENT 16    // four hours
enum { SRV1_BUILTIN = 0, SRV1_TRIAL, SRV1_KEPT, SRV1_RETURNED }; // RETURNED: gave the new address up

typedef struct {
  char host[64], path[64], port[8], key[15];
} srv1_addr_t;

typedef struct {       // saved in NVS in one piece
  uint32_t built_in;   // the firmware's own server when this was set: another one (new firmware, other unit type) voids it
  uint8_t state, strikes, silent;
  srv1_addr_t now, old; // host empty: the firmware's own
} srv1_t;

static inline uint32_t srv1_hash(const srv1_addr_t *a) {
  uint32_t h = 2166136261UL;
  const char *part[4] = {a->host, a->path, a->port, a->key};
  for (int i = 0; i < 4; i++) {
    for (const char *p = part[i];; p++) { // the ending 0 too: "ab","c" is not "a","bc"
      h = (h ^ (uint8_t)*p) * 16777619UL;
      if (!*p) break;
    }
  }
  return h;
}

static inline bool srv1_same(const srv1_addr_t *a, const srv1_addr_t *b) {
  return !strcmp(a->host, b->host) && !strcmp(a->path, b->path) && !strcmp(a->port, b->port) && !strcmp(a->key, b->key);
}

static inline bool srv1_ended(const srv1_addr_t *a) { // every text ends inside its field
  return memchr(a->host, 0, sizeof(a->host)) && memchr(a->path, 0, sizeof(a->path)) && memchr(a->port, 0, sizeof(a->port)) &&
         memchr(a->key, 0, sizeof(a->key));
}

// As read from flash: anything that does not fit this firmware is dropped
static inline void srv1_check(srv1_t *s, size_t got, const srv1_addr_t *built_in) {
  if (got != sizeof(*s) || s->built_in != srv1_hash(built_in) || s->state > SRV1_RETURNED || !srv1_ended(&s->now) ||
      !srv1_ended(&s->old) || (s->state == SRV1_TRIAL && !s->now.host[0])) {
    memset(s, 0, sizeof(*s));
  }
}

// The server of this slot's first try, and the one to go back to
static inline const srv1_addr_t *srv1_now(const srv1_t *s, const srv1_addr_t *built_in) { return s->now.host[0] ? &s->now : built_in; }
static inline const srv1_addr_t *srv1_old(const srv1_t *s, const srv1_addr_t *built_in) { return s->old.host[0] ? &s->old : built_in; }

// A new address (path or key empty: as in the firmware). False: in use already.
static inline bool srv1_set(srv1_t *s, const srv1_addr_t *a, const srv1_addr_t *built_in) {
  srv1_addr_t n = *a;
  if (!n.path[0]) snprintf(n.path, sizeof(n.path), "%s", built_in->path);
  if (!n.key[0]) snprintf(n.key, sizeof(n.key), "%s", built_in->key);
  if (srv1_same(&n, srv1_now(s, built_in))) return false;
  if (s->state != SRV1_TRIAL) s->old = s->now; // a second new address during a trial: the proven one stays the old one
  if (srv1_same(&n, srv1_old(s, built_in))) {  // back to the proven one by name: nothing to try out
    s->now = s->old;
    s->state = s->now.host[0] ? SRV1_KEPT : SRV1_BUILTIN;
  } else {
    s->now = n;
    s->state = SRV1_TRIAL;
  }
  s->strikes = s->silent = 0;
  s->built_in = srv1_hash(built_in);
  return true;
}

// After a slot on trial. True: s changed, to be saved.
static inline bool srv1_slot_result(srv1_t *s, bool new_took_it, bool old_took_it) {
  if (s->state != SRV1_TRIAL) return false;
  if (new_took_it) {
    s->state = SRV1_KEPT;
    memset(&s->old, 0, sizeof(s->old));
    s->strikes = s->silent = 0;
  } else if (old_took_it ? ++s->strikes >= SRV1_STRIKES : ++s->silent >= SRV1_SILENT) {
    s->now = s->old;
    memset(&s->old, 0, sizeof(s->old));
    s->state = SRV1_RETURNED;
  }
  return true;
}

// The answer says that the record is stored. Asked of a server on trial: a wrong address that answers "200 OK" to
// anything must not take records. KSNDMC: "Success" in all 761 logged answers; Bihar: "Successfully inserted".
static inline bool srv1_says_stored(const char *body) {
  return strstr(body, "uccess") || strstr(body, "SUCCESS") || strstr(body, "stored") || strstr(body, "\"status\":\"OK\"") ||
         strstr(body, "\"status\":200");
}
#endif
