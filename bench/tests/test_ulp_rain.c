// Bench test (v7.02): runs the firmware's own ULP program (ulp_rain_program.h, built with ESP-IDF's
// ulp.h) in a ULP interpreter, once per simulated 1 ms (ULP_WAKEUP_TC = WIND_SAMPLING_US = 1000 us),
// against rain-gauge pin waveforms. Checks the debounce counts each bucket tip exactly once.
//
//   H=~/aio9_toolchain/acli/data/packages/esp32/tools/esp32-libs/3.3.6/include
//   cc -Iulpstub -I$H/ulp/ulp_fsm/include -I$H/ulp/ulp_common/include -I../.. test_ulp_rain.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "esp32/ulp.h"

static uint32_t slow_mem[2048];
#define RTC_SLOW_MEM slow_mem
#include "keep_state.h"

#define GPIO_NUM_34 34
#define GPIO_NUM_35 35
#define WIND_SAMPLING_US 1000
#define WIND_DEBOUNCE_CYCLES 1
// HULP reads the RTC_GPIO_IN register bit of the pin; here the low bit says which pin (34 -> 4, 35 -> 5)
#define I_GPIO_READ(gpio_num) I_RD_REG(DR_REG_RTCIO_BASE + 0x24, (gpio_num) - 30, (gpio_num) - 30)

// ---------------------------------------------------------------- the ULP interpreter
static ulp_insn_t prog[256];
static int prog_n = 0, target[256];
static void load(const ulp_insn_t *src, size_t count) {
  int label_at[64]; int pend = -1, pend_label[256];
  for (int i = 0; i < 64; i++) label_at[i] = -1;
  prog_n = 0;
  for (size_t i = 0; i < count; i++) {
    if (src[i].macro.opcode == OPCODE_MACRO) {
      if (src[i].macro.sub_opcode == SUB_OPCODE_MACRO_LABEL) label_at[src[i].macro.label] = prog_n;
      else if (src[i].macro.sub_opcode == SUB_OPCODE_MACRO_BRANCH) pend = src[i].macro.label;
      continue;
    }
    pend_label[prog_n] = pend; pend = -1;
    prog[prog_n++] = src[i];
  }
  for (int i = 0; i < prog_n; i++) {
    target[i] = pend_label[i] >= 0 ? label_at[pend_label[i]] : -1;
    if (pend_label[i] >= 0 && target[i] < 0) { printf("label %d not found\n", pend_label[i]); exit(2); }
  }
}
static int pin34 = 1, pin35 = 0;
static long steps_max = 0;
static void ulp_run_once(void) {
  uint16_t R[4] = {0, 0, 0, 0};
  int pc = 0, steps = 0;
  for (;;) {
    if (pc < 0 || pc >= prog_n || ++steps > 1000) { printf("ULP ran off (pc %d)\n", pc); exit(2); }
    const ulp_insn_t in = prog[pc];
    int next = pc + 1;
    switch (in.halt.opcode) {
      case OPCODE_RD_REG: R[0] = (in.rd_reg.low == 4) ? pin34 : pin35; break;
      case OPCODE_ALU:
        if (in.alu_reg.sub_opcode == SUB_OPCODE_ALU_REG) {
          uint16_t a = R[in.alu_reg.sreg], b = R[in.alu_reg.treg], r = 0;
          switch (in.alu_reg.sel) { case ALU_SEL_ADD: r = a + b; break; case ALU_SEL_SUB: r = a - b; break;
            case ALU_SEL_MOV: r = a; break; default: printf("alu sel %d\n", in.alu_reg.sel); exit(2); }
          R[in.alu_reg.dreg] = r;
        } else if (in.alu_imm.sub_opcode == SUB_OPCODE_ALU_IMM) {
          uint16_t a = R[in.alu_imm.sreg], b = in.alu_imm.imm, r = 0;
          switch (in.alu_imm.sel) { case ALU_SEL_ADD: r = a + b; break; case ALU_SEL_SUB: r = a - b; break;
            case ALU_SEL_MOV: r = b; break; default: printf("alu imm sel %d\n", in.alu_imm.sel); exit(2); }
          R[in.alu_imm.dreg] = r;
        } else { printf("alu sub %d\n", in.alu_reg.sub_opcode); exit(2); }
        break;
      case OPCODE_LD: R[in.ld.dreg] = slow_mem[R[in.ld.sreg] + in.ld.offset] & 0xFFFF; break;
      case OPCODE_ST: slow_mem[R[in.st.sreg] + in.st.offset] = ((uint32_t)pc << 21) | R[in.st.dreg]; break;
      case OPCODE_BRANCH:
        if (in.bx.sub_opcode == SUB_OPCODE_BX) next = target[pc];
        else if (in.b.sub_opcode == SUB_OPCODE_B) {
          const int take = in.b.cmp == B_CMP_L ? (R[0] < in.b.imm) : (R[0] >= in.b.imm);
          if (take) next = target[pc];
        } else { printf("branch sub %d\n", in.bx.sub_opcode); exit(2); }
        break;
      case OPCODE_HALT: if (steps > steps_max) steps_max = steps; return;
      default: printf("opcode %d at %d\n", in.halt.opcode, pc); exit(2);
    }
    pc = next;
  }
}

