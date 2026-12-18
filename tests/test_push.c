/* test_push.c — macOS unit tests for src/push.c, run from the agent directory
 * (curl is replaced by tests/fake_curl.sh; nothing leaves the Mac):
 *   cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I src \
 *      tests/test_push.c src/push.c src/jparse.c src/sbuf.c -o out/test_push && out/test_push [tmpdir]
 * Covers: verification codes (tests/code_cases.tsv, shared with t_app.js),
 * signature / number formatting, Bark address parsing, push.json
 * load/save/masking, request JSON (escaping, fields, no secrets in argv),
 * event filtering, call ringing -> missed update, queue backoff / limit /
 * expiry, permanent errors, the test push and the curl kill timeout. */
#include "push.h"
#include "jparse.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_fail, g_pass;
#define CHECK(cond, ...) do { \
    if (cond) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static long long fake_mono = 5000000, fake_wall = 1797580000;   /* 2026-12-18 */
static long long mono(void) { return fake_mono; }
static long long wall(void) { return fake_wall; }

static char g_log[512];

/* ------------------------------------------------------------------ helpers */

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return strdup("");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t r = fread(b, 1, (size_t)n, f);
    b[r] = 0;
    fclose(f);
    return b;
}

static int requests(void)
{
    char *s = slurp(g_log);
    int n = 0;
    for (char *p = s; (p = strstr(p, "STDIN: ")); p++) n++;
    free(s);
    return n;
}

/* the n-th request (0-based): its ARGS line and STDIN JSON */
static int request(int n, char *args, size_t acap, char *json, size_t jcap)
{
    char *s = slurp(g_log), *p = s;
    int found = 0;
    for (int i = 0; p && (p = strstr(p, "ARGS:")); i++) {
        char *in = strstr(p, "\nSTDIN: "), *end = in ? strstr(in, "\n---\n") : NULL;
        if (!in || !end) break;
        if (i == n) {
            snprintf(args, acap, "%.*s", (int)(in - p), p);
            snprintf(json, jcap, "%.*s", (int)(end - in - 8), in + 8);
            found = 1;
            break;
        }
        p = end;
    }
    free(s);
    return found;
}

/* run push_poll() until the running curl finished (real time, fake clocks frozen) */
static void settle(void)
{
    for (int i = 0; i < 1000; i++) {
        push_poll();
        if (!push_busy()) return;
        usleep(5000);
    }
    printf("settle: curl still running after 5 s\n");
}

enum { RK, RT, RB, RG, RL, RU, RC, RA, RCALL, RID, RN };
static jfield rf[RN] = {
    {"device_key", JF_STR, 0, 0, NULL, 0}, {"title", JF_STR, 0, 0, NULL, 0}, {"body", JF_STR, 0, 0, NULL, 0},
    {"group", JF_STR, 0, 0, NULL, 0},      {"level", JF_STR, 0, 0, NULL, 0}, {"url", JF_STR, 0, 0, NULL, 0},
    {"copy", JF_STR, 0, 0, NULL, 0},       {"autoCopy", JF_STR, 0, 0, NULL, 0}, {"call", JF_STR, 0, 0, NULL, 0},
    {"id", JF_STR, 0, 0, NULL, 0},
};
static const char *F(int i) { return rf[i].str ? rf[i].str : "(none)"; }
static int is(int i, const char *v) { return rf[i].str && !strcmp(rf[i].str, v); }

/* parse request n into rf[]; returns 0 if it exists and is valid JSON */
static int parse_req(int n, char *args, size_t acap)
{
    static char json[16384];
    jfields_free(rf, RN);
    if (!request(n, args, acap, json, sizeof json)) return -1;
    const char *err = NULL;
    if (jfields_parse(json, strlen(json), rf, RN, &err)) { printf("  bad JSON (%s): %s\n", err, json); return -1; }
    return 0;
}

static void sms_event(long id, const char *peer, const char *dir, long long ts, const char *body)
{
    sbuf b = SBUF_INIT;
    sbuf_printf(&b, "{\"id\":%ld,\"peer\":", id);
    sbuf_json_str(&b, peer);
    sbuf_printf(&b, ",\"dir\":\"%s\",\"ts\":", dir);
    sbuf_json_time(&b, ts);
    sbuf_adds(&b, ",\"body\":");
    sbuf_json_str(&b, body);
    sbuf_adds(&b, ",\"parts\":1,\"status\":\"received\"}");
    push_on_event("sms", b.data);
    sbuf_free(&b);
}

