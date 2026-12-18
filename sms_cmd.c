/* Same as AIO_LPC LPC1768/sms_cmd.c (v6.9.63): keep the two copies the same. */
#include "sms_cmd.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <strings.h>

static char up(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Case-blind search: office staff type in either case */
static const char *find_nocase(const char *hay, const char *needle)
{
    size_t n = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && up(hay[i]) == up(needle[i])) {
            i++;
        }
        if (i == n) {
            return hay;
        }
    }
    return NULL;
}

typedef struct {
    const char *name;
    sms_cmd_t cmd;
} cmd_name_t;

/* Longer names before their prefixes (SET_SERVER_2 before SERVER_2, STATUS before STAT) */
static const cmd_name_t s_names[] = {
    { "GET_STATUS",      SMS_CMD_GET_STATUS },
    { "GET_HEALTH",      SMS_CMD_GET_STATUS },
    { "STATUS",          SMS_CMD_GET_STATUS },
    { "STAT",            SMS_CMD_GET_STATUS },
    { "GET_GPS",         SMS_CMD_GET_GPS },
    { "GPS",             SMS_CMD_GET_GPS },
    { "GET_CONFIG",      SMS_CMD_GET_CONFIG },
    { "CONFIG",          SMS_CMD_GET_CONFIG },
    { "GET_NUM",         SMS_CMD_GET_NUM },
    { "SET_TIME",        SMS_CMD_SET_TIME },
    { "TIME",            SMS_CMD_SET_TIME },
    { "SET_STATION_ID",  SMS_CMD_SET_STN_ID },
    { "SET_STN_ID",      SMS_CMD_SET_STN_ID },
    { "STN_ID",          SMS_CMD_SET_STN_ID },
    { "SET_SERVER_1",    SMS_CMD_SET_SERVER_1 },
    { "SERVER_1",        SMS_CMD_SET_SERVER_1 },
    { "SET_SERVER_2",    SMS_CMD_SET_SERVER_2 },
    { "SERVER_2",        SMS_CMD_SET_SERVER_2 },
    { "SET_SERVER_MODE", SMS_CMD_SET_SERVER_MODE },
    { "SERVER_MODE",     SMS_CMD_SET_SERVER_MODE },
    { "ADD_NUM",         SMS_CMD_ADD_NUM },
    { "DEL_NUM",         SMS_CMD_DEL_NUM },
    { "STOP_SENDING",    SMS_CMD_STOP },
    { "STOP",            SMS_CMD_STOP },
    { "RESUME_SENDING",  SMS_CMD_RESUME },
    { "RESUME",          SMS_CMD_RESUME },
    { "ERASE_DATA",      SMS_CMD_ERASE_DATA },
    { "SET_OTA_SERVER",  SMS_CMD_SET_OTA_SERVER },
    { "OTA_SERVER",      SMS_CMD_SET_OTA_SERVER },
    { "RESTART",         SMS_CMD_RESTART },
    { "SET_RF_RES",      SMS_CMD_SET_RF_RES },
    { "RESEND",          SMS_CMD_RESEND },
    { "SIM_NUMBER",      SMS_CMD_SIM_NUMBER },
};

/* The command word at p (letters, digits, _), matched whole against the table */
static sms_cmd_t match_word(const char *p, const char **after)
{
    size_t n = 0;
    while ((p[n] >= 'A' && p[n] <= 'Z') || (p[n] >= 'a' && p[n] <= 'z') || (p[n] >= '0' && p[n] <= '9') || p[n] == '_') {
        n++;
    }
    *after = p + n;
    for (size_t i = 0; i < sizeof(s_names) / sizeof(s_names[0]); i++) {
        size_t m = strlen(s_names[i].name);
        if (m == n) {
            size_t k = 0;
            while (k < n && up(p[k]) == s_names[i].name[k]) {
                k++;
            }
            if (k == n) {
                return s_names[i].cmd;
            }
        }
    }
    return SMS_CMD_UNKNOWN;
}

