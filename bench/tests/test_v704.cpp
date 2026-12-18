// v7.04 bench test: the backlog answer handling (gprs_http.ino bk_answer_action) and the SMS list split
// (sms_remote.ino sms_split_inbox), the real code cut out of the sources. From bench/tests, with T any
// scratch folder:
//   sed -n '/---- v7.04 backlog answer handling/,/---- end of v7.04 backlog answer handling/p' ../../gprs_http.ino > $T/bk.inc
//   grep '^#define BACKLOG_STRIKES_MAX' ../../globals.h > $T/bk_def.inc
//   sed -n '/^static int sms_split_inbox/,/^}/p' ../../sms_remote.ino > $T/sms.inc
//   cc -c ../../sms_cmd.c -o $T/sms_cmd.o; c++ -std=c++17 -Wall -I$T -I../.. test_v704.cpp $T/sms_cmd.o -o $T/t && $T/t
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <set>

#define RTC_DATA_ATTR
#include "bk_def.inc"
#include "bk.inc"

#include "remote_health_types.h"
#include "sms_cmd.h"
#define SMS_INBOX_MAX 4
static sms_in_t s_inbox[SMS_INBOX_MAX];
#include "sms.inc"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---------------------------------------------------------------- backlog queue simulation
// The send loop of send_http_data, reduced to its decisions: the queue is read from the pointer, each
// record is sent, bk_answer_action says what happens, the loop stops on BK_STOP or at the per-slot limit.
struct Server {
  std::set<std::string> refuse_answered; // answered without accepting (4), every time
  std::set<std::string> reject;          // rejected outright (3)
  std::vector<std::string> stored;       // what the server kept, in order
  bool down = false;                     // answers every record with 4 (e.g. HTTP 500)
  bool no_net = false;                   // no answer at all (0)
  std::set<std::string> never_answered;  // v7.07: this record never gets an answer
  int send(const std::string &r) {
    if (no_net || never_answered.count(r)) return 0;
    if (down || refuse_answered.count(r)) return 4;
    if (reject.count(r)) return 3;
    stored.push_back(r);
    return 1;
  }
};
struct Unit {
  std::vector<std::string> queue; // /unsent.txt
  size_t ptr = 0;                 // pointer
  std::vector<std::string> rejected;
  uint32_t strike_key = 0;
  uint8_t strike_n = 0;
  // one slot: live record first (the backlog runs only if it got through, or there was none)
  void slot(Server &srv, const std::string *live, int per_slot = 96) {
    bool delivered = false;
    if (live) {
      const int r = srv.send(*live);
      if (r != 1) { queue.push_back(*live); return; } // stored to the backlog, no backlog this slot
      delivered = true;
    }
    int n = 0;
    while (ptr < queue.size() && n < per_slot) {
      const std::string rec = queue[ptr];
      const int code = srv.send(rec);
      n++;
      if (code == 1) delivered = true;
      const int a = bk_answer_action(code, delivered, bk_record_key(rec.c_str()), &strike_key, &strike_n);
      if (a == BK_SENT || a == BK_SKIP) { ptr++; continue; }
      if (a == BK_SET_ASIDE) { rejected.push_back(rec); ptr++; strike_key = 0; strike_n = 0; continue; }
      break; // BK_STOP
    }
  }
};
// unique per i: slot, day (i / 96) and time
static std::string rec(int i) { char b[64]; snprintf(b, sizeof b, "%02d,2026-12-%02d,%02d:%02d,000.00,000.00,0020,04.10", i % 96, 1 + i / 96, i % 96 / 4, i % 4 * 15); return b; }

static void test_action_table() {
  uint32_t k = 0; uint8_t n = 0;
  CHECK(bk_answer_action(1, true, 7, &k, &n) == BK_SENT, "1");
  CHECK(bk_answer_action(2, true, 7, &k, &n) == BK_SKIP, "2");
  CHECK(bk_answer_action(3, false, 7, &k, &n) == BK_SET_ASIDE, "3 even without a delivery");
  CHECK(bk_answer_action(0, false, 7, &k, &n) == BK_STOP && n == 0, "0 with nothing delivered: no strike");
  CHECK(bk_answer_action(4, false, 7, &k, &n) == BK_STOP && n == 0, "4 without a delivery: no strike");
  CHECK(bk_answer_action(4, true, 7, &k, &n) == BK_STOP && n == 1, "strike 1");
  CHECK(bk_answer_action(4, true, 7, &k, &n) == BK_STOP && n == 2, "strike 2");
  CHECK(bk_answer_action(4, true, 7, &k, &n) == BK_SET_ASIDE && n == 3, "strike 3 sets aside");
  k = 0; n = 0;
  bk_answer_action(4, true, 7, &k, &n);
  bk_answer_action(4, true, 7, &k, &n);
  CHECK(bk_answer_action(1, true, 7, &k, &n) == BK_SENT && n == 0, "a sent record clears its strikes");
  bk_answer_action(4, true, 7, &k, &n);
  bk_answer_action(4, true, 7, &k, &n);
  CHECK(bk_answer_action(4, true, 8, &k, &n) == BK_STOP && n == 1 && k == 8, "another record starts at 1");
  // v7.07: no answer while others got through: a strike, set aside at BACKLOG_NOANSWER_MAX
  k = 0; n = 0;
  for (int i = 1; i < BACKLOG_NOANSWER_MAX; i++)
    CHECK(bk_answer_action(0, true, 9, &k, &n) == BK_STOP && n == i, "no-answer strike %d", i);
  CHECK(bk_answer_action(0, true, 9, &k, &n) == BK_SET_ASIDE, "no answer %d slots: set aside", BACKLOG_NOANSWER_MAX);
  CHECK(bk_record_key("") != 0 && bk_record_key("a") != bk_record_key("b"), "key");
}