static void call_event(long id, const char *number, const char *state, long long start, long long end)
{
    sbuf b = SBUF_INIT;
    sbuf_printf(&b, "{\"id\":%ld,\"number\":", id);
    sbuf_json_str(&b, number);
    sbuf_printf(&b, ",\"state\":\"%s\",\"start\":", state);
    sbuf_json_time(&b, start);
    sbuf_adds(&b, ",\"end\":");
    sbuf_json_time(&b, end);
    sbuf_adds(&b, "}");
    push_on_event("call", b.data);
    sbuf_free(&b);
}

static void set(const char *json_body_for_log, int enabled, const char *server, const char *key, int sms, int call, int body)
{
    sbuf o = SBUF_INIT;
    int code = push_set(enabled, server, key, sms, call, body, &o);
    CHECK(code == 200, "push_set(%s) -> %d %s", json_body_for_log, code, o.data ? o.data : "");
    sbuf_free(&o);
}

static char *get_json(void)
{
    sbuf o = SBUF_INIT;
    push_get_json(&o);
    return o.data;
}

/* ------------------------------------------------------------------ pure helpers */

static void t_codes(void)
{
    char *s = slurp("tests/code_cases.tsv");
    int n = 0;
    for (char *line = strtok(s, "\n"); line; line = strtok(NULL, "\n")) {
        char *tab = strchr(line, '\t');
        if (!tab) continue;
        *tab = 0;
        const char *want = line, *text = tab + 1;
        char got[16] = "-";
        if (!push_find_code(text, got, sizeof got)) strcpy(got, "-");
        CHECK(!strcmp(got, want), "find_code(%s) = %s, want %s", text, got, want);
        n++;
    }
    free(s);
    CHECK(n >= 15, "only %d code cases", n);
    printf("ok   verification codes: %d cases from tests/code_cases.tsv\n", n);
    char c[16];
    CHECK(!push_find_code(NULL, c, sizeof c) && !push_find_code("", c, sizeof c), "empty text");
    CHECK(!push_find_code("验证码 \xff\xfe 1234\xc3", c, 4), "cap too small must not overflow");
    CHECK(push_find_code("验证码 \xff\xfe 1234\xc3", c, sizeof c) && !strcmp(c, "1234"), "invalid UTF-8 tolerated: %s", c);
}

static void t_sign_num(void)
{
    char o[64];
    CHECK(push_sign("【招商银行】您的", o, sizeof o) && !strcmp(o, "招商银行"), "sign start %s", o);
    CHECK(push_sign("  【招商银行】您的", o, sizeof o) && !strcmp(o, "招商银行"), "sign start ws %s", o);
    CHECK(push_sign("xx 回复TD退订【京东】", o, sizeof o) && !strcmp(o, "京东"), "sign end %s", o);
    CHECK(push_sign("xx【京东】 \n", o, sizeof o) && !strcmp(o, "京东"), "sign end ws %s", o);
    CHECK(!push_sign("【】空", o, sizeof o), "empty sign");
    CHECK(!push_sign("中间【京东】中间", o, sizeof o), "sign in the middle");
    CHECK(!push_sign("【12345678901234567】x", o, sizeof o), "sign > 16");
    CHECK(push_sign("【1234567890123456】x", o, sizeof o), "sign == 16");
    CHECK(!push_sign(NULL, o, sizeof o), "sign NULL");
    push_fmt_num("+8613800138000", o, sizeof o);
    CHECK(!strcmp(o, "+86 138 0013 8000"), "fmt +86: %s", o);
    push_fmt_num("8613800138000", o, sizeof o);
    CHECK(!strcmp(o, "+86 138 0013 8000"), "fmt 86: %s", o);
    push_fmt_num("13800138000", o, sizeof o);
    CHECK(!strcmp(o, "138 0013 8000"), "fmt bare: %s", o);
    push_fmt_num("10086", o, sizeof o);
    CHECK(!strcmp(o, "10086"), "fmt short: %s", o);
    push_fmt_num(NULL, o, sizeof o);
    CHECK(!strcmp(o, "未知号码"), "fmt null: %s", o);
    CHECK(push_iso_epoch("2026-12-18T15:30:00+08:00") == 1797579000LL, "iso %lld", push_iso_epoch("2026-12-18T15:30:00+08:00"));
    CHECK(push_iso_epoch("2026-12-18T07:30:00Z") == 1797579000LL, "iso Z");
    CHECK(push_iso_epoch("2026-12-18 07:30") == 0 && push_iso_epoch(NULL) == 0, "iso bad");
}

