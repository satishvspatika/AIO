// cc -Wall -I../.. test_sim_number.c -o /tmp/t && /tmp/t     v7.07: the unit's own number (sim_number.h)
#include <stdio.h>
#include <string.h>
#include "sim_number.h"
static int bad = 0;
#define EXPECT(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); bad++; } } while (0)
static const char *pick(const char *t) { static char o[14]; return sim_number_pick(t, o) ? o : "-"; }
static const char *cnum(const char *t) { static char o[14]; return sim_cnum_pick(t, o) ? o : "-"; }
static const char *cusd(const char *t, int *m) { static char o[200]; return sim_cusd_text(t, o, sizeof(o), m) ? o : "-"; }

int main(void) {
  // numbers
  EXPECT(!strcmp(pick("Your number is 9480012345."), "9480012345"));
  EXPECT(!strcmp(pick("MSISDN:+919480012345 Bal Rs.10.50"), "9480012345"));
  EXPECT(!strcmp(pick("No: 919480012345"), "9480012345"));
  EXPECT(!strcmp(pick("09480012345"), "9480012345"));
  EXPECT(!strcmp(pick("M2M 5754100012345"), "5754100012345"));          // 13 digits
  EXPECT(!strcmp(pick("+915754100012345"), "5754100012345"));
  EXPECT(!strcmp(pick("Bal 1234567890.50"), "-"));                      // a sum, not a number
  EXPECT(!strcmp(pick("ICCID 89917190324928135642"), "-"));             // 20 digits
  EXPECT(!strcmp(pick("Valid till 18122026 Rs 99"), "-"));
  EXPECT(!strcmp(pick("call 1234567890"), "-"));                        // 10 digits, not a mobile
  EXPECT(!strcmp(pick("Rs.10 then 7012345678"), "7012345678"));
  EXPECT(!strcmp(pick(""), "-") && !strcmp(pick(NULL), "-"));
  // AT+CNUM
  EXPECT(!strcmp(cnum("\r\n+CNUM: \"\",\"+919480012345\",145\r\n\r\nOK\r\n"), "9480012345"));
  EXPECT(!strcmp(cnum("\r\n+CNUM: \"Own\",\"9480012345\",129\r\n\r\nOK\r\n"), "9480012345"));
  EXPECT(!strcmp(cnum("\r\n+CNUM: \"\",\"\",129\r\n\r\nOK\r\n"), "-"));
  EXPECT(!strcmp(cnum("\r\nOK\r\n"), "-"));
  EXPECT(!strcmp(cnum("\r\n+CME ERROR: 3\r\n"), "-"));
  EXPECT(!strcmp(cnum("+CNUM: \"\",\"\",129\r\n+CNUM: \"Voice\",\"+917012345678\",145\r\nOK"), "7012345678"));
  // AT+CUSD
  int m = -9;
  EXPECT(!strcmp(cusd("\r\nOK\r\n\r\n+CUSD: 0,\"Your mobile number is 9480012345\",15\r\n", &m), "Your mobile number is 9480012345") && m == 0);
  // UCS2 (data coding 72): "No 94"
  EXPECT(!strcmp(cusd("+CUSD: 0,\"004E006F00200039003400380030003000310032003300340035\",72\r\n", &m), "No 9480012345"));
  EXPECT(!strcmp(cusd("+CUSD: 4\r\n", &m), "-") && m == 4);
  EXPECT(!strcmp(cusd("+CUSD: 2\r\n", &m), "-") && m == 2);
  EXPECT(!strcmp(cusd("+CUSD: 1,\"1.Balance 2.Offers\",15\r\n", &m), "1.Balance 2.Offers") && m == 1);
  EXPECT(!strcmp(cusd("+CUSD: 0,\"abc", &m), "-"));                     // cut off: no closing quote
  EXPECT(!strcmp(cusd("OK", &m), "-") && m == -1);
  // a text with line breaks: read to its closing quote, not to the first break
  EXPECT(!sim_cusd_complete("+CUSD: 0,\"Your number is\n"));
  EXPECT(!sim_cusd_complete("+CUSD: 0,\"Your number is\n9480012345\",15"));
  EXPECT(sim_cusd_complete("OK\r\n+CUSD: 0,\"Your number is\n9480012345\",15\r\n"));
  EXPECT(sim_cusd_complete("+CUSD: 4\r\n") && !sim_cusd_complete("+CUSD: 4") && !sim_cusd_complete("OK\r\n"));
  EXPECT(!strcmp(pick(cusd("+CUSD: 0,\"Your number is\n9480012345\",15\r\n", &m)), "9480012345"));
  // a hex-looking plain text with dcs 15 is not decoded
  EXPECT(!strcmp(cusd("+CUSD: 0,\"1234\",15\r\n", &m), "1234"));
  // USSD codes and the command's value
  EXPECT(sim_ussd_ok("*1#") && sim_ussd_ok("*888*1#") && sim_ussd_ok("#121#"));
  EXPECT(!sim_ussd_ok("*1") && !sim_ussd_ok("1#") && !sim_ussd_ok("*1#;AT") && !sim_ussd_ok("*#") && !sim_ussd_ok(NULL));
  char off[11], us[21];
  EXPECT(sim_arg_parse("", off, us) && !off[0] && !us[0]);
  EXPECT(sim_arg_parse("9980945474", off, us) && !strcmp(off, "9980945474") && !us[0]);
  EXPECT(sim_arg_parse("+919980945474 *1#", off, us) && !strcmp(off, "9980945474") && !strcmp(us, "*1#"));
  EXPECT(sim_arg_parse("*888# 9980945474", off, us) && !strcmp(off, "9980945474") && !strcmp(us, "*888#"));
  EXPECT(!sim_arg_parse("9980945474 9980945475", off, us));
  EXPECT(!sim_arg_parse("*1# *2#", off, us));
  EXPECT(!sim_arg_parse("12345", off, us));
  EXPECT(!sim_arg_parse("*1#\"", off, us));
  EXPECT(!sim_arg_parse("ATD123;", off, us));
  printf(bad ? "sim_number: %d FAILED\n" : "sim_number: all OK\n", bad);
  return bad != 0;
}