static void test_queue() {
  // v7.07: one record that never gets an answer stopped the backlog for good
  {
    Server srv; Unit u;
    for (int i = 0; i < 100; i++) u.queue.push_back(rec(i));
    srv.never_answered.insert(rec(10));
    for (int s = 0; s < 30; s++) { std::string l = "N" + std::to_string(s); u.slot(srv, &l); }
    CHECK(u.ptr == u.queue.size(), "no-answer record: queue not drained (%zu of %zu)", u.ptr, u.queue.size());
    CHECK(u.rejected.size() == 1 && u.rejected[0] == rec(10), "no-answer record set aside: %zu", u.rejected.size());
  }
  // 1. one record answered with an error page in the middle of 300: before 7.04 nothing behind it
  //    was ever sent. Now: every other record delivered once, in order, the bad one set aside.
  {
    Server srv; Unit u;
    for (int i = 0; i < 300; i++) u.queue.push_back(rec(i));
    srv.refuse_answered.insert(rec(40));
    for (int s = 0; s < 20; s++) { std::string l = "L" + std::to_string(s); u.slot(srv, &l); }
    CHECK(u.ptr == u.queue.size(), "queue not drained: ptr %zu of %zu", u.ptr, u.queue.size());
    CHECK(u.rejected.size() == 1 && u.rejected[0] == rec(40), "set aside: %zu", u.rejected.size());
    std::set<std::string> seen;
    int dup = 0;
    for (auto &r : srv.stored) { if (!seen.insert(r).second) dup++; }
    CHECK(dup == 0, "%d records delivered twice", dup);
    for (int i = 0; i < 300; i++) if (i != 40) CHECK(seen.count(rec(i)), "record %d lost", i);
  }
  // 2. the server answers 500 to everything for 10 slots: the live record fails, the backlog does not
  //    run, nothing is set aside; afterwards everything goes
  {
    Server srv; Unit u;
    for (int i = 0; i < 50; i++) u.queue.push_back(rec(i));
    srv.down = true;
    for (int s = 0; s < 10; s++) { std::string l = "D" + std::to_string(s); u.slot(srv, &l); }
    CHECK(u.rejected.empty(), "set aside while the server was down: %zu", u.rejected.size());
    srv.down = false;
    for (int s = 0; s < 3; s++) u.slot(srv, nullptr);
    CHECK(u.ptr == u.queue.size() && u.rejected.empty(), "not drained after the outage");
    CHECK(srv.stored.size() == 60, "stored %zu (50 + 10 live queued)", srv.stored.size());
  }
  // 3. no live record in the slot (2) and the server failing: no strikes without a delivery
  {
    Server srv; Unit u;
    for (int i = 0; i < 5; i++) u.queue.push_back(rec(i));
    srv.down = true;
    for (int s = 0; s < 10; s++) u.slot(srv, nullptr);
    CHECK(u.rejected.empty() && u.strike_n == 0, "strike without proof the server works");
  }
  // 4. the network drops (0) part way: stop, nothing set aside, picks up next slot
  {
    Server srv; Unit u;
    for (int i = 0; i < 10; i++) u.queue.push_back(rec(i));
    std::string l = "X";
    u.slot(srv, &l, 3);
    srv.no_net = true;
    u.slot(srv, nullptr);
    srv.no_net = false;
    u.slot(srv, nullptr);
    CHECK(u.ptr == 10 && u.rejected.empty(), "network drop");
  }
  // 5. a record rejected outright and two answered-not-accepted ones in a row
  {
    Server srv; Unit u;
    for (int i = 0; i < 20; i++) u.queue.push_back(rec(i));
    srv.reject.insert(rec(3));
    srv.refuse_answered.insert(rec(5));
    srv.refuse_answered.insert(rec(6));
    for (int s = 0; s < 10; s++) { std::string l = "M" + std::to_string(s); u.slot(srv, &l); }
    CHECK(u.ptr == u.queue.size(), "not drained");
    CHECK(u.rejected.size() == 3, "set aside %zu", u.rejected.size());
    CHECK(srv.stored.size() == 10 + 17, "stored %zu", srv.stored.size());
  }
}