static void t_addr(void)
{
    static const struct { const char *in; int rc; const char *server, *key; } C[] = {
        {"https://api.day.app/AbCdEfGhIjKlMnOpQrStUv/", 2, "https://api.day.app", "AbCdEfGhIjKlMnOpQrStUv"},
        {"https://api.day.app/AbCdEfGhIjKlMnOpQrStUv/这里改成你自己的推送内容", 2, "https://api.day.app", "AbCdEfGhIjKlMnOpQrStUv"},
        {"  https://api.day.app/XXXX/这里改成你自己的推送内容 \n", 2, "https://api.day.app", "XXXX"},
        {"https://api.day.app/XXXX", 2, "https://api.day.app", "XXXX"},
        {"HTTPS://api.day.app/XXXX/?a=1#x", 2, "https://api.day.app", "XXXX"},
        {"api.day.app/AbCdEfGhIjKlMnOpQrStUv", 2, "https://api.day.app", "AbCdEfGhIjKlMnOpQrStUv"},
        {"http://192.0.2.10:8080/AbCdEfGhIjKlMnOpQrStUv/title/body", 2, "http://192.0.2.10:8080", "AbCdEfGhIjKlMnOpQrStUv"},
        {"https://bark.example.com/bark/AbCdEfGhIjKlMnOpQrStUv/", 2, "https://bark.example.com/bark", "AbCdEfGhIjKlMnOpQrStUv"},
        {"AbCdEfGhIjKlMnOpQrStUv", 1, NULL, "AbCdEfGhIjKlMnOpQrStUv"},
        {"djagent-test-invalid-key", 1, NULL, "djagent-test-invalid-key"},
        {"", -1, NULL, NULL},
        {"hello world", -1, NULL, NULL},
        {"abc", -1, NULL, NULL},
        {"ftp://api.day.app/XXXX/", -1, NULL, NULL},
        {"https://api.day.app/", -1, NULL, NULL},
        {"https://api.day.app", -1, NULL, NULL},
        {"https://api.day.app/a\"b/", -1, NULL, NULL},
        {"https://api.day.app/key with space/", -1, NULL, NULL},
    };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
        char sv[256] = "", k[256] = "";
        int rc = push_parse_addr(C[i].in, sv, sizeof sv, k, sizeof k);
        int ok = rc == C[i].rc && (!C[i].server || !strcmp(sv, C[i].server)) && (!C[i].key || !strcmp(k, C[i].key));
        CHECK(ok, "parse_addr(%s) -> %d server=%s key=%s", C[i].in, rc, sv, k);
    }
    printf("ok   Bark address parsing: %zu cases\n", sizeof C / sizeof C[0]);
}

/* ------------------------------------------------------------------ with fake curl */

