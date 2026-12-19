#ifndef SIM_NUMBER_H
#define SIM_NUMBER_H
/* v7.07 (user, 18 Dec 2026): the unit's own mobile number, for the office page. Pure text handling, no modem:
 * host-tested (bench/tests/test_sim_number.c). The modem part is sim_number_find (gprs_health.ino).
 *
 *   SIM_NUMBER [<office number>] [<USSD code>]      office numbers / signed office command only
 *
 * The number is read from the SIM (AT+CNUM) or, with a code the office has checked on a phone, asked of the
 * network by USSD. Both modems (A7672S, SIM7600) answer AT+CNUM and AT+CUSD the same way; the USSD text may come
 * as UCS2 hex (data coding 72), which is decoded. Numbers: Indian mobiles (10 digits, 6-9 first, with or without
 * 91 / +91 / 0) and M2M (13 digits, with or without 91). */
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* The first mobile number in text (a run of digits that is one whole number, not part of a longer one), as 10 or
 * 13 digits. False: none. */
static inline bool sim_number_pick(const char *text, char out[14])
{
    out[0] = '\0';
    if (!text) return false;
    const char *p = text;
    while (*p) {
        if (*p < '0' || *p > '9') { p++; continue; }
        const char *s = p;
        while (*p >= '0' && *p <= '9') p++;
        size_t n = (size_t)(p - s);
        /* a number written with a '.' or ',' in it (Rs 10.50, 1,234) is not a phone number */
        if ((s > text && (s[-1] == '.' || s[-1] == ',') && s - 1 > text && s[-2] >= '0' && s[-2] <= '9') ||
            ((*p == '.' || *p == ',') && p[1] >= '0' && p[1] <= '9')) {
            continue;
        }
        const char *d = s;
        if (n == 11 && d[0] == '0') { d++; n--; }                          /* 0 9480012345 */
        else if (n == 12 && d[0] == '9' && d[1] == '1') { d += 2; n -= 2; } /* 91 9480012345 */
        else if (n == 15 && d[0] == '9' && d[1] == '1') { d += 2; n -= 2; } /* 91 + 13-digit M2M */
        if (n == 10 && d[0] >= '6' && d[0] <= '9') {
            memcpy(out, d, 10);
            out[10] = '\0';
            return true;
        }
        if (n == 13 && d[0] != '0') {
            memcpy(out, d, 13);
            out[13] = '\0';
            return true;
        }
    }
    return false;
}

/* AT+CNUM answer: +CNUM: "<name>","<number>",<type>  (none, or an empty number, when the SIM has none stored) */
static inline bool sim_cnum_pick(const char *resp, char out[14])
{
    out[0] = '\0';
    const char *p = resp ? strstr(resp, "+CNUM:") : NULL;
    while (p) {
        const char *q1 = strchr(p, '"');                        /* name */
        const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
        const char *q3 = q2 ? strchr(q2 + 1, '"') : NULL;       /* number */
        const char *q4 = q3 ? strchr(q3 + 1, '"') : NULL;
        const char *eol = strpbrk(p, "\r\n");
        if (q4 && (!eol || q4 < eol)) {
            char num[24];
            size_t n = (size_t)(q4 - q3 - 1);
            if (n < sizeof(num)) {
                memcpy(num, q3 + 1, n);
                num[n] = '\0';
                if (sim_number_pick(num, out)) return true;
            }
        }
        p = strstr(p + 6, "+CNUM:");
    }
    return false;
}

static inline int sim_hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* The whole +CUSD: line is in resp: its line end, after the closing quote when it has a text. The text itself may
 * hold line breaks ("Your number is\n94800..."): the first one was taken for the end, and the number was missed. */
static inline bool sim_cusd_complete(const char *resp)
{
    const char *p = resp ? strstr(resp, "+CUSD:") : NULL;
    if (!p) return false;
    const char *eol = strpbrk(p, "\r\n");
    const char *q1 = strchr(p, '"');
    if (!q1 || (eol && eol < q1)) return eol != NULL;     /* no text */
    const char *q2 = strchr(q1 + 1, '"');
    return q2 && strpbrk(q2, "\r\n") != NULL;
}