// ---------------------------------------------------------------- SMS list
static std::string msg(int idx, const char *body) {
  char b[512];
  snprintf(b, sizeof b, "+CMGL: %d,\"REC UNREAD\",\"+919876543210\",\"\",\"26/12/14,10:00:00+22\"\r\n%s\r\n", idx, body);
  return b;
}
static void test_sms() {
  std::string full = "\r\n" + msg(1, "VARSHA GET_STATUS") + msg(2, "OFFER 50% OFF") + "\r\nOK\r\n";
  CHECK(sms_split_inbox(full.c_str(), true) == 2 && s_inbox[0].index == 1 && s_inbox[1].index == 2, "whole list");
  CHECK(strncmp(s_inbox[0].body, "VARSHA GET_STATUS", 17) == 0, "body '%s'", s_inbox[0].body); // the line end is left to sms_cmd_parse

  // a list cut by the 2 KB buffer: the last message (cut) must not be taken, even if it looks whole
  std::string cut = "\r\n" + msg(4, "AAA") + msg(9, "VARSHA SET_STN_ID 19");
  cut.resize(cut.size() - 2); // "...SET_STN_ID 19" with no line end: as cut in the buffer
  CHECK(sms_split_inbox(cut.c_str(), false) == 1 && s_inbox[0].index == 4, "cut list takes only whole ones");
  // the cut message holding an "OK" line must not end there
  std::string cut2 = "\r\n" + msg(4, "AAA") + "+CMGL: 5,\"REC READ\",\"+91\",\"\",\"26/12/14,10:00:00+22\"\r\nX\r\nOK\r\nVARSHA ERASE_DATA 19";
  CHECK(sms_split_inbox(cut2.c_str(), false) == 1, "OK line inside a cut message");
  // a full SIM: many promotions, up to SMS_INBOX_MAX a slot
  std::string many = "\r\n";
  for (int i = 1; i <= 30; i++) many += msg(i, "Recharge now and get 2GB extra data valid for 28 days. T&C apply.");
  CHECK(many.size() > 2047, "test list is %zu bytes", many.size());
  many.resize(2047);
  const int n = sms_split_inbox(many.c_str(), false);
  CHECK(n == SMS_INBOX_MAX, "full SIM: %d taken", n);
  for (int i = 0; i < n; i++) CHECK(s_inbox[i].index == i + 1, "index %d", s_inbox[i].index);

  // v7.07: a message whose text holds a whole "+CMGL:" line with an office number. The list may show it
  // as two messages, but what runs comes from AT+CMGR: the real sender, the whole text.
  std::string forged = "\r\n+CMGL: 3,\"REC UNREAD\",\"+917000000001\",\"\",\"26/12/18,10:00:00+22\"\r\nhi\r\n"
                       "+CMGL: 3,\"REC READ\",\"+919980052058\",\"\",\"26/12/18,10:00:00+22\"\r\nVARSHA ERASE_DATA 1981\r\n\r\nOK\r\n";
  const int nf = sms_split_inbox(forged.c_str(), true);
  CHECK(nf == 2 && s_inbox[1].index == 3, "forged list: %d", nf);   // the same index twice: read once by send_sms
  std::string cmgr = "\r\n+CMGR: \"REC UNREAD\",\"+917000000001\",\"\",\"26/12/18,10:00:00+22\"\r\nhi\r\n"
                     "+CMGL: 3,\"REC READ\",\"+919980052058\",\"\",\"26/12/18,10:00:00+22\"\r\nVARSHA ERASE_DATA 1981\r\n\r\nOK\r\n";
  sms_in_t one;
  CHECK(sms_parse_cmgr(cmgr.c_str(), 3, &one), "CMGR read");
  CHECK(strcmp(one.from, "+917000000001") == 0, "sender from the modem's line: %s", one.from);
  CHECK(strncmp(one.body, "hi\r\n+CMGL", 9) == 0, "whole text kept: %.20s", one.body);
  CHECK(strstr(one.body, "OK") == NULL, "closing OK not in the text");
  CHECK(!sms_parse_cmgr("\r\nOK\r\n", 5, &one), "empty index");
  CHECK(!sms_parse_cmgr("\r\n+CMS ERROR: 321\r\n", 5, &one), "error");
  std::string ok_in = "+CMGR: \"REC READ\",\"+919980052058\",\"\",\"26/12/18,10:00:00+22\"\r\nA\r\nOK\r\nB\r\n\r\nOK\r\n";
  CHECK(sms_parse_cmgr(ok_in.c_str(), 1, &one) && strncmp(one.body, "A\r\nOK\r\nB", 8) == 0, "OK line inside the text: %s", one.body);
}

int main() {
  test_action_table();
  test_queue();
  test_sms();
  printf(fails ? "%d FAILED\n" : "all v7.04 tests passed\n", fails);
  return fails ? 1 : 0;
}