static void t_config(const char *dir)
{
    char path[600];
    snprintf(path, sizeof path, "%s/push.json", dir);
    push_init(dir, "http://192.168.225.1/");
    char *g = get_json();
    CHECK(strstr(g, "\"enabled\":false") && strstr(g, "\"key\":null") && strstr(g, "\"has_key\":false") &&
          strstr(g, "\"server\":\"https://api.day.app\"") && strstr(g, "\"sms\":true,\"call\":true,\"body\":true"),
          "defaults: %s", g);
    free(g);
    sbuf o = SBUF_INIT;
    CHECK(push_set(-1, NULL, "not a key!", -1, -1, -1, &o) == 400 && strstr(o.data, "没认出"), "bad key -> 400: %s", o.data);
    sbuf_reset(&o);
    CHECK(push_set(-1, "ftp://x", NULL, -1, -1, -1, &o) == 400, "bad server -> 400: %s", o.data);
    sbuf_free(&o);
    CHECK(access(path, F_OK) != 0, "nothing saved after rejected input");
    set("url", 1, NULL, "https://api.day.app/AbCdEfGhIjKlMnOpQrSt9z/这里改成你自己的推送内容", -1, -1, -1);
    struct stat st;
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600, "push.json mode %o", st.st_mode & 0777);
    char *f = slurp(path);
    CHECK(!strcmp(f, "{\"enabled\":true,\"server\":\"https://api.day.app\",\"key\":\"AbCdEfGhIjKlMnOpQrSt9z\","
                     "\"sms\":true,\"call\":true,\"body\":true}\n"), "file: %s", f);
    free(f);
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    CHECK(access(tmp, F_OK) != 0, "no tmp file left");
    g = get_json();
    CHECK(strstr(g, "\"key\":\"****St9z\"") && !strstr(g, "AbCdEf") && strstr(g, "\"has_key\":true"), "masked: %s", g);
    free(g);
    sbuf s = SBUF_INIT;
    push_status_json(&s);
    CHECK(!strcmp(s.data, ",\"push\":{\"enabled\":true,\"has_key\":true,\"queued\":0,\"last_ok\":null,\"last_error\":null}"),
          "status: %s", s.data);
    sbuf_free(&s);
    /* reload from disk */
    push_shutdown();
    push_init(dir, "http://192.168.225.1/");
    g = get_json();
    CHECK(strstr(g, "\"enabled\":true") && strstr(g, "****St9z"), "reloaded: %s", g);
    free(g);
    /* broken file -> defaults, no crash */
    push_shutdown();
    FILE *w = fopen(path, "w");
    fputs("{\"enabled\":tru", w);
    fclose(w);
    push_init(dir, "http://192.168.225.1/");
    g = get_json();
    CHECK(strstr(g, "\"enabled\":false") && strstr(g, "\"has_key\":false"), "broken file -> defaults: %s", g);
    free(g);
    set("restore", 1, NULL, "AbCdEfGhIjKlMnOpQrSt9z", -1, -1, -1);
    set("server only", -1, "https://bark.example.com/", NULL, -1, -1, -1);
    g = get_json();
    CHECK(strstr(g, "\"server\":\"https://bark.example.com\"") && strstr(g, "****St9z"), "server only: %s", g);
    free(g);
    set("server back", -1, "", NULL, -1, -1, -1);
    g = get_json();
    CHECK(strstr(g, "\"server\":\"https://api.day.app\""), "empty server -> default: %s", g);
    free(g);
    printf("ok   config load/save/mask\n");
}