// ---------------------------------------------------------------- a run: power-on, then a waveform
static int rf_now(void) { return slow_mem[U_RF_COUNT] & 0xFFFF; }
static void power_on(int level) {
  memset(slow_mem, 0, sizeof slow_mem);
  ulp_rain_state_poweron(level, 0);   // what ULP_COUNTING sets on a power-on (keep_state.h)
  pin34 = level;
}
// level(t) for t in ms
typedef int (*wave_t)(int t);
static int run(int rest, wave_t w, int ms) {
  power_on(rest);
  for (int t = 0; t < ms; t++) { pin34 = w(t); ulp_run_once(); }
  return rf_now();
}

static int fails = 0;
static void check(const char *what, int got, int want) {
  int ok = got == want; if (!ok) fails++;
  printf("%s %-66s got %3d want %3d\n", ok ? "PASS" : "FAIL", what, got, want);
}

// reed normally open, pulled up: rest 1, a tip pulls low while the magnet passes
static int W_clean(int t) { return !(t >= 1000 && t < 1100); }
static int W_bounce(int t) {   // contact bounce: 6 ms of chatter at closing and at opening
  if (t >= 1000 && t < 1006) return (t & 1);
  if (t >= 1006 && t < 1094) return 0;
  if (t >= 1094 && t < 1100) return !(t & 1);
  return 1;
}
static int W_rebound(int t) {   // bucket rebound: closes 80 ms, opens 25 ms, closes again 30 ms
  if (t >= 1000 && t < 1080) return 0;
  if (t >= 1105 && t < 1135) return 0;
  return 1;
}
static int W_rebound_late(int t) {   // rebound 120 ms after release (still the same tip)
  if (t >= 1000 && t < 1080) return 0;
  if (t >= 1200 && t < 1230) return 0;
  return 1;
}
static int W_short15(int t) { return !(t >= 1000 && t < 1015); }
static int W_spike8(int t) { return !(t >= 1000 && t < 1008); }
static int W_spikes(int t) { return !((t % 97) == 0 || (t % 89) == 1 || (t % 101) < 3); }   // EMI spikes 1-3 ms
static int W_fast(int t) { int k = t % 1500; return !(k >= 500 && k < 560); }   // a tip every 1.5 s (0.25 mm at 600 mm/h)
static int W_fast_bounce(int t) { int k = t % 1500; if (k >= 500 && k < 504) return k & 1; return !(k >= 504 && k < 560); }
static int W_fast08(int t) { int k = t % 800; return !(k >= 300 && k < 360); }
static int W_two600(int t) { return !((t >= 1000 && t < 1060) || (t >= 1600 && t < 1660)); }
static int W_stuck(int t) { return !(t >= 1000 && t < 11000); }
static int W_closed(int t) { (void)t; return 0; }      // bucket resting with the magnet on the reed
static int W_closed_then_tip(int t) { return !(t < 3000 || (t >= 5000 && t < 5080)); }   // rests closed, opens, tips once
// reed normally closed: rest 0, a tip opens it for a moment
static int W_nc_tip(int t) { return (t >= 1000 && t < 1060); }
static int W_nc_short(int t) { return (t >= 1000 && t < 1020); }

int main(void) {
  const ulp_insn_t src[] = {
#include "ulp_rain_program.h"
  };
  load(src, sizeof src / sizeof src[0]);
  printf("ULP program: %d instructions (%zu bytes of the 512-byte reserve with macros)\n", prog_n, sizeof src);
  check("clean tip (100 ms closure)", run(1, W_clean, 3000), 1);
  check("contact bounce at close and open", run(1, W_bounce, 3000), 1);
  check("bucket rebound 25 ms after release", run(1, W_rebound, 3000), 1);
  check("bucket rebound 120 ms after release", run(1, W_rebound_late, 3000), 1);
  check("short closure 15 ms (still a tip)", run(1, W_short15, 3000), 1);
  check("8 ms spike (below the 10 ms debounce)", run(1, W_spike8, 3000), 0);
  check("EMI spikes of 1-3 ms for 60 s", run(1, W_spikes, 60000), 0);
  check("a tip every 1.5 s for 60 s", run(1, W_fast, 60000), 40);
  check("a tip every 1.5 s with bounce, 60 s", run(1, W_fast_bounce, 60000), 40);
  check("power-on with the bucket resting on the reed", run(0, W_closed, 5000), 0);
  check("power-on resting closed, then one tip", run(0, W_closed_then_tip, 8000), 1);
  check("normally-closed reed: one tip", run(0, W_nc_tip, 3000), 1);
  check("normally-closed reed: 20 ms opening", run(0, W_nc_short, 3000), 1);
  check("tips 0.8 s apart for 60 s (beyond any real rain)", run(1, W_fast08, 60000), 75);
  check("two real tips 600 ms apart", run(1, W_two600, 3000), 2);
  check("hold-off then reed stuck closed 10 s: one tip", run(1, W_stuck, 15000), 1);
  // wind (GPIO 35, rising edges) in the same program: a 10 Hz square wave for 5 s while it rains
  {
    power_on(1);
    for (int t = 0; t < 5000; t++) { pin35 = (t % 100) < 50; pin34 = W_fast(t); ulp_run_once(); }
    check("wind 10 Hz for 5 s (rising edges)", (int)(slow_mem[U_WIND_COUNT] & 0xFFFF), 50);
    check("rain counted alongside wind", rf_now(), 3);
  }
  printf("longest ULP run: %ld instructions (1 ms period)\n", steps_max);
  printf("%s (%d failed)\n", fails ? "FAILED" : "ALL PASSED", fails);
  return fails != 0;
}
