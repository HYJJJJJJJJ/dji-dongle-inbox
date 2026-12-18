/* push.c — Bark push notifications (see push.h).
 *
 * Request: POST <server>/push, Content-Type application/json, body
 *   {"device_key":"<key>","title":...,"body":...,"group":...,"level":...,
 *    "url":...,"copy":...,"autoCopy":"1","call":"1","id":...}
 * (field names from bark-server docs/API_V2.md and the Bark app's
 * docs/params.md). bark-server answers {"code":200,"message":"success",...};
 * a bad key gets HTTP 400 {"code":400,"message":"failed to get device token:
 * ..."}.
 *
 * Sending: curl -q -sS -g -m 20 ... --data-binary @- -w '\n%{http_code}'
 * with the JSON written to its stdin pipe and its stdout read back through a
 * second pipe. One child at a time; push_poll() reaps it with
 * waitpid(WNOHANG) and SIGKILLs it after PUSH_KILL_S.
 *
 * Results: HTTP 2xx = delivered to Bark (bark-server answers only after APNs
 * accepted the notification). curl errors, HTTP 429 and 5xx are transient:
 * the item goes back to the head of the queue and the queue waits 10 s, 20 s,
 * ... up to 10 min (one attempt per wait, so an offline modem costs one curl
 * per backoff step). Any other HTTP status means the key or server is wrong:
 * the whole queue is dropped and last_error tells the user.
 *
 * Queue items hold the request JSON without device_key; the key is added when
 * the request starts, so a corrected key applies to what is still queued.
 * Calls: the ringing push carries Bark's "id"; the ended event reuses it, so
 * Bark replaces the "来电" notification with "未接来电" (same id = update,
 * Bark docs). If the ringing push is still queued it is simply replaced. */
#define _GNU_SOURCE
#include "push.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "jparse.h"

extern char **environ;

#define SERVER_MAX  200
#define KEY_MAX     128
#define CLOCK_SANE  1704067200LL         /* 2024-01-01: earlier = clock not set yet */
#define RESP_HEAD   768

enum { PK_SMS, PK_CALL };
enum { JOB_NONE, JOB_QUEUE, JOB_TEST };
enum { RES_OK, RES_RETRY, RES_FATAL };
enum { T_NONE, T_PENDING, T_OK, T_ERROR };

typedef struct {
    char     *json;        /* request body without device_key */
    long long created;     /* mono ms */
    char      rkey[40];    /* replace key (calls), "" = none */
    char      what[32];    /* for the log */
    unsigned char kind, ring;
} pitem;

typedef struct {
    int  enabled, sms, call, body;
    char server[SERVER_MAX + 1];
    char key[KEY_MAX + 1];
} pcfg;
static pcfg g_cfg;

static int   g_inited;
static char *g_path;
static char  g_web_url[80];
static const char *g_curl = "/usr/bin/curl";

static pitem g_q[PUSH_QMAX];
static int   g_qn;

static pid_t     g_pid = -1;
static int       g_out = -1;
static int       g_job;
static pitem     g_cur;
static long long g_started;
static char      g_head[RESP_HEAD + 1];
static size_t    g_head_len;
static char      g_tail[8];
static size_t    g_total;

static long long g_retry_at;                       /* mono ms, 0 = now */
static long long g_backoff = PUSH_BACKOFF_MIN_S * 1000LL;
static long long g_last_ok, g_last_err_at;         /* wall s */
static char      g_last_err[200];

static long g_test_id;
static int  g_test_state, g_test_wanted;
static char g_test_err[200];
static long long g_test_at;

static char g_rang[8][40];                         /* calls whose ringing push reached Bark */
static int  g_rang_i;

/* ------------------------------------------------------------------ clocks, log */

static long long real_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static long long real_wall_s(void) { return (long long)time(NULL); }
static push_clock_fn g_mono = real_mono_ms, g_wall = real_wall_s;

void push_set_clocks(push_clock_fn mono_ms, push_clock_fn wall_s)
{
    g_mono = mono_ms ? mono_ms : real_mono_ms;
    g_wall = wall_s ? wall_s : real_wall_s;
}

static void plog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void plog(const char *fmt, ...)
{
    char line[512];
    time_t t = time(NULL) + 8 * 3600;
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = (int)strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S+08 push: ", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    ssize_t w = write(2, line, len);
    (void)w;
}

/* ------------------------------------------------------------------ UTF-8 / UTF-16 */

/* Lenient UTF-8 -> UTF-16 code units (what JavaScript string indices count),
 * invalid bytes become U+FFFD. out needs strlen(s) + 1 units. */
static size_t to_u16(const char *s, uint16_t *out)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t n = 0;
    while (*p) {
        unsigned c = *p, cp, len, min;
        if (c < 0x80) { out[n++] = (uint16_t)c; p++; continue; }
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; min = 0x10000; }
        else { out[n++] = 0xFFFD; p++; continue; }
        unsigned i;
        for (i = 1; i < len; i++) {
            if ((p[i] & 0xC0) != 0x80) break;
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (i < len || cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out[n++] = 0xFFFD; p++; continue;
        }
        p += len;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[n++] = (uint16_t)(0xD800 + (cp >> 10));
            out[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
        } else {
            out[n++] = (uint16_t)cp;
        }
    }
    out[n] = 0;
    return n;
}