static void take_arg(const char *p, char *arg, size_t arg_size)
{
    while (is_space(*p) || *p == '=' || *p == ':') {
        p++;
    }
    size_t n = 0;
    while (p[n] && p[n] != '\r' && p[n] != '\n' && n + 1 < arg_size) {
        arg[n] = p[n];
        n++;
    }
    while (n > 0 && is_space(arg[n - 1])) {
        n--;
    }
    arg[n] = '\0';
}

sms_cmd_t sms_cmd_parse(const char *body, char *arg, size_t arg_size)
{
    if (arg_size > 0) {
        arg[0] = '\0';
    }
    if (!body || !arg || arg_size == 0) {
        return SMS_CMD_NONE;
    }
    const char *after = NULL;
    const char *k = find_nocase(body, "VARSHA");
    sms_cmd_t cmd = SMS_CMD_NONE;
    if (k) {
        const char *p = k + 6;
        while (is_space(*p)) {
            p++;
        }
        cmd = match_word(p, &after);
    } else {
        const char *h = strchr(body, '#');
        if (h) {
            cmd = match_word(h + 1, &after);
        } else {
            /* The old 1768 accepted GET_GPS with no # or keyword */
            const char *g = find_nocase(body, "GET_GPS");
            if (g) {
                cmd = match_word(g, &after);
            }
        }
    }
    if (cmd != SMS_CMD_NONE && cmd != SMS_CMD_UNKNOWN && after) {
        take_arg(after, arg, arg_size);
    }
    return cmd;
}

bool sms_cmd_needs_office(sms_cmd_t cmd)
{
    switch (cmd) {
    case SMS_CMD_SET_TIME:
    case SMS_CMD_SET_STN_ID:
    case SMS_CMD_SET_SERVER_1:
    case SMS_CMD_SET_SERVER_2:
    case SMS_CMD_SET_SERVER_MODE:
    case SMS_CMD_ADD_NUM:
    case SMS_CMD_DEL_NUM:
    case SMS_CMD_GET_NUM:   /* The list itself is only for the office */
    case SMS_CMD_STOP:
    case SMS_CMD_RESUME:
    case SMS_CMD_ERASE_DATA:
    case SMS_CMD_SET_OTA_SERVER:
    case SMS_CMD_RESTART:
    case SMS_CMD_SET_RF_RES:
    case SMS_CMD_RESEND:
    case SMS_CMD_SIM_NUMBER:   /* 7.07: sends an SMS, may dial a USSD code */
        return true;
    default:
        return false;
    }
}

int sms_parse_rf_res(const char *arg)
{
    if (strcmp(arg, "0.25") == 0 || strcmp(arg, ".25") == 0) {
        return 25;
    }
    if (strcmp(arg, "0.5") == 0 || strcmp(arg, "0.50") == 0 || strcmp(arg, ".5") == 0 || strcmp(arg, ".50") == 0) {
        return 50;
    }
    return 0;
}

static long days_from_civil(int y, int m, int d);

/* 12 digits YYYYMMDDHHMM at p: the number, and the minutes since a fixed day. 0 if not a time. */
static uint64_t stamp12(const char *p, long *minutes)
{
    uint64_t v = 0;
    for (int i = 0; i < 12; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return 0;
        }
        v = v * 10u + (unsigned)(p[i] - '0');
    }
    const int yr = (int)(v / 100000000u), mo = (int)(v / 1000000u % 100u), da = (int)(v / 10000u % 100u);
    const int hr = (int)(v / 100u % 100u), mi = (int)(v % 100u);
    if (yr < 2024 || yr > 2079 || mo < 1 || mo > 12 || da < 1 || da > 31 || hr > 23 || mi > 59) {
        return 0;
    }
    *minutes = days_from_civil(yr, mo, da) * 1440L + hr * 60 + mi;
    return v;
}