static void t_sms(void)
{
    char args[4096];
    int r0 = requests();
    const char *text = "【招商银行】您的验证码为 482916，\"引号\" \\反斜杠\n第二行\t👍 尾号 6688。";
    sms_event(12, "1069055533", "in", fake_wall - 60, text);
    CHECK(push_queued() == 1 || push_busy(), "queued");
    push_poll();
    settle();
    CHECK(requests() == r0 + 1, "one request, got %d", requests() - r0);
    CHECK(parse_req(r0, args, sizeof args) == 0, "request JSON valid");
    CHECK(is(RK, "AbCdEfGhIjKlMnOpQrSt9z"), "device_key %s", F(RK));
    CHECK(is(RT, "招商银行"), "title %s", F(RT));
    CHECK(is(RB, text), "body round-trips through JSON escaping: %s", F(RB));
    CHECK(is(RG, "短信") && is(RL, "timeSensitive") && is(RU, "http://192.168.225.1/"), "group/level/url %s %s %s", F(RG), F(RL), F(RU));
    CHECK(is(RC, "482916") && is(RA, "1"), "copy %s autoCopy %s", F(RC), F(RA));
    CHECK(!rf[RCALL].present && is(RID, "djsms-12-1797579940"), "call absent, id %s", F(RID));
    CHECK(strstr(args, "[--data-binary] [@-]") && strstr(args, "[https://api.day.app/push]") && strstr(args, "[-m] [20]") &&
          strstr(args, "[-q]") && strstr(args, "[-g]"), "args: %s", args);
    CHECK(!strstr(args, "AbCdEf") && !strstr(args, "482916"), "no key / text in argv: %s", args);
    char *g = get_json();
    CHECK(strstr(g, "\"last_ok\":\"2026-12-18T") && strstr(g, "\"last_error\":null") && strstr(g, "\"queued\":0"), "after ok: %s", g);
    free(g);

    /* number as title, no code, long text truncated on a UTF-8 boundary */
    char big[4000] = "";
    for (int i = 0; i < 500; i++) strcat(big, "长");
    sms_event(13, "+8613800138000", "in", fake_wall, big);
    push_poll();
    settle();
    CHECK(parse_req(r0 + 1, args, sizeof args) == 0 && is(RT, "+86 138 0013 8000") && !rf[RC].present, "title %s copy %s", F(RT), F(RC));
    CHECK(rf[RB].str && strlen(rf[RB].str) == 1200 + 3 && !strcmp(rf[RB].str + 1200, "…"), "truncated to %zu", rf[RB].str ? strlen(rf[RB].str) : 0);

    /* filtered: outgoing, older than 24 h; pushed: old-looking but clock unset */
    int r1 = requests();
    sms_event(14, "+8613800138000", "out", fake_wall, "我发出去的");
    sms_event(15, "+8613800138000", "in", fake_wall - 86400 - 60, "昨天之前的");
    push_poll();
    settle();
    CHECK(requests() == r1 && push_queued() == 0, "out / old not pushed (%d)", requests() - r1);
    long long saved = fake_wall;
    fake_wall = 315964800;                       /* 1980: clock not set yet */
    sms_event(16, NULL, "in", saved - 5 * 86400, "开机补扫到的");
    push_poll();
    settle();
    fake_wall = saved;
    CHECK(requests() == r1 + 1 && parse_req(r1, args, sizeof args) == 0 && is(RT, "未知号码"), "unset clock -> pushed, title %s", F(RT));

    /* body off: no text, no code */
    set("body off", -1, NULL, NULL, -1, -1, 0);
    sms_event(17, "95588", "in", fake_wall, "【工商银行】校验码：A7K9Q2，勿泄露");
    push_poll();
    settle();
    CHECK(parse_req(r1 + 1, args, sizeof args) == 0 && is(RT, "新短信") && is(RB, "收到 1 条短信，来自 工商银行") &&
          !rf[RC].present && !rf[RA].present, "body off: %s / %s / copy %s", F(RT), F(RB), F(RC));
    set("body on", -1, NULL, NULL, -1, -1, 1);
    /* sms off */
    set("sms off", -1, NULL, NULL, 0, -1, -1);
    int r2 = requests();
    sms_event(18, "95588", "in", fake_wall, "x");
    push_poll();
    settle();
    CHECK(requests() == r2, "sms off -> nothing");
    set("sms on", -1, NULL, NULL, 1, -1, -1);
    printf("ok   sms pushes\n");
}

static void t_calls(void)
{
    char args[4096];
    int r0 = requests();
    long long st = fake_wall - 20;
    call_event(3, "+8613800138000", "ringing", st, 0);
    push_poll();
    settle();
    CHECK(parse_req(r0, args, sizeof args) == 0, "ringing request");
    CHECK(is(RT, "来电：+86 138 0013 8000") && is(RB, "正在响铃") && is(RCALL, "1") && is(RG, "来电") &&
          is(RL, "timeSensitive") && is(RID, "djcall-3-1797579980"), "ringing: %s %s call=%s %s %s id=%s",
          F(RT), F(RB), F(RCALL), F(RG), F(RL), F(RID));
    call_event(3, "+8613800138000", "ended", st, st + 22);
    push_poll();
    settle();
    CHECK(parse_req(r0 + 1, args, sizeof args) == 0, "ended request");
    CHECK(is(RT, "未接来电：+86 138 0013 8000") && is(RB, "15:46 来电，响铃 22 秒") && !rf[RCALL].present &&
          is(RL, "passive") && is(RID, "djcall-3-1797579980"), "ended: %s / %s / level %s / id %s", F(RT), F(RB), F(RL), F(RID));

    /* offline: ringing then ended while queued -> only the ended one, loud */
    setenv("FAKE_CURL_MODE", "net", 1);
    int r1 = requests();
    call_event(4, NULL, "ringing", fake_wall, 0);
    push_poll();
    settle();                                    /* first attempt fails */
    CHECK(requests() == r1 + 1 && push_queued() == 1, "ringing failed and queued (%d)", push_queued());
    call_event(4, NULL, "ended", fake_wall, fake_wall + 9);
    CHECK(push_queued() == 1, "ended replaced the queued ringing (%d)", push_queued());
    setenv("FAKE_CURL_MODE", "ok", 1);
    fake_mono += 10000;
    push_poll();
    settle();
    CHECK(requests() == r1 + 2 && parse_req(r1 + 1, args, sizeof args) == 0 && is(RT, "未接来电：未知号码") &&
          is(RL, "timeSensitive"), "after retry: %d reqs, %s level %s", requests() - r1, F(RT), F(RL));
    set("call off", -1, NULL, NULL, -1, 0, -1);
    int r2 = requests();
    call_event(5, "10086", "ringing", fake_wall, 0);
    push_poll();
    settle();
    CHECK(requests() == r2, "call off -> nothing");
    set("call on", -1, NULL, NULL, -1, 1, -1);
    printf("ok   call pushes\n");
}

