#!/bin/sh
# v7.06: SET_RF_RES twice in one slot: the last one must be what the unit starts with (cut from sms_remote.ino)
cd "$(dirname "$0")" && mkdir -p ../work || exit 1
{ cat <<'C'
#include <cmath>
#include <cstdio>
#include <cstring>
#include "../../sms_cmd.h"
#define SYSTEM 0
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define FILE_WRITE "w"
static int fsMutex; static int xSemaphoreTake(int, int) { return 1; } static void xSemaphoreGive(int) {}
struct File { operator bool() { return true; } void print(float, int) {} void close() {} };
static struct { File open(const char *, const char *) { return File(); } } SPIFFS;
static float nvs = 0.5f, RF_RESOLUTION = 0.5f; static bool force_delete_data;
struct Preferences { bool begin(const char *, bool) { return true; } int putFloat(const char *, float v) { nvs = v; return 4; } void end() {} };
static bool run(const char *arg, char *out, size_t osz) {
  bool done = false; const char *stn = "001981";
  switch (SMS_CMD_SET_RF_RES) {
C
  awk '/^  case SMS_CMD_SET_RF_RES: \{/{p=1} p; p&&/^  }$/{exit}' ../../sms_remote.ino
  cat <<'C'
  }
  return done;
}
int main() {
  char o[200]; int bad = 0;
  run("0.25", o, 200); if (nvs != 0.25f || !force_delete_data) { puts("FAIL 0.25"); bad = 1; }
  run("0.5", o, 200);  if (nvs != 0.5f) { printf("FAIL: starts at %.2f, answered: %s\n", nvs, o); bad = 1; }
  if (!bad) puts("rf_res: all OK");
  return bad;
}
C
} > ../work/rf_res.cpp
cc -c -I../.. ../../sms_cmd.c -o ../work/rf_res_cmd.o && c++ -w -I. -o ../work/rf_res ../work/rf_res.cpp ../work/rf_res_cmd.o && ../work/rf_res