/* AT+CUSD answer: +CUSD: <m>[,"<text>"[,<dcs>]]. The text (UCS2 hex decoded, other letters dropped) in out;
 * *m the network's code (0 done, 1 the network asks for more, 2 ended, 4 not supported). False: no answer line
 * or no text. */
static inline bool sim_cusd_text(const char *resp, char *out, size_t osz, int *m)
{
    *m = -1;
    if (osz) out[0] = '\0';
    const char *p = resp ? strstr(resp, "+CUSD:") : NULL;
    if (!p || osz < 2) return false;
    p += 6;
    while (*p == ' ') p++;
    if (*p < '0' || *p > '9') return false;
    *m = *p - '0';
    const char *q1 = strchr(p, '"');
    const char *eol = strpbrk(p, "\r\n");
    if (!q1 || (eol && q1 > eol)) return false;
    const char *q2 = strchr(q1 + 1, '"');
    if (!q2) return false;
    const size_t n = (size_t)(q2 - q1 - 1);
    int dcs = -1;
    if (q2[1] == ',') {
        dcs = 0;
        for (const char *d = q2 + 2; *d >= '0' && *d <= '9'; d++) dcs = dcs * 10 + (*d - '0');
    }
    bool hex = n >= 4 && n % 4 == 0;
    for (size_t i = 0; i < n && hex; i++) hex = sim_hexval(q1[1 + i]) >= 0;
    size_t o = 0;
    if (hex && (dcs == 72 || dcs == 8 || dcs == 17)) {
        for (size_t i = 0; i + 3 < n && o + 1 < osz; i += 4) {
            const int hi = sim_hexval(q1[1 + i]) * 16 + sim_hexval(q1[2 + i]);
            const int lo = sim_hexval(q1[3 + i]) * 16 + sim_hexval(q1[4 + i]);
            if (hi == 0 && lo >= 0x20 && lo < 0x7F) out[o++] = (char)lo;
            else if (hi == 0 && (lo == '\n' || lo == '\r')) out[o++] = ' ';
        }
    } else {
        for (size_t i = 0; i < n && o + 1 < osz; i++) {
            const char c = q1[1 + i];
            out[o++] = (c >= 0x20 && c < 0x7F) ? c : ' ';
        }
    }
    out[o] = '\0';
    return o > 0;
}

/* A USSD code the unit may dial: starts with * or #, ends with #, only digits * # in between, 3-20 long */
static inline bool sim_ussd_ok(const char *c)
{
    const size_t n = c ? strlen(c) : 0;
    if (n < 3 || n > 20 || (c[0] != '*' && c[0] != '#') || c[n - 1] != '#') return false;
    for (size_t i = 0; i < n; i++) {
        if (!((c[i] >= '0' && c[i] <= '9') || c[i] == '*' || c[i] == '#')) return false;
    }
    return true;
}

/* SIM_NUMBER's value: "", "<office number>", "<USSD code>" or both, any order, spaces between.
 * False: something in it that is neither (nothing is done). */
static inline bool sim_arg_parse(const char *arg, char office[11], char ussd[21])
{
    office[0] = '\0';
    ussd[0] = '\0';
    const char *p = arg ? arg : "";
    while (*p) {
        while (*p == ' ' || *p == ',' || *p == ';') p++;
        if (!*p) break;
        char w[32];
        size_t n = 0;
        while (p[n] && p[n] != ' ' && p[n] != ',' && p[n] != ';') n++;
        if (n >= sizeof(w)) return false;
        memcpy(w, p, n);
        w[n] = '\0';
        p += n;
        if (sim_ussd_ok(w)) {
            if (ussd[0]) return false;
            memcpy(ussd, w, n + 1);
            continue;
        }
        const char *d = w;
        if (*d == '+') d++;
        size_t k = 0;
        while (d[k] >= '0' && d[k] <= '9') k++;
        if (d[k] != '\0' || k < 10 || k > 13 || office[0]) return false;
        memcpy(office, d + k - 10, 10);       /* office numbers are kept as their last 10 digits */
        office[10] = '\0';
    }
    return true;
}

#endif