static void t_backoff(void)
{
    setenv("FAKE_CURL_MODE", "net", 1);
    int r0 = requests();
    sms_event(30, "10086", "in", fake_wall, "a");
    push_poll();
    settle();
    long long expect[] = {10, 20, 40, 80, 160, 320, 600, 600};
    int ok = 1;
    for (int k = 0; k < 8; k++) {
        long long at = push_retry_at_ms();
        long long wait = (at - fake_mono) / 1000;
        if (wait != expect[k]) { ok = 0; printf("  step %d: wait %lld s, want %lld\n", k, wait, expect[k]); }
        int before = requests();
        fake_mono = at - 1;                     /* just before: no attempt, however often we poll */
        for (int i = 0; i < 50; i++) push_poll();
        if (push_busy() || requests() != before) { ok = 0; printf("  step %d: attempted early\n", k); }
        fake_mono = at;
        push_poll();
        settle();
        if (requests() != before + 1) { ok = 0; printf("  step %d: %d attempts\n", k, requests() - before); }
    }
    CHECK(ok, "backoff 10,20,...,600 s, one attempt per step");
    char *g = get_json();
    CHECK(strstr(g, "\"queued\":1") && strstr(g, "无法解析服务器域名") && strstr(g, "\"retry_in_s\":600"), "status while failing: %s", g);
    free(g);
    sbuf s = SBUF_INIT;
    push_status_json(&s);
    CHECK(strstr(s.data, "\"queued\":1") && strstr(s.data, "\"last_error\":\"无法解析服务器域名"), "status json: %s", s.data);
    sbuf_free(&s);

    /* queue limit: 60 more while waiting -> 50 kept, oldest dropped */
    for (int i = 0; i < 60; i++) sms_event(100 + i, "10086", "in", fake_wall, "q");
    CHECK(push_queued() == PUSH_QMAX, "queue capped at %d: %d", PUSH_QMAX, push_queued());
    /* the test push jumps the backoff; success flushes the whole queue */
    setenv("FAKE_CURL_MODE", "ok", 1);
    int before = requests();
    sbuf o = SBUF_INIT;
    CHECK(push_test(&o) == 200 && strstr(o.data, "\"test_id\":"), "test: %s", o.data);
    sbuf_free(&o);
    settle();
    for (int i = 0; i < 60 && (push_queued() || push_busy()); i++) { push_poll(); settle(); }
    char args[2048];
    CHECK(parse_req(before, args, sizeof args) == 0 && is(RT, "djagent 测试推送") && is(RG, "测试"), "test push first: %s", F(RT));
    CHECK(requests() == before + 1 + PUSH_QMAX && push_queued() == 0, "drained %d", requests() - before);
    /* the oldest of the 61 queued items (id 30) was the one dropped */
    CHECK(parse_req(before + 1, args, sizeof args) == 0 && is(RID, "djsms-110-1797580000"), "first drained id %s", F(RID));
    g = get_json();
    CHECK(strstr(g, "\"test\":{\"id\":") && strstr(g, "\"state\":\"ok\"") && strstr(g, "\"last_error\":null"), "after test: %s", g);
    free(g);
    (void)r0;

    /* expiry: an item stuck for 24 h is dropped */
    setenv("FAKE_CURL_MODE", "5xx", 1);
    sms_event(200, "10086", "in", fake_wall, "late");
    push_poll();
    settle();
    g = get_json();
    CHECK(push_queued() == 1 && strstr(g, "HTTP 503"), "5xx retried: %s", g);
    free(g);
    fake_mono += (long long)PUSH_TTL_S * 1000 + 1000;
    int b2 = requests();
    push_poll();
    CHECK(push_queued() == 0 && !push_busy() && requests() == b2, "expired after 24 h");
    printf("ok   backoff / limit / expiry\n");
}