bool sms_parse_range(const char *arg, uint64_t *from, uint64_t *to)
{
    long m1 = 0, m2 = 0;
    if (strlen(arg) < 12) {
        return false;
    }
    *from = stamp12(arg, &m1);
    const char *p = arg + 12;
    while (is_space(*p) || *p == '-') {
        p++;
    }
    if (*p == '\0') {
        *to = *from;
        return *from != 0 && arg[12] == '\0';
    }
    if (p == arg + 12 || strlen(p) != 12) {
        return false;
    }
    *to = stamp12(p, &m2);
    return *from != 0 && *to != 0 && m2 >= m1 && m2 - m1 < 1440;
}

uint64_t sms_record_time(const char *line)
{
    const char *p = strchr(line, ',');
    char d[13];
    long m;
    if (!p || strlen(p) < 18 || p[5] != '-' || p[8] != '-' || p[11] != ',' || p[14] != ':' || p[17] != ',') {
        return 0;
    }
    memcpy(d, p + 1, 4);
    memcpy(d + 4, p + 6, 2);
    memcpy(d + 6, p + 9, 2);
    memcpy(d + 8, p + 12, 2);
    memcpy(d + 10, p + 15, 2);
    d[12] = '\0';
    return stamp12(d, &m);
}

bool sms_record_is_filler(const char *line)
{
    return strstr(line, ",-106,") != NULL;
}

bool sms_number_last10(const char *number, char out[11])
{
    char digits[24];
    size_t n = 0;
    for (const char *p = number; p && *p && n < sizeof(digits); p++) {
        if (*p >= '0' && *p <= '9') {
            digits[n++] = *p;
        }
    }
    if (n < 10) {
        out[0] = '\0';
        return false;
    }
    memcpy(out, digits + n - 10, 10);
    out[10] = '\0';
    return true;
}

bool sms_number_same(const char *a, const char *b)
{
    char x[11], y[11];
    return sms_number_last10(a, x) && sms_number_last10(b, y) && strcmp(x, y) == 0;
}

bool sms_parse_time(const char *arg, char out[15])
{
    size_t n = 0;
    for (const char *p = arg; *p && n < 14; p++) {
        if (*p >= '0' && *p <= '9') {
            out[n++] = *p;
        } else if (*p != '-' && *p != ':' && *p != ' ' && *p != 'T' && *p != '/' && *p != ',') {
            return false;
        }
    }
    out[n] = '\0';
    if (n != 14) {
        return false;
    }
    int yr = (out[0]-'0')*1000 + (out[1]-'0')*100 + (out[2]-'0')*10 + (out[3]-'0');
    int mo = (out[4]-'0')*10 + (out[5]-'0');
    int da = (out[6]-'0')*10 + (out[7]-'0');
    int hr = (out[8]-'0')*10 + (out[9]-'0');
    int mi = (out[10]-'0')*10 + (out[11]-'0');
    int se = (out[12]-'0')*10 + (out[13]-'0');
    return yr >= 2024 && yr <= 2079 && mo >= 1 && mo <= 12 && da >= 1 && da <= 31 && hr <= 23 && mi <= 59 && se <= 59;
}

bool sms_parse_station_id(const char *arg, int digits, char *out, size_t out_size)
{
    size_t n = 0;
    bool nonzero = false;
    for (const char *p = arg; *p; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        nonzero |= (*p != '0');
        n++;
    }
    if (n == 0 || (int)n > digits || !nonzero || out_size < (size_t)digits + 1) {
        return false;
    }
    size_t pad = (size_t)digits - n;
    memset(out, '0', pad);
    memcpy(out + pad, arg, n);
    out[digits] = '\0';
    return true;
}

/* value of "name=" up to ';' or end, into out */
static bool field(const char *arg, const char *name, char *out, size_t out_size)
{
    const char *p = find_nocase(arg, name);
    if (!p) {
        return false;
    }
    p += strlen(name);
    size_t n = 0;
    while (p[n] && p[n] != ';' && !is_space(p[n])) {
        if (n + 1 >= out_size) {
            return false;   /* Too long: refused rather than cut */
        }
        out[n] = p[n];
        n++;
    }
    out[n] = '\0';
    return true;
}