/* UTF-16 units -> UTF-8 into out (always terminated, truncated on overflow). */
static void from_u16(const uint16_t *u, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned cp = u[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (u[i + 1] - 0xDC00);
            i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        char b[4];
        size_t k;
        if (cp < 0x80) { b[0] = (char)cp; k = 1; }
        else if (cp < 0x800) { b[0] = (char)(0xC0 | (cp >> 6)); b[1] = (char)(0x80 | (cp & 0x3F)); k = 2; }
        else if (cp < 0x10000) {
            b[0] = (char)(0xE0 | (cp >> 12)); b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            b[2] = (char)(0x80 | (cp & 0x3F)); k = 3;
        } else {
            b[0] = (char)(0xF0 | (cp >> 18)); b[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
            b[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (char)(0x80 | (cp & 0x3F)); k = 4;
        }
        if (o + k >= cap) break;
        memcpy(out + o, b, k);
        o += k;
    }
    if (cap) out[o] = 0;
}

/* Does u[0..n) contain the UTF-8 needle? */
static int u16_has(const uint16_t *u, size_t n, const char *needle)
{
    uint16_t nd[16];
    size_t m = to_u16(needle, nd);
    if (!m || m > n) return 0;
    for (size_t i = 0; i + m <= n; i++)
        if (!memcmp(u + i, nd, m * sizeof *nd)) return 1;
    return 0;
}

static int is_alnum(unsigned c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
static int is_digit(unsigned c) { return c >= '0' && c <= '9'; }
static int is_word(unsigned c) { return is_alnum(c) || c == '_'; }
static unsigned lower(unsigned c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
/* JavaScript \s */
static int is_jsspace(unsigned c)
{
    return c == ' ' || (c >= 0x09 && c <= 0x0D) || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}
static int in_set(unsigned c, const char *set_utf8)
{
    uint16_t s[32];
    size_t n = to_u16(set_utf8, s);
    for (size_t i = 0; i < n; i++) if (s[i] == c) return 1;
    return 0;
}

/* ------------------------------------------------------------------ app.js ports */

/* KW from app.js, same order (alternation order decides overlapping matches):
 * 验证码|校验码|确认码|动态码|动态密码|随机码|激活码|安全码|认证码|授权码|登录码|
 * 取件码|提货码|提取码|口令|verification|verify|code|otp|passcode|one[- ]time|\bpin\b  (gi) */
static const char *const KW[] = {
    "验证码", "校验码", "确认码", "动态码", "动态密码", "随机码", "激活码", "安全码", "认证码", "授权码", "登录码",
    "取件码", "提货码", "提取码", "口令", "verification", "verify", "code", "otp", "passcode", "one-time",
    "one time", "pin",
};
#define NKW (sizeof KW / sizeof KW[0])

static size_t kw_match(const uint16_t *u, size_t n, size_t i, const uint16_t kw[][16], const size_t *kwn)
{
    for (size_t k = 0; k < NKW; k++) {
        size_t m = kwn[k];
        if (i + m > n) continue;
        size_t j;
        for (j = 0; j < m; j++) if (lower(u[i + j]) != kw[k][j]) break;
        if (j < m) continue;
        if (!strcmp(KW[k], "pin") && ((i > 0 && is_word(u[i - 1])) || (i + m < n && is_word(u[i + m])))) continue;
        return m;
    }
    return 0;
}

/* findCode() in app.js: a 4–8 char token (digits, or letters mixed with
 * digits) near a keyword, skipping card tails, order numbers, amounts,
 * times and units. Indices are UTF-16 units like in JavaScript. */
int push_find_code(const char *text, char *out, size_t cap)
{
    if (!text || !*text || cap < 9) return 0;
    size_t len = strlen(text);
    uint16_t *u = malloc((len + 1) * sizeof *u);
    if (!u) return 0;
    size_t n = to_u16(text, u);
    static uint16_t kw[NKW][16];
    static size_t kwn[NKW];
    if (!kwn[0])
        for (size_t k = 0; k < NKW; k++) kwn[k] = to_u16(KW[k], kw[k]);

    /* keyword spans, non-overlapping, leftmost first (like a /g regex) */
    size_t kws[64][2], nk = 0;
    for (size_t i = 0; i < n && nk < 64;) {
        size_t m = kw_match(u, n, i, (const uint16_t (*)[16])kw, kwn);
        if (m) { kws[nk][0] = i; kws[nk][1] = i + m; nk++; i += m; }
        else i++;
    }
    int found = 0;
    long best = 1000000000L;
    for (size_t s = 0; nk && s < n;) {
        if (!is_alnum(u[s])) { s++; continue; }
        size_t e = s;
        while (e < n && is_alnum(u[e])) e++;
        size_t tl = e - s;
        size_t ts = s;
        s = e;
        /* /[A-Za-z0-9]{4,8}/g plus the "not glued to more alnum" checks
         * leaves exactly the maximal runs of length 4..8 */
        if (tl < 4 || tl > 8) continue;
        int has_digit = 0, all_digit = 1;
        for (size_t i = ts; i < e; i++) { if (is_digit(u[i])) has_digit = 1; else all_digit = 0; }
        if (!has_digit) continue;
        if (!all_digit) {            /* /^\d+(am|pm|gb|mb|kb|g|m|k|h|s|x)$/i */
            size_t d = ts;
            while (d < e && is_digit(u[d])) d++;
            if (d > ts) {
                char suf[8];
                size_t sl = e - d;
                for (size_t i = 0; i < sl; i++) suf[i] = (char)lower(u[d + i]);
                suf[sl] = 0;
                static const char *const units[] = {"am", "pm", "gb", "mb", "kb", "g", "m", "k", "h", "s", "x"};
                int unit = 0;
                for (size_t i = 0; i < sizeof units / sizeof units[0]; i++) if (!strcmp(suf, units[i])) unit = 1;
                if (unit) continue;
            }
        }
        size_t b0 = ts >= 4 ? ts - 4 : 0;
        const uint16_t *bf = u + b0;
        size_t bn = ts - b0;
        size_t an = e + 2 <= n ? 2 : n - e;
        const uint16_t *af = u + e;
        static const char *const ctx[] = {"尾号", "末四位", "末4位", "卡号", "账号", "单号", "编号", "号码", "手机",
                                          "拨", "致电", "电话", "热线", "客服"};
        int bad = 0;
        for (size_t i = 0; i < sizeof ctx / sizeof ctx[0] && !bad; i++) bad = u16_has(bf, bn, ctx[i]);
        if (bad) continue;
        static const char UNITCH[] = "元年月日号时分秒天个条次%";
        if (an >= 1 && in_set(af[0], UNITCH)) continue;
        if (an >= 2 && is_jsspace(af[0]) && in_set(af[1], UNITCH)) continue;
        static const char SEP[] = ".:：-/";
        if (an >= 2 && in_set(af[0], SEP) && is_digit(af[1])) continue;
        if (bn >= 2 && in_set(bf[bn - 1], SEP) && is_digit(bf[bn - 2])) continue;
        static const char CUR[] = "¥￥$";
        if (bn >= 1 && in_set(bf[bn - 1], CUR)) continue;
        if (bn >= 2 && is_jsspace(bf[bn - 1]) && in_set(bf[bn - 2], CUR)) continue;
        long dist = 1000000000L;
        for (size_t k = 0; k < nk; k++) {
            long d = kws[k][1] <= ts ? (long)(ts - kws[k][1])
                   : kws[k][0] >= e ? (long)(kws[k][0] - e + 4) : 1000000000L;
            if (d < dist) dist = d;
        }
        if (dist > 60) continue;
        long score = dist + (all_digit ? 0 : 3);
        if (score < best) {
            best = score;
            for (size_t i = 0; i < tl; i++) out[i] = (char)u[ts + i];
            out[tl] = 0;
            found = 1;
        }
    }
    free(u);
    return found;
}

/* sign() in app.js: /^\s*【([^】]{1,16})】/ or /【([^】]{1,16})】\s*$/ */
int push_sign(const char *text, char *out, size_t cap)
{
    if (cap) out[0] = 0;
    if (!text || !*text) return 0;
    size_t len = strlen(text);
    uint16_t *u = malloc((len + 1) * sizeof *u);
    if (!u) return 0;
    size_t n = to_u16(text, u);
    const uint16_t L = 0x3010, R = 0x3011;   /* 【 】 */
    int ok = 0;
    size_t i = 0;
    while (i < n && is_jsspace(u[i])) i++;
    if (i < n && u[i] == L) {
        size_t j = i + 1;
        while (j < n && u[j] != R) j++;
        if (j < n && j - i - 1 >= 1 && j - i - 1 <= 16) { from_u16(u + i + 1, j - i - 1, out, cap); ok = 1; }
    }
    for (size_t k = 0; !ok && k < n; k++) {
        if (u[k] != L) continue;
        size_t j = k + 1;
        while (j < n && u[j] != R) j++;
        if (j >= n || j - k - 1 < 1 || j - k - 1 > 16) continue;
        size_t t = j + 1;
        while (t < n && is_jsspace(u[t])) t++;
        if (t == n) { from_u16(u + k + 1, j - k - 1, out, cap); ok = 1; }
    }
    free(u);
    return ok;
}

static int mobile11(const char *d)
{
    if (strlen(d) != 11 || d[0] != '1') return 0;
    for (int i = 0; i < 11; i++) if (!is_digit((unsigned char)d[i])) return 0;
    return 1;
}

/* fmtNum() in app.js: /^(\+?86)?(1\d{2})(\d{4})(\d{4})$/ -> "+86 138 0013 8000" */
void push_fmt_num(const char *p, char *out, size_t cap)
{
    if (!p || !*p) { snprintf(out, cap, "未知号码"); return; }
    const char *d = NULL;
    int pre = 1;
    if (!strncmp(p, "+86", 3) && mobile11(p + 3)) d = p + 3;
    else if (!strncmp(p, "86", 2) && mobile11(p + 2)) d = p + 2;
    else if (mobile11(p)) { d = p; pre = 0; }
    if (!d) { snprintf(out, cap, "%s", p); return; }
    snprintf(out, cap, "%s%.3s %.4s %.4s", pre ? "+86 " : "", d, d + 3, d + 7);
}

/* ------------------------------------------------------------------ address parsing */

static int key_ok(const char *k)
{
    size_t n = strlen(k);
    if (n < 4 || n > KEY_MAX) return 0;
    for (size_t i = 0; i < n; i++)
        if (!is_alnum((unsigned char)k[i]) && !strchr("._~-", k[i])) return 0;
    return 1;
}

/* http(s)://host[:port][/prefix], printable ASCII without quotes, spaces,
 * query or fragment. */
static int server_ok(const char *s)
{
    size_t n = strlen(s);
    if (n > SERVER_MAX) return 0;
    const char *h;
    if (!strncmp(s, "https://", 8)) h = s + 8;
    else if (!strncmp(s, "http://", 7)) h = s + 7;
    else return 0;
    if (!*h || *h == '/') return 0;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7F || strchr("\"'<>\\`{}|^?#", c)) return 0;
    }
    return 1;
}

static void trim_copy(const char *in, char *out, size_t cap)
{
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    size_t n = strlen(in);
    while (n && (in[n - 1] == ' ' || in[n - 1] == '\t' || in[n - 1] == '\r' || in[n - 1] == '\n')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(out, in, n);
    out[n] = 0;
}

int push_parse_addr(const char *in, char *server, size_t scap, char *key, size_t kcap)
{
    char buf[512];
    if (!in) return -1;
    trim_copy(in, buf, sizeof buf);
    if (!buf[0]) return -1;
    char url[600];
    if (!strncasecmp(buf, "https://", 8) || !strncasecmp(buf, "http://", 7)) {
        snprintf(url, sizeof url, "%s", buf);
        size_t sl = buf[4] == 's' || buf[4] == 'S' ? 5 : 4;
        for (size_t i = 0; i < sl; i++) url[i] = (char)lower((unsigned char)url[i]);
    } else if (strchr(buf, '/') && strchr(buf, '.') && strchr(buf, '.') < strchr(buf, '/')) {
        snprintf(url, sizeof url, "https://%s", buf);        /* "api.day.app/KEY/" */
    } else {
        if (!key_ok(buf) || strlen(buf) >= kcap) return -1;
        strcpy(key, buf);
        return 1;
    }
    /* cut query / fragment */
    url[strcspn(url, "?#")] = 0;
    char *host = strstr(url, "://") + 3;
    char *path = strchr(host, '/');
    if (!path) return -1;
    size_t origin_len = (size_t)(path - url);
    /* segments */
    char *seg[16];
    int ns = 0;
    for (char *p = path; *p && ns < 16;) {
        while (*p == '/') *p++ = 0;
        if (!*p) break;
        seg[ns++] = p;
        while (*p && *p != '/') p++;
    }
    if (!ns) return -1;
    /* the key: the first segment that looks like a generated Bark key (16+
     * letters/digits; real ones are 22), else the first one */
    int ki = 0;
    for (int i = 0; i < ns; i++) {
        size_t l = strlen(seg[i]), j;
        for (j = 0; j < l && is_alnum((unsigned char)seg[i][j]); j++) {}
        if (l >= 16 && j == l) { ki = i; break; }
    }
    if (!key_ok(seg[ki]) || strlen(seg[ki]) >= kcap) return -1;
    char srv[SERVER_MAX + 2];
    size_t o = origin_len < sizeof srv ? origin_len : sizeof srv - 1;
    memcpy(srv, url, o);
    srv[o] = 0;
    for (int i = 0; i < ki; i++) {
        size_t l = strlen(srv);
        snprintf(srv + l, sizeof srv - l, "/%s", seg[i]);
    }
    if (!server_ok(srv) || strlen(srv) >= scap) return -1;
    strcpy(server, srv);
    strcpy(key, seg[ki]);
    return 2;
}

/* ------------------------------------------------------------------ time */

static long long days_from_civil(long long y, unsigned m, unsigned d)
{
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

long long push_iso_epoch(const char *s)
{
    int Y, M, D, h, m, sec, n = 0;
    if (!s || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &Y, &M, &D, &h, &m, &sec, &n) != 6 || n != 19) return 0;
    if (M < 1 || M > 12 || D < 1 || D > 31 || h > 23 || m > 59 || sec > 60) return 0;
    long long off = 0;
    const char *z = s + 19;
    if (*z == '+' || *z == '-') {
        int oh, om;
        if (sscanf(z + 1, "%2d:%2d", &oh, &om) != 2) return 0;
        off = (oh * 3600LL + om * 60LL) * (*z == '-' ? -1 : 1);
    } else if (*z != 'Z') {
        return 0;
    }
    long long t = days_from_civil(Y, (unsigned)M, (unsigned)D) * 86400 + h * 3600LL + m * 60LL + sec - off;
    return t > 0 ? t : 0;
}

/* ------------------------------------------------------------------ config */

static void cfg_defaults(void)
{
    g_cfg.enabled = 0;
    g_cfg.sms = g_cfg.call = g_cfg.body = 1;
    snprintf(g_cfg.server, sizeof g_cfg.server, "%s", PUSH_DEFAULT_SERVER);
    g_cfg.key[0] = 0;
}

static void mask_key(char *out, size_t cap)
{
    size_t n = strlen(g_cfg.key);
    snprintf(out, cap, "****%s", n > 4 ? g_cfg.key + n - 4 : "");
}

enum { F_ENABLED, F_SERVER, F_KEY, F_SMS, F_CALL, F_BODY, F_N };

static void cfg_load(void)
{
    cfg_defaults();
    int fd = open(g_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT) plog("open %s: %s (using defaults)", g_path, strerror(errno));
        return;
    }
    char buf[4096];
    ssize_t r = read(fd, buf, sizeof buf);
    close(fd);
    if (r <= 0 || r == (ssize_t)sizeof buf) { plog("%s: empty or too large, using defaults", g_path); return; }
    jfield f[F_N] = {{"enabled", JF_BOOL, 0, 0, NULL, 0}, {"server", JF_STR, 0, 0, NULL, 0}, {"key", JF_STR, 0, 0, NULL, 0},
                     {"sms", JF_BOOL, 0, 0, NULL, 0}, {"call", JF_BOOL, 0, 0, NULL, 0}, {"body", JF_BOOL, 0, 0, NULL, 0}};
    const char *err = NULL;
    if (jfields_parse(buf, (size_t)r, f, F_N, &err)) { plog("%s: %s, using defaults", g_path, err); return; }
    if (f[F_ENABLED].present && !f[F_ENABLED].is_null) g_cfg.enabled = (int)f[F_ENABLED].num;
    if (f[F_SMS].present && !f[F_SMS].is_null) g_cfg.sms = (int)f[F_SMS].num;
    if (f[F_CALL].present && !f[F_CALL].is_null) g_cfg.call = (int)f[F_CALL].num;
    if (f[F_BODY].present && !f[F_BODY].is_null) g_cfg.body = (int)f[F_BODY].num;
    if (f[F_SERVER].str && server_ok(f[F_SERVER].str)) snprintf(g_cfg.server, sizeof g_cfg.server, "%s", f[F_SERVER].str);
    else if (f[F_SERVER].str) plog("%s: bad server, using the default", g_path);
    if (f[F_KEY].str && key_ok(f[F_KEY].str)) snprintf(g_cfg.key, sizeof g_cfg.key, "%s", f[F_KEY].str);
    else if (f[F_KEY].str && f[F_KEY].str[0]) plog("%s: bad key, ignored", g_path);
    jfields_free(f, F_N);
}

static int cfg_save(void)
{
    sbuf b = SBUF_INIT;
    sbuf_printf(&b, "{\"enabled\":%s,\"server\":", g_cfg.enabled ? "true" : "false");
    sbuf_json_str(&b, g_cfg.server);
    sbuf_adds(&b, ",\"key\":");
    sbuf_json_str(&b, g_cfg.key);
    sbuf_printf(&b, ",\"sms\":%s,\"call\":%s,\"body\":%s}\n", g_cfg.sms ? "true" : "false",
                g_cfg.call ? "true" : "false", g_cfg.body ? "true" : "false");
    if (b.oom) { sbuf_free(&b); errno = ENOMEM; return -1; }
    size_t pl = strlen(g_path);
    char *tmp = malloc(pl + 5);
    if (!tmp) { sbuf_free(&b); errno = ENOMEM; return -1; }
    memcpy(tmp, g_path, pl);
    memcpy(tmp + pl, ".tmp", 5);
    int rc = -1, e = 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);   /* the key is a secret */
    if (fd >= 0) {
        size_t off = 0;
        while (off < b.len) {
            ssize_t w = write(fd, b.data + off, b.len - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            off += (size_t)w;
        }
        if (off == b.len && fsync(fd) == 0) rc = 0;
        e = errno;
        if (close(fd) && !rc) { rc = -1; e = errno; }
        if (!rc && rename(tmp, g_path)) { rc = -1; e = errno; }
        if (rc) unlink(tmp);
    } else {
        e = errno;
    }
    if (!rc) {                                     /* make the rename durable */
        char *dir = strdup(g_path), *sl = dir ? strrchr(dir, '/') : NULL;
        if (sl) {
            *sl = 0;
            int dfd = open(*dir ? dir : "/", O_RDONLY | O_CLOEXEC);
            if (dfd >= 0) { fsync(dfd); close(dfd); }
        }
        free(dir);
    }
    free(tmp);
    sbuf_free(&b);
    errno = e;
    return rc;
}

/* ------------------------------------------------------------------ queue */

static int active(void) { return g_cfg.enabled && g_cfg.key[0]; }

static void item_free(pitem *it) { free(it->json); memset(it, 0, sizeof *it); }

static void q_remove(int i)
{
    item_free(&g_q[i]);
    memmove(&g_q[i], &g_q[i + 1], (size_t)(g_qn - i - 1) * sizeof *g_q);
    g_qn--;
    memset(&g_q[g_qn], 0, sizeof *g_q);
}

static void q_drop_kind(int kind, const char *why)
{
    int n = 0;
    for (int i = g_qn - 1; i >= 0; i--)
        if (kind < 0 || g_q[i].kind == kind) { q_remove(i); n++; }
    if (n) plog("dropped %d queued push(es): %s", n, why);
}

static void enqueue(int kind, int ring, const char *rkey, const char *what, const sbuf *json)
{
    if (json->oom || !json->data) return;
    char *j = strdup(json->data);
    if (!j) return;
    long long now = g_mono();
    if (rkey && rkey[0]) {
        for (int i = 0; i < g_qn; i++) {
            if (strcmp(g_q[i].rkey, rkey)) continue;
            plog("%s replaces queued %s", what, g_q[i].what);
            free(g_q[i].json);
            g_q[i].json = j;
            g_q[i].created = now;
            g_q[i].ring = (unsigned char)ring;
            snprintf(g_q[i].what, sizeof g_q[i].what, "%s", what);
            return;
        }
    }
    if (g_qn == PUSH_QMAX) {
        plog("queue full (%d), dropping the oldest: %s", PUSH_QMAX, g_q[0].what);
        q_remove(0);
    }
    pitem *it = &g_q[g_qn++];
    it->json = j;
    it->created = now;
    it->kind = (unsigned char)kind;
    it->ring = (unsigned char)ring;
    snprintf(it->rkey, sizeof it->rkey, "%s", rkey ? rkey : "");
    snprintf(it->what, sizeof it->what, "%s", what);
    if (g_qn > 1 || g_pid > 0) plog("queued %s (%d waiting)", what, g_qn);
}

static void expire(void)
{
    long long now = g_mono();
    for (int i = g_qn - 1; i >= 0; i--)
        if (now - g_q[i].created > PUSH_TTL_S * 1000LL) {
            plog("dropping %s: not delivered within 24 h", g_q[i].what);
            q_remove(i);
        }
}

static int rang_delivered(const char *rkey)
{
    for (int i = 0; i < 8; i++) if (g_rang[i][0] && !strcmp(g_rang[i], rkey)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ building pushes */

/* JSON string of s cut to at most max bytes on a UTF-8 boundary (+ "…"). */
static void json_str_cut(sbuf *b, const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) { sbuf_json_str(b, s); return; }
    while (max && ((unsigned char)s[max] & 0xC0) == 0x80) max--;
    char *t = malloc(max + 4);
    if (!t) { b->oom = 1; return; }
    memcpy(t, s, max);
    memcpy(t + max, "\xE2\x80\xA6", 4);   /* … */
    sbuf_json_str(b, t);
    free(t);
}

static void common_tail(sbuf *b, const char *group, const char *level, const char *id)
{
    sbuf_adds(b, ",\"group\":");
    sbuf_json_str(b, group);
    if (level) { sbuf_adds(b, ",\"level\":"); sbuf_json_str(b, level); }
    if (id) { sbuf_adds(b, ",\"id\":"); sbuf_json_str(b, id); }
    if (g_web_url[0]) { sbuf_adds(b, ",\"url\":"); sbuf_json_str(b, g_web_url); }
    sbuf_adds(b, "}");
}

static void build_sms(sbuf *b, long id, const char *peer, const char *text, long long ts)
{
    char sender[128], code[16], bid[48];
    if (!push_sign(text, sender, sizeof sender)) push_fmt_num(peer, sender, sizeof sender);
    if (!text) text = "";
    sbuf_adds(b, "{\"title\":");
    if (g_cfg.body) {
        sbuf_json_str(b, sender);
        sbuf_adds(b, ",\"body\":");
        json_str_cut(b, *text ? text : "（空短信）", PUSH_BODY_MAX);
        if (push_find_code(text, code, sizeof code)) {
            sbuf_adds(b, ",\"copy\":");
            sbuf_json_str(b, code);
            sbuf_adds(b, ",\"autoCopy\":\"1\"");
        }
    } else {
        char line[200];
        snprintf(line, sizeof line, "收到 1 条短信，来自 %s", sender);
        sbuf_json_str(b, "新短信");
        sbuf_adds(b, ",\"body\":");
        sbuf_json_str(b, line);
    }
    snprintf(bid, sizeof bid, "djsms-%ld-%lld", id, ts);
    common_tail(b, "短信", "timeSensitive", bid);
}

static void call_rkey(char *out, size_t cap, long id, long long start) { snprintf(out, cap, "djcall-%ld-%lld", id, start); }

static void build_call(sbuf *b, const char *rkey, const char *number, int ended, const char *start_iso,
                       long long start, long long end)
{
    char num[96], title[160];
    push_fmt_num(number, num, sizeof num);
    snprintf(title, sizeof title, "%s%s", ended ? "未接来电：" : "来电：", num);
    sbuf_adds(b, "{\"title\":");
    sbuf_json_str(b, title);
    sbuf_adds(b, ",\"body\":");
    if (!ended) {
        sbuf_json_str(b, "正在响铃");
        sbuf_adds(b, ",\"call\":\"1\"");
        common_tail(b, "来电", "timeSensitive", rkey);
        return;
    }
    char line[96] = "";
    if (start >= CLOCK_SANE && start_iso && strlen(start_iso) >= 16)
        snprintf(line, sizeof line, "%.5s 来电", start_iso + 11);
    if (start > 0 && end >= start && end - start < 3600) {
        size_t l = strlen(line);
        snprintf(line + l, sizeof line - l, "%s响铃 %lld 秒", l ? "，" : "", end - start);
    }
    sbuf_json_str(b, line[0] ? line : "来电已挂断");
    /* becomes "passive" in start_next() if the ringing push reached Bark */
    common_tail(b, "来电", "timeSensitive", rkey);
}

void push_on_event(const char *event, const char *json)
{
    if (!g_inited || !event || !json || !active()) return;
    int sms = !strcmp(event, "sms"), call = !strcmp(event, "call");
    if ((!sms || !g_cfg.sms) && (!call || !g_cfg.call)) return;
    jfield f[5] = {{"id", JF_INT, 0, 0, NULL, 0}, {sms ? "peer" : "number", JF_STR, 0, 0, NULL, 0},
                   {sms ? "dir" : "state", JF_STR, 0, 0, NULL, 0}, {sms ? "ts" : "start", JF_STR, 0, 0, NULL, 0},
                   {sms ? "body" : "end", JF_STR, 0, 0, NULL, 0}};
    const char *err = NULL;
    if (jfields_parse(json, strlen(json), f, 5, &err)) { plog("ignoring %s event: %s", event, err); return; }
    long id = f[0].num;
    const char *who = f[1].str, *kind = f[2].str;
    long long t = push_iso_epoch(f[3].str);
    sbuf b = SBUF_INIT;
    char what[32];
    if (sms) {
        if (!kind || strcmp(kind, "in")) goto out;
        long long now = g_wall();
        /* the startup scan re-imports what came in while djagent was not
         * running: push only the last 24 h (unless the clock is not set yet,
         * then nothing can be judged and everything new is pushed) */
        if (now >= CLOCK_SANE && t > 0 && t < now - 86400) {
            plog("sms#%ld is older than 24 h, not pushed", id);
            goto out;
        }
        build_sms(&b, id, who, f[4].str, t);
        snprintf(what, sizeof what, "sms#%ld", id);
        enqueue(PK_SMS, 0, NULL, what, &b);
    } else {
        int ended = kind && !strcmp(kind, "ended");
        if (!kind || (!ended && strcmp(kind, "ringing"))) goto out;
        char rkey[40];
        call_rkey(rkey, sizeof rkey, id, t);
        build_call(&b, rkey, who, ended, f[3].str, t, push_iso_epoch(f[4].str));
        snprintf(what, sizeof what, "call#%ld %s", id, ended ? "ended" : "ringing");
        enqueue(PK_CALL, !ended, rkey, what, &b);
    }
out:
    sbuf_free(&b);
    jfields_free(f, 5);
}

/* ------------------------------------------------------------------ curl */

static void set_fl(int fd, int cloexec_only)
{
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (!cloexec_only) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
}

/* Start curl with data on its stdin. Returns 0, or -1 with *why set. */
static int spawn_curl(const char *data, size_t len, const char **why)
{
    char url[SERVER_MAX + 8];
    snprintf(url, sizeof url, "%s/push", g_cfg.server);
    char tmo[8];
    snprintf(tmo, sizeof tmo, "%d", PUSH_CURL_TIMEOUT_S);
    char *argv[] = {(char *)g_curl, "-q", "-sS", "-g", "-m", tmo, "--connect-timeout", "10",
                    "-H", "Content-Type: application/json; charset=utf-8",
                    "--data-binary", "@-", "-w", "\n%{http_code}", url, NULL};
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    if (pipe(in) || pipe(out)) {
        *why = "创建管道失败";
        goto fail;
    }
    for (int i = 0; i < 2; i++) { set_fl(in[i], 1); set_fl(out[i], 1); }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawnattr_init(&at);
#ifdef POSIX_SPAWN_USEVFORK
    posix_spawnattr_setflags(&at, POSIX_SPAWN_USEVFORK);   /* no page-table copy on the 16 MB box */
#endif
    pid_t pid;
    int rc = posix_spawn(&pid, g_curl, &fa, &at, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(in[0]);
    close(out[1]);
    in[0] = out[1] = -1;
    if (rc) {
        *why = "无法运行 curl";
        errno = rc;
        goto fail;
    }
    set_fl(in[1], 0);
    set_fl(out[0], 0);
    /* the request is a few KB and the pipe is empty: one write fits */
    ssize_t w;
    do w = write(in[1], data, len); while (w < 0 && errno == EINTR);
    close(in[1]);
    in[1] = -1;
    if (w != (ssize_t)len) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        *why = "写入 curl 失败";
        goto fail;
    }
    g_pid = pid;
    g_out = out[0];
    g_started = g_mono();
    g_head_len = g_total = 0;
    g_head[0] = 0;
    memset(g_tail, 0, sizeof g_tail);
    return 0;
fail:
    for (int i = 0; i < 2; i++) {
        if (in[i] >= 0) close(in[i]);
        if (out[i] >= 0) close(out[i]);
    }
    return -1;
}

static void drain(void)
{
    char buf[512];
    while (g_out >= 0) {
        ssize_t r = read(g_out, buf, sizeof buf);
        if (r > 0) {
            size_t n = (size_t)r;
            size_t take = n < RESP_HEAD - g_head_len ? n : RESP_HEAD - g_head_len;
            memcpy(g_head + g_head_len, buf, take);
            g_head_len += take;
            g_head[g_head_len] = 0;
            for (size_t i = 0; i < n; i++) {          /* rolling last bytes: "\n<code>" */
                memmove(g_tail, g_tail + 1, sizeof g_tail - 1);
                g_tail[sizeof g_tail - 1] = buf[i];
            }
            g_total += n;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close(g_out);                                /* EOF or error */
        g_out = -1;
    }
}

static int http_code(void)
{
    /* the last line, written by -w '\n%{http_code}' */
    size_t n = g_total < sizeof g_tail ? g_total : sizeof g_tail;
    const char *t = g_tail + sizeof g_tail - n;
    const char *nl = NULL;
    for (size_t i = 0; i < n; i++) if (t[i] == '\n') nl = t + i;
    if (!nl) return 0;
    int code = 0;
    for (const char *p = nl + 1; p < t + n; p++) {
        if (*p < '0' || *p > '9') return 0;
        code = code * 10 + (*p - '0');
    }
    return code;
}

/* "message" from a bark-server reply, for the error text */
static void reply_message(char *out, size_t cap)
{
    out[0] = 0;
    const char *m = strstr(g_head, "\"message\":\"");
    if (!m) return;
    m += 11;
    size_t o = 0;
    for (; *m && *m != '"' && o + 1 < cap && o < 120; m++) {
        if (*m == '\\' && m[1]) m++;
        out[o++] = *m;
    }
    out[o] = 0;
}

static const char *curl_err(int code)
{
    switch (code) {
    case 1: return "curl 不支持这个协议";
    case 3: return "服务器地址格式不对";
    case 5: case 6: return "无法解析服务器域名（模块可能没联网）";
    case 7: return "连不上推送服务器";
    case 28: return "请求超时";
    case 35: return "TLS 握手失败";
    case 51: case 58: case 59: case 60: case 77: case 83:
        return "证书校验失败（模块时间可能不对）";
    case 52: return "服务器没有返回内容";
    case 55: case 56: return "网络连接中断";
    case 127: return "找不到 curl";
    default: return NULL;
    }
}

static void set_err(const char *msg)
{
    snprintf(g_last_err, sizeof g_last_err, "%s", msg);
    g_last_err_at = g_wall();
}

static void on_result(int r, const char *msg, int http, long long ms)
{
    const char *what = g_job == JOB_TEST ? "test" : g_cur.what;
    if (r == RES_OK) {
        plog("%s -> HTTP %d in %lld ms", what, http, ms);
        g_last_ok = g_wall();
        g_last_err[0] = 0;
        g_last_err_at = 0;
        g_backoff = PUSH_BACKOFF_MIN_S * 1000LL;
        g_retry_at = 0;
    } else {
        set_err(msg);
    }
    if (g_job == JOB_TEST) {
        g_test_state = r == RES_OK ? T_OK : T_ERROR;
        snprintf(g_test_err, sizeof g_test_err, "%s", r == RES_OK ? "" : msg);
        g_test_at = g_wall();
        if (r != RES_OK) plog("test -> %s (%lld ms)", msg, ms);
        g_job = JOB_NONE;
        return;
    }
    if (r == RES_OK) {
        if (g_cur.ring) {
            snprintf(g_rang[g_rang_i], sizeof g_rang[0], "%s", g_cur.rkey);
            g_rang_i = (g_rang_i + 1) % 8;
        }
        item_free(&g_cur);
    } else if (r == RES_RETRY) {
        long long now = g_mono();
        g_retry_at = now + g_backoff;
        plog("%s -> %s, retry in %lld s", what, msg, g_backoff / 1000);
        g_backoff = g_backoff * 2 > PUSH_BACKOFF_MAX_S * 1000LL ? PUSH_BACKOFF_MAX_S * 1000LL : g_backoff * 2;
        int newer = 0;
        for (int i = 0; i < g_qn && g_cur.rkey[0]; i++) if (!strcmp(g_q[i].rkey, g_cur.rkey)) newer = 1;
        if (newer || g_qn == PUSH_QMAX || now - g_cur.created > PUSH_TTL_S * 1000LL) {
            item_free(&g_cur);
        } else {                                      /* back to the head of the queue */
            memmove(&g_q[1], &g_q[0], (size_t)g_qn * sizeof *g_q);
            g_q[0] = g_cur;
            g_qn++;
            memset(&g_cur, 0, sizeof g_cur);
        }
    } else {
        plog("%s -> %s", what, msg);
        item_free(&g_cur);
        q_drop_kind(-1, "the server rejected the request; fix the Bark address");
    }
    g_job = JOB_NONE;
}

/* killed: 0 = exited by itself, 1 = we SIGKILLed it (timeout), 2 = lost */
static void finish(int status, int killed)
{
    drain();
    if (g_out >= 0) { close(g_out); g_out = -1; }
    g_pid = -1;
    long long ms = g_mono() - g_started;
    int http = http_code();
    char msg[200], rm[128];
    int r;
    if (killed == 2) {
        r = RES_RETRY;
        snprintf(msg, sizeof msg, "curl 进程状态丢失");
    } else if (killed || !WIFEXITED(status)) {
        r = RES_RETRY;
        if (killed) snprintf(msg, sizeof msg, "请求超时（curl 没在 %d 秒内结束）", PUSH_KILL_S);
        else snprintf(msg, sizeof msg, "curl 被信号 %d 终止", WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    } else if (WEXITSTATUS(status)) {
        int ec = WEXITSTATUS(status);
        const char *t = curl_err(ec);
        r = ec == 1 || ec == 3 ? RES_FATAL : RES_RETRY;
        if (t) snprintf(msg, sizeof msg, "%s（curl %d）", t, ec);
        else snprintf(msg, sizeof msg, "curl 出错，退出码 %d", ec);
    } else if (http >= 200 && http < 300) {
        r = RES_OK;
        msg[0] = 0;
    } else {
        reply_message(rm, sizeof rm);
        r = http == 0 || http == 429 || http >= 500 ? RES_RETRY : RES_FATAL;
        if (r == RES_FATAL)
            snprintf(msg, sizeof msg, "Bark 拒绝了推送（HTTP %d）%s%s", http, rm[0] ? "：" : "", rm);
        else
            snprintf(msg, sizeof msg, "Bark 服务器暂时出错（HTTP %d）%s%s", http, rm[0] ? "：" : "", rm);
    }
    on_result(r, msg, http, ms);
}

static void start_next(void)
{
    sbuf req = SBUF_INIT;
    if (g_test_wanted) {
        g_test_wanted = 0;
        g_job = JOB_TEST;
        char body[160] = "收到这条通知，说明 4G 模块的短信和来电提醒能推到这台设备。";
        long long now = g_wall();
        if (now >= CLOCK_SANE) {
            time_t t = (time_t)(now + 8 * 3600);
            struct tm tm;
            gmtime_r(&t, &tm);
            size_t l = strlen(body);
            strftime(body + l, sizeof body - l, "（%H:%M:%S）", &tm);
        }
        sbuf_adds(&req, "{\"device_key\":");
        sbuf_json_str(&req, g_cfg.key);
        sbuf_adds(&req, ",\"title\":\"djagent 测试推送\",\"body\":");
        sbuf_json_str(&req, body);
        common_tail(&req, "测试", NULL, NULL);
    } else {
        g_cur = g_q[0];
        memmove(&g_q[0], &g_q[1], (size_t)(g_qn - 1) * sizeof *g_q);
        g_qn--;
        memset(&g_q[g_qn], 0, sizeof *g_q);
        g_job = JOB_QUEUE;
        sbuf_adds(&req, "{\"device_key\":");
        sbuf_json_str(&req, g_cfg.key);
        sbuf_adds(&req, ",");
        const char *j = g_cur.json + 1;               /* stored as {"title":...} */
        /* missed call after a ringing push that reached Bark: update it quietly.
         * Decided here, not when queued, because the ringing push may still
         * have been on its way then. User text cannot contain this sequence
         * (sbuf_json_str escapes quotes). */
        static const char TS[] = ",\"level\":\"timeSensitive\"";
        const char *lv = g_cur.kind == PK_CALL && !g_cur.ring && rang_delivered(g_cur.rkey) ? strstr(j, TS) : NULL;
        if (lv) {
            sbuf_add(&req, j, (size_t)(lv - j));
            sbuf_adds(&req, ",\"level\":\"passive\"");
            sbuf_adds(&req, lv + sizeof TS - 1);
        } else {
            sbuf_adds(&req, j);
        }
    }
    const char *why = "内存不足";
    errno = 0;
    g_started = g_mono();
    if (req.oom || spawn_curl(req.data, req.len, &why)) {
        char msg[120];
        snprintf(msg, sizeof msg, "%s（%s）", why, errno ? strerror(errno) : "?");
        on_result(RES_RETRY, msg, 0, 0);
    }
    sbuf_free(&req);
}

void push_poll(void)
{
    if (!g_inited) return;
    if (g_pid > 0) {
        drain();
        int st = 0;
        pid_t r = waitpid(g_pid, &st, WNOHANG);
        if (r == g_pid) {
            finish(st, 0);
        } else if (r < 0 && errno != EINTR) {
            plog("waitpid: %s", strerror(errno));
            finish(0, 2);
        } else if (g_mono() - g_started > PUSH_KILL_S * 1000LL) {
            kill(g_pid, SIGKILL);
            while (waitpid(g_pid, &st, 0) < 0 && errno == EINTR) {}
            finish(st, 1);
        }
        if (g_pid > 0) return;
    }
    expire();
    if (g_test_wanted) { start_next(); return; }
    if (!g_qn || !active() || (g_retry_at && g_mono() < g_retry_at)) return;
    start_next();
}

int push_fd(void) { return g_pid > 0 ? g_out : -1; }
int push_wait_ms(void) { return g_pid > 0 && g_out < 0 ? 10 : -1; }
int push_queued(void) { return g_qn; }
int push_busy(void) { return g_pid > 0; }
long long push_retry_at_ms(void) { return g_retry_at; }

/* ------------------------------------------------------------------ init / HTTP */

int push_init(const char *store_dir, const char *web_url)
{
    const char *e = getenv("DJAGENT_CURL");
    if (e && *e) g_curl = e;
    snprintf(g_web_url, sizeof g_web_url, "%s", web_url ? web_url : "");
    size_t n = strlen(store_dir ? store_dir : ".");
    g_path = malloc(n + 12);
    if (!g_path) return -1;
    snprintf(g_path, n + 12, "%s/push.json", store_dir ? store_dir : ".");
    cfg_load();
    g_inited = 1;
    char mk[16];
    mask_key(mk, sizeof mk);
    plog("init: %s, server %s, key %s, sms=%d call=%d body=%d, curl %s", g_cfg.enabled ? "enabled" : "disabled",
         g_cfg.server, g_cfg.key[0] ? mk : "(none)", g_cfg.sms, g_cfg.call, g_cfg.body, g_curl);
    return 0;
}

void push_shutdown(void)
{
    if (g_pid > 0) {
        kill(g_pid, SIGKILL);
        while (waitpid(g_pid, NULL, 0) < 0 && errno == EINTR) {}
        g_pid = -1;
    }
    if (g_out >= 0) { close(g_out); g_out = -1; }
    if (g_qn) plog("shutdown: %d queued push(es) dropped", g_qn);
    while (g_qn) q_remove(g_qn - 1);
    item_free(&g_cur);
    free(g_path);
    g_path = NULL;
    g_inited = 0;
    g_job = JOB_NONE;
    g_test_wanted = 0;
    g_test_state = T_NONE;
    g_retry_at = 0;
    g_backoff = PUSH_BACKOFF_MIN_S * 1000LL;
    g_last_ok = g_last_err_at = 0;
    g_last_err[0] = 0;
    memset(g_rang, 0, sizeof g_rang);
}

static void json_bool(sbuf *b, const char *k, int v) { sbuf_printf(b, ",\"%s\":%s", k, v ? "true" : "false"); }

static void last_fields(sbuf *b)
{
    sbuf_printf(b, ",\"queued\":%d,\"last_ok\":", g_qn + (g_job == JOB_QUEUE ? 1 : 0));
    sbuf_json_time(b, g_last_ok);
    sbuf_adds(b, ",\"last_error\":");
    sbuf_json_str(b, g_last_err[0] ? g_last_err : NULL);
}

void push_status_json(sbuf *b)
{
    sbuf_adds(b, ",\"push\":{\"enabled\":");
    sbuf_adds(b, g_cfg.enabled ? "true" : "false");
    json_bool(b, "has_key", g_cfg.key[0] != 0);
    last_fields(b);
    sbuf_adds(b, "}");
}

int push_get_json(sbuf *b)
{
    char mk[16];
    mask_key(mk, sizeof mk);
    sbuf_adds(b, "{\"ok\":true");
    json_bool(b, "enabled", g_cfg.enabled);
    sbuf_adds(b, ",\"server\":");
    sbuf_json_str(b, g_cfg.server);
    sbuf_adds(b, ",\"key\":");
    sbuf_json_str(b, g_cfg.key[0] ? mk : NULL);
    json_bool(b, "has_key", g_cfg.key[0] != 0);
    json_bool(b, "sms", g_cfg.sms);
    json_bool(b, "call", g_cfg.call);
    json_bool(b, "body", g_cfg.body);
    last_fields(b);
    sbuf_adds(b, ",\"last_error_at\":");
    sbuf_json_time(b, g_last_err[0] ? g_last_err_at : 0);
    json_bool(b, "sending", g_pid > 0);
    sbuf_adds(b, ",\"retry_in_s\":");
    long long now = g_mono();
    if (g_qn && g_retry_at > now && g_pid <= 0) sbuf_printf(b, "%lld", (g_retry_at - now + 999) / 1000);
    else sbuf_adds(b, "null");
    sbuf_adds(b, ",\"test\":");
    if (g_test_state == T_NONE) {
        sbuf_adds(b, "null");
    } else {
        static const char *const st[] = {"", "pending", "ok", "error"};
        sbuf_printf(b, "{\"id\":%ld,\"state\":\"%s\",\"error\":", g_test_id, st[g_test_state]);
        sbuf_json_str(b, g_test_state == T_ERROR ? g_test_err : NULL);
        sbuf_adds(b, ",\"at\":");
        sbuf_json_time(b, g_test_state == T_PENDING ? 0 : g_test_at);
        sbuf_adds(b, "}");
    }
    sbuf_adds(b, "}");
    return 200;
}

static int err_out(sbuf *out, int code, const char *msg)
{
    sbuf_adds(out, "{\"ok\":false,\"error\":");
    sbuf_json_str(out, msg);
    sbuf_adds(out, "}");
    return code;
}

int push_set(int enabled, const char *server, const char *key, int sms, int call, int body, sbuf *out)
{
    if (!g_inited) return err_out(out, 503, "推送模块没有初始化");
    char nserver[SERVER_MAX + 1], nkey[KEY_MAX + 1];
    snprintf(nserver, sizeof nserver, "%s", g_cfg.server);
    snprintf(nkey, sizeof nkey, "%s", g_cfg.key);
    if (server) {
        char s[SERVER_MAX + 2];
        trim_copy(server, s, sizeof s);
        size_t l = strlen(s);
        while (l && s[l - 1] == '/') s[--l] = 0;
        if (!s[0]) snprintf(s, sizeof s, "%s", PUSH_DEFAULT_SERVER);
        if (!server_ok(s)) return err_out(out, 400, "服务器地址要以 http:// 或 https:// 开头，不能带空格、? 或 #");
        snprintf(nserver, sizeof nserver, "%s", s);
    }
    if (key) {
        char t[8];
        trim_copy(key, t, sizeof t);
        if (!t[0]) {
            nkey[0] = 0;
        } else {
            int r = push_parse_addr(key, nserver, sizeof nserver, nkey, sizeof nkey);
            if (r < 0)
                return err_out(out, 400, "没认出 Bark 地址或 key：请粘贴 Bark App 首页显示的地址，"
                                         "例如 https://api.day.app/你的key/");
        }
    }
    int was_active = active();
    int changed_target = strcmp(nserver, g_cfg.server) || strcmp(nkey, g_cfg.key);
    pcfg old = g_cfg;
    snprintf(g_cfg.server, sizeof g_cfg.server, "%s", nserver);
    snprintf(g_cfg.key, sizeof g_cfg.key, "%s", nkey);
    if (enabled >= 0) g_cfg.enabled = !!enabled;
    if (sms >= 0) g_cfg.sms = !!sms;
    if (call >= 0) g_cfg.call = !!call;
    if (body >= 0) g_cfg.body = !!body;
    if (cfg_save()) {
        char m[160];
        snprintf(m, sizeof m, "保存失败：%s", strerror(errno));
        plog("saving %s: %s", g_path, strerror(errno));
        g_cfg = old;
        return err_out(out, 500, m);
    }
    char mk[16];
    mask_key(mk, sizeof mk);
    plog("config saved: enabled=%d server=%s key=%s sms=%d call=%d body=%d", g_cfg.enabled, g_cfg.server,
         g_cfg.key[0] ? mk : "(none)", g_cfg.sms, g_cfg.call, g_cfg.body);
    if (!active()) q_drop_kind(-1, "push is off or has no key");
    if (!g_cfg.sms) q_drop_kind(PK_SMS, "SMS pushes turned off");
    if (!g_cfg.call) q_drop_kind(PK_CALL, "call pushes turned off");
    if (changed_target || (active() && !was_active)) {   /* new target: try right away */
        g_retry_at = 0;
        g_backoff = PUSH_BACKOFF_MIN_S * 1000LL;
        if (changed_target) { g_last_err[0] = 0; g_last_err_at = 0; }
    }
    push_poll();
    return push_get_json(out);
}

int push_test(sbuf *out)
{
    if (!g_inited) return err_out(out, 503, "推送模块没有初始化");
    if (!g_cfg.key[0]) return err_out(out, 400, "还没有填 Bark 地址或 key");
    int waiting = g_pid > 0 && g_job == JOB_QUEUE;
    if (!g_test_wanted && !(g_pid > 0 && g_job == JOB_TEST)) {
        g_test_id++;
        g_test_wanted = 1;
        g_test_state = T_PENDING;
        g_test_err[0] = 0;
        plog("test push #%ld requested%s", g_test_id, waiting ? " (after the running request)" : "");
        push_poll();
    }
    sbuf_printf(out, "{\"ok\":true,\"test_id\":%ld,\"waiting\":%s}", g_test_id, waiting ? "true" : "false");
    return 200;
}