static void t_fatal_and_timeout(void)
{
    /* a rejected key drops the whole queue */
    setenv("FAKE_CURL_MODE", "net", 1);
    sms_event(300, "10086", "in", fake_wall, "1");
    push_poll();
    settle();
    sms_event(301, "10086", "in", fake_wall, "2");
    sms_event(302, "10086", "in", fake_wall, "3");
    CHECK(push_queued() == 3, "3 queued: %d", push_queued());
    setenv("FAKE_CURL_MODE", "bad", 1);
    fake_mono = push_retry_at_ms();
    push_poll();
    settle();
    char *g = get_json();
    CHECK(push_queued() == 0 && strstr(g, "Bark 拒绝了推送（HTTP 400）：failed to get device token"), "fatal: %s", g);
    free(g);
    /* test push reports the error */
    sbuf o = SBUF_INIT;
    push_test(&o);
    sbuf_free(&o);
    settle();
    g = get_json();
    CHECK(strstr(g, "\"state\":\"error\"") && strstr(g, "HTTP 400"), "test error: %s", g);
    free(g);
    /* a curl that never ends is killed after PUSH_KILL_S */
    setenv("FAKE_CURL_MODE", "hang", 1);
    sms_event(303, "10086", "in", fake_wall, "hang");
    push_poll();
    usleep(100000);
    push_poll();
    CHECK(push_busy(), "running");
    fake_mono += PUSH_KILL_S * 1000LL + 1;
    push_poll();
    g = get_json();
    CHECK(!push_busy() && push_queued() == 1 && strstr(g, "请求超时"), "killed: %s", g);
    free(g);
    /* no key -> test refused; disabling drops the queue */
    set("disable", 0, NULL, NULL, -1, -1, -1);
    CHECK(push_queued() == 0, "disable drops queue");
    sms_event(304, "10086", "in", fake_wall, "off");
    CHECK(push_queued() == 0 && !push_busy(), "disabled -> ignored");
    set("clear key", -1, NULL, "", -1, -1, -1);
    o = (sbuf)SBUF_INIT;
    CHECK(push_test(&o) == 400 && strstr(o.data, "还没有填"), "test without key: %s", o.data);
    sbuf_free(&o);
    /* a missing curl binary is a (retried) error, not a crash */
    push_shutdown();
    printf("ok   fatal errors / timeout kill\n");
}

static void t_missing_curl(const char *dir)
{
    setenv("DJAGENT_CURL", "/nonexistent/curl", 1);
    push_init(dir, "http://192.168.225.1/");
    set("enable", 1, NULL, "AbCdEfGhIjKlMnOpQrSt9z", -1, -1, -1);
    sms_event(400, "10086", "in", fake_wall, "x");
    push_poll();
    settle();
    char *g = get_json();
    CHECK(push_queued() == 1 && (strstr(g, "无法运行 curl") || strstr(g, "找不到 curl")), "missing curl: %s", g);
    free(g);
    push_shutdown();
    printf("ok   missing curl\n");
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    char dir[512];
    snprintf(dir, sizeof dir, "%s/push-test-%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
    mkdir(dir, 0700);
    snprintf(g_log, sizeof g_log, "%s/curl.log", dir);
    const char *fc = getenv("DJAGENT_CURL");
    char fcpath[512];
    if (!fc) {
        if (!realpath("tests/fake_curl.sh", fcpath)) { printf("run from the agent directory\n"); return 2; }
        setenv("DJAGENT_CURL", fcpath, 1);
    }
    setenv("FAKE_CURL_LOG", g_log, 1);
    setenv("FAKE_CURL_MODE", "ok", 1);
    push_set_clocks(mono, wall);

    t_codes();
    t_sign_num();
    t_addr();
    t_config(dir);
    t_sms();
    t_calls();
    t_backoff();
    t_fatal_and_timeout();
    t_missing_curl(dir);
    jfields_free(rf, RN);
    printf("fake curl was run %d times; log %s\n", requests(), g_log);
    if (!g_fail) {                               /* keep the files for a failed run */
        char p[600];
        snprintf(p, sizeof p, "%s/push.json", dir);
        unlink(p);
        unlink(g_log);
        rmdir(dir);
    }
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