static bool parse_server(const char *arg, bool need_path, char *host, size_t host_size, uint16_t *port,
                         char *path, size_t path_size, char *key, size_t key_size, bool *off)
{
    *off = false;
    char word[8];
    size_t n = 0;
    while (arg[n] && n + 1 < sizeof(word)) {
        word[n] = up(arg[n]);
        n++;
    }
    word[n] = '\0';
    if (strcmp(word, "OFF") == 0 || strcmp(word, "NONE") == 0) {
        *off = true;
        host[0] = path[0] = key[0] = '\0';
        *port = 0;
        return true;
    }
    char port_s[8] = "";
    if (!field(arg, "host=", host, host_size) || host[0] == '\0') {
        return false;
    }
    if (!need_path && !find_nocase(arg, "path=")) {
        path[0] = '\0';
    } else if (!field(arg, "path=", path, path_size) || path[0] != '/') {
        return false;
    }
    if (field(arg, "port=", port_s, sizeof(port_s)) && port_s[0]) {
        char *end = NULL;
        long v = strtol(port_s, &end, 10);
        if (*end != '\0' || v < 1 || v > 65535) {
            return false;
        }
        *port = (uint16_t)v;
    } else {
        *port = 80;
    }
    if (!field(arg, "key=", key, key_size)) {
        key[0] = '\0';
    }
    return true;
}

bool sms_parse_server2(const char *arg, char *host, size_t host_size, uint16_t *port,
                       char *path, size_t path_size, char *key, size_t key_size, bool *off)
{
    return parse_server(arg, true, host, host_size, port, path, path_size, key, key_size, off);
}

bool sms_parse_server1(const char *arg, char *host, size_t host_size, uint16_t *port,
                       char *path, size_t path_size, char *key, size_t key_size, bool *off)
{
    return parse_server(arg, false, host, host_size, port, path, path_size, key, key_size, off);
}

bool sms_payload_with_key(const char *payload, const char *key, char *out, size_t out_size)
{
    const char *start = NULL, *end = NULL;
    const char *f = strstr(payload, "&key=");
    if (f) {
        start = f + 5;
        end = strchr(start, '&');
        if (!end) {
            end = start + strlen(start);
        }
    } else {
        const char *j = strstr(payload, "\"ApiKey\":\"");
        if (j) {
            start = j + 10;
            end = strchr(start, '"');
        }
    }
    if (!start || !end) {
        return false;
    }
    size_t head = (size_t)(start - payload);
    size_t klen = strlen(key);
    size_t tail = strlen(end);
    if (head + klen + tail + 1 > out_size) {
        return false;
    }
    memcpy(out, payload, head);
    memcpy(out + head, key, klen);
    memcpy(out + head + klen, end, tail + 1);
    return true;
}

/* Days since 2000-03-01 style civil count (any fixed origin works: only differences are used) */
static long days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    long era = y / 400;
    long yoe = y - era * 400;
    long doy = (153L * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe;
}

static bool two(const char *p, int *out)
{
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') {
        return false;
    }
    *out = (p[0] - '0') * 10 + (p[1] - '0');
    return true;
}

