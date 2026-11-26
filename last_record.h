// v7.02: picks the last whole record from the tail of a day file (pure C: also built by the bench test
// bench/tests/test_last_record.c).
//
// A power cut or brownout part way through a record's write can leave a line with no line end; the next
// record is then appended to it, giving one line with too many fields. Before 7.02 the scheduler took
// whatever followed the last line end (or that merged line) as the last record: a wrong sample number
// (gap filling a block of slots again) and the cumulative rain read from the wrong field (a jump, or a
// fall to 0 that the rescue does not catch after a restart).
//
// Now a record counts only if it ends with a line end, starts with its two-digit sample number and has
// the record's number of commas. In a merged line the record at its end is recovered (it starts with
// the two digits before the last ",YYYY-"); otherwise the record before it is used.
#ifndef LAST_RECORD_H
#define LAST_RECORD_H

#include <string.h>

// Commas in one day-file record (scheduler.ino append_text formats)
#if SYSTEM == 0
#define RECORD_COMMAS 6   // NN,date,time,inst_rf,cum_rf,sig,bat
#elif SYSTEM == 1
#define RECORD_COMMAS 8   // NN,date,time,temp,hum,ws,wd,sig,bat
#elif SYSTEM == 2
#define RECORD_COMMAS 9   // NN,date,time,cum_rf,temp,hum,ws,wd,sig,bat
#else
#define RECORD_COMMAS 10  // NN,date,time,cum_rf,temp,hum,ws,wd,pressure,sig,bat
#endif

static inline int lr_is_digit(char c) { return c >= '0' && c <= '9'; }

// [s, e): "NN,YYYY-MM-DD,..." with exactly `commas` commas
static inline int lr_record_ok(const char *s, const char *e, int commas) {
  if (e - s < 16) return 0;
  if (!lr_is_digit(s[0]) || !lr_is_digit(s[1]) || s[2] != ',') return 0;
  for (int i = 3; i < 7; i++) if (!lr_is_digit(s[i])) return 0;
  if (s[7] != '-') return 0;
  int n = 0;
  for (const char *c = s; c < e; c++) {
    if (*c == ',') n++;
    else if ((unsigned char)*c < 0x20 && *c != '\r') return 0;   // control bytes: not a record
    else if ((unsigned char)*c >= 0x7F) return 0;
  }
  return n == commas;
}

// A merged line "<cut record><whole record>": the whole record starts 2 digits before the last ",YYYY-"
static inline const char *lr_tail_record(const char *s, const char *e, int commas) {
  for (const char *c = e - 6; c >= s + 2; c--) {
    if (c[0] == ',' && lr_is_digit(c[1]) && lr_is_digit(c[2]) && lr_is_digit(c[3]) && lr_is_digit(c[4]) &&
        c[5] == '-') {
      const char *r = c - 2;
      if (lr_record_ok(r, e, commas)) return r;
      return NULL;   // only the last date can start the record at the end of the line
    }
  }
  return NULL;
}

// buf: the file's tail, '\0'-terminated. from_start: the read began at the start of the file (so the
// first line is whole). On return buf holds the chosen record (with its "\r" if any, without "\n").
// Returns 1 when a whole record was found, 0 when not (buf then holds what older firmware used: the
// text after the last line end, or the last line).
static inline int pick_last_record(char *buf, int from_start, int commas) {
  const char *best = NULL, *best_end = NULL;
  char *line = buf;
  int first = 1;
  for (;;) {
    char *nl = strchr(line, '\n');
    if (!nl) break;                         // text with no line end: a cut record, never used
    if (!first || from_start) {             // the first piece of a tail read may start mid-record
      if (lr_record_ok(line, nl, commas)) {
        best = line; best_end = nl;
      } else {
        const char *t = lr_tail_record(line, nl, commas);
        if (t) { best = t; best_end = nl; }
      }
    }
    first = 0;
    line = nl + 1;
  }
  if (best) {
    const size_t n = (size_t)(best_end - best);
    memmove(buf, best, n);
    buf[n] = '\0';
    return 1;
  }
  // Older behaviour (v5.85 P11): the last line, or the text after the last line end
  char *last_nl = strrchr(buf, '\n');
  if (last_nl) {
    if (last_nl[1] == '\0') {
      *last_nl = '\0';
      char *pen_nl = strrchr(buf, '\n');
      if (pen_nl) memmove(buf, pen_nl + 1, strlen(pen_nl + 1) + 1);
    } else {
      memmove(buf, last_nl + 1, strlen(last_nl + 1) + 1);
    }
  }
  return 0;
}

#endif