bool sms_age_minutes(const char *sms_ts, const char *now14, long *out_minutes)
{
    int yy, mo, dd, hh, mi, ss;
    /* "yy/MM/dd,hh:mm:ss" */
    if (!sms_ts || strlen(sms_ts) < 17 || sms_ts[2] != '/' || sms_ts[5] != '/' || sms_ts[8] != ',' ||
        !two(sms_ts, &yy) || !two(sms_ts + 3, &mo) || !two(sms_ts + 6, &dd) ||
        !two(sms_ts + 9, &hh) || !two(sms_ts + 12, &mi) || !two(sms_ts + 15, &ss)) {
        return false;
    }
    if (!now14 || strlen(now14) < 12) {
        return false;
    }
    int nc, ny, nmo, nd, nh, nmi;
    if (!two(now14, &nc) || !two(now14 + 2, &ny) || !two(now14 + 4, &nmo) || !two(now14 + 6, &nd) ||
        !two(now14 + 8, &nh) || !two(now14 + 10, &nmi) || nc != 20 || ny < 24) {
        return false;   /* No valid clock (lost, year 2000): the age is unknown, not huge */
    }
    if (mo < 1 || mo > 12 || dd < 1 || dd > 31 || nmo < 1 || nmo > 12 || nd < 1 || nd > 31) {
        return false;
    }
    long a = days_from_civil(2000 + yy, mo, dd) * 1440L + hh * 60L + mi;
    long b = days_from_civil(2000 + ny, nmo, nd) * 1440L + nh * 60L + nmi;
    *out_minutes = b - a;
    return true;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

bool sms_decode_ucs2(char *body)
{
    size_t n = 0;
    while (body[n] && body[n] != '\r' && body[n] != '\n') {
        if (hexval(body[n]) < 0) {
            return false;
        }
        n++;
    }
    if (n < 8 || (n % 4) != 0) {
        return false;
    }
    for (size_t i = 0; i < n; i += 4) {
        if (body[i] != '0' || body[i + 1] != '0' || hexval(body[i + 2]) > 7) {
            return false;   /* Not plain ASCII: left as it is */
        }
    }
    size_t o = 0;
    for (size_t i = 0; i < n; i += 4) {
        body[o++] = (char)(hexval(body[i + 2]) * 16 + hexval(body[i + 3]));
    }
    body[o] = '\0';
    return true;
}

/* ---- Messages delivered twice (v6.9.55) ---- */
static uint16_t body_sum16(const char *b)
{
    uint16_t h = 0x1D0F;
    for (; b && *b; b++) {
        if (*b == '\r' || *b == '\n') {
            continue;      /* Line ends differ between list copies; the text doesn't */
        }
        h = (uint16_t)((h << 5) ^ (h >> 11) ^ (uint8_t)*b);
    }
    return h;
}

void sms_seen_clear(sms_seen_t *s)
{
    memset(s, 0, sizeof(*s));
}

static bool ts17(const char *ts, char out[18])
{
    /* "yy/MM/dd,hh:mm:ss": digits where digits belong, so a stamp compares as text */
    static const char shape[] = "dd/dd/dd,dd:dd:dd";
    if (!ts) return false;
    for (int i = 0; i < 17; i++) {
        char c = ts[i];
        if (shape[i] == 'd' ? (c < '0' || c > '9') : (c != shape[i])) {
            return false;
        }
    }
    memcpy(out, ts, 17);
    out[17] = '\0';
    return true;
}

void sms_seen_parse(sms_seen_t *s, const char *text)
{
    sms_seen_clear(s);
    int n = 0;
    const char *p = text;
    while (p && *p && n < SMS_SEEN_MAX) {
        char num[11];
        char ts[18];
        unsigned sum = 0;
        bool ok = true;
        for (int i = 0; i < 10; i++) {
            if (p[i] < '0' || p[i] > '9') { ok = false; break; }
            num[i] = p[i];
        }
        num[10] = '\0';
        ok = ok && p[10] == ' ' && ts17(p + 11, ts) && p[28] == ' ';
        if (ok) {
            char hex[5];
            memcpy(hex, p + 29, 4);
            hex[4] = '\0';
            char *end = NULL;
            sum = (unsigned)strtoul(hex, &end, 16);
            ok = end == hex + 4;
        }
        if (ok) {
            memcpy(s->e[n].num, num, sizeof(num));
            memcpy(s->e[n].ts, ts, sizeof(ts));
            s->e[n].body_sum = (uint16_t)sum;
            n++;
        }
        const char *nl = strchr(p, '\n');
        p = nl ? nl + 1 : NULL;
    }
}

int sms_seen_format(const sms_seen_t *s, char *out, size_t size)
{
    if (!out || size < SMS_SEEN_TEXT_LEN + 1) {
        return 0;
    }
    int o = 0;
    for (int i = 0; i < SMS_SEEN_MAX; i++) {
        const sms_seen_entry_t *e = &s->e[i];
        if (e->num[0]) {
            o += snprintf(out + o, size - (size_t)o, "%-10.10s %-17.17s %04X\r\n", e->num, e->ts, (unsigned)e->body_sum);
        } else {
            o += snprintf(out + o, size - (size_t)o, "%-33s\r\n", "-");   /* Free: same length */
        }
    }
    return o;
}

bool sms_seen_repeat(sms_seen_t *s, const char *from, const char *ts, const char *body, bool *changed)
{
    char num[11];
    char t[18];
    if (!sms_number_last10(from, num) || !ts17(ts, t)) {
        return false;
    }
    const uint16_t sum = body_sum16(body);
    int at = 0;
    for (int i = 0; i < SMS_SEEN_MAX; i++) {
        const sms_seen_entry_t *e = &s->e[i];
        if (e->num[0] && e->body_sum == sum && strcmp(e->num, num) == 0 && strcmp(e->ts, t) == 0) {
            return true;
        }
        /* Room for it: a free entry, else the oldest stamp */
        if (s->e[at].num[0] && (!e->num[0] || strcmp(e->ts, s->e[at].ts) < 0)) {
            at = i;
        }
    }
    memcpy(s->e[at].num, num, sizeof(num));
    memcpy(s->e[at].ts, t, sizeof(t));
    s->e[at].body_sum = sum;
    if (changed) *changed = true;
    return false;
}

/* ---- SET_OTA_SERVER ---- */
bool sms_parse_ota_server(const char *arg, char *host, size_t host_size, uint16_t *port, bool *off)
{
    size_t n = 0;
    unsigned long p = 80;
    bool dot = false;
    *off = false;
    if (strcasecmp(arg, "OFF") == 0 || strcasecmp(arg, "DEFAULT") == 0) {
        *off = true;
        return true;
    }
    while (isalnum((unsigned char)arg[n]) || arg[n] == '.' || arg[n] == '-') {
        dot = dot || arg[n] == '.';
        n++;
    }
    if (n == 0 || n >= host_size || !dot) {
        return false;
    }
    if (arg[n] != '\0') {
        char *end = NULL;
        if (arg[n] != ':' && arg[n] != ' ') {
            return false;
        }
        p = strtoul(arg + n + 1, &end, 10);
        if (end == arg + n + 1 || *end != '\0' || p == 0 || p > 65535UL) {
            return false;
        }
    }
    memcpy(host, arg, n);
    host[n] = '\0';
    *port = (uint16_t)p;
    return true;
}

void sms_copy_body(char *out, size_t size, const char *src, size_t len)
{
    if (len >= size) {
        size_t n = 0;
        while (n < len && hexval(src[n]) >= 0) {
            n++;
        }
        bool ucs2 = n >= 8 && (n % 4) == 0 && (n == len || is_space(src[n]));
        for (size_t i = 0; ucs2 && i < n; i += 4) {
            ucs2 = src[i] == '0' && src[i + 1] == '0' && hexval(src[i + 2]) <= 7;
        }
        if (ucs2) {
            size_t o = 0;
            for (size_t i = 0; i < n && o < size - 1; i += 4) {
                out[o++] = (char)(hexval(src[i + 2]) * 16 + hexval(src[i + 3]));
            }
            out[o] = '\0';
            return;
        }
        len = size - 1;
    }
    memcpy(out, src, len);
    out[len] = '\0';
}

bool sms_has_keyword(const char *body)
{
    return find_nocase(body, "VARSHA") != NULL;
}
