/* backend_mock.c — fake-data implementation of backend.h for UI development.
 * Never touches the modem: everything lives in memory and is lost on exit.
 *
 * Behaviour
 * - Seeds a few SMS (Chinese/English mix, 6-digit and alphanumeric codes, a
 *   long multi-part text, a failed outgoing one) and two past calls.
 * - Every 20 s backend_poll() makes something happen, alternating between a
 *   new incoming SMS and an incoming call (call: "ringing", then "ended" 8 s
 *   later). A status event goes out every 30 s with a drifting RSRP.
 * - backend_sms_send() blocks ~1.2 s like a real modem would; a body that
 *   contains "fail" or "失败" is stored as failed and returns 502.
 * - backend_event_fd() is a pipe that is poked after a send, so the "sms"
 *   event for the sent message reaches SSE clients right away.
 * - Bark push is not part of the backend: http_main feeds every emitted event
 *   to push.c, so the mock's fake SMS/calls are pushed like real ones. Run the
 *   mock with DJAGENT_CURL=tests/fake_curl.sh unless you really want pushes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"

#define MOCK_VERSION "0.1.0-mock"

typedef struct {
    long id;
    char *peer;
    int out;
    long long ts;
    char *body;
    int parts;
    const char *status;
} msg;

typedef struct {
    long id;
    char *number;
    long long start, end;
} call;

static msg  *g_msgs;  static int g_nmsg, g_capmsg;
static call *g_calls; static int g_ncall, g_capcall;
static long g_next_sms = 1, g_next_call = 1;
static long long g_t0;
static char g_dir[256];
static int g_pipe[2] = { -1, -1 };
static long g_pending_sms[32]; static int g_npending;
static long long g_next_gen, g_next_status, g_ring_end;
static long g_ringing = 0;
static int g_gen_count;
static double g_rsrp = -93;
static unsigned g_rand = 12345;
static backend_status_extra_fn g_status_extra;

static void mlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void mlog(const char *fmt, ...)
{
    char line[512];
    time_t t = time(NULL) + 8 * 3600;
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = (int)strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S+08 mock: ", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    ssize_t w = write(2, line, len);
    (void)w;
}

static long long mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

static unsigned rnd(void) { g_rand = g_rand * 1103515245u + 12345u; return (g_rand >> 16) & 0x7fff; }

static msg *add_msg(const char *peer, int out, long long ts, const char *body, int parts, const char *status)
{
    if (g_nmsg == g_capmsg) {
        int cap = g_capmsg ? g_capmsg * 2 : 16;
        msg *p = realloc(g_msgs, (size_t)cap * sizeof *p);
        if (!p) return NULL;
        g_msgs = p;
        g_capmsg = cap;
    }
    msg *m = &g_msgs[g_nmsg++];
    m->id = g_next_sms++;
    m->peer = strdup(peer);
    m->out = out;
    m->ts = ts;
    m->body = strdup(body);
    m->parts = parts;
    m->status = status;
    return m;
}

static call *add_call(const char *number, long long start, long long end)
{
    if (g_ncall == g_capcall) {
        int cap = g_capcall ? g_capcall * 2 : 8;
        call *p = realloc(g_calls, (size_t)cap * sizeof *p);
        if (!p) return NULL;
        g_calls = p;
        g_capcall = cap;
    }
    call *c = &g_calls[g_ncall++];
    c->id = g_next_call++;
    c->number = strdup(number);
    c->start = start;
    c->end = end;
    return c;
}

static void msg_json(sbuf *b, const msg *m)
{
    sbuf_printf(b, "{\"id\":%ld,\"peer\":", m->id);
    sbuf_json_str(b, m->peer);
    sbuf_printf(b, ",\"dir\":\"%s\",\"ts\":", m->out ? "out" : "in");
    sbuf_json_time(b, m->ts);
    sbuf_adds(b, ",\"body\":");
    sbuf_json_str(b, m->body);
    sbuf_printf(b, ",\"parts\":%d,\"status\":\"%s\"}", m->parts, m->status);
}

static void call_json(sbuf *b, const call *c, int as_event)
{
    sbuf_printf(b, "{\"id\":%ld,\"number\":", c->id);
    sbuf_json_str(b, c->number);
    if (as_event) sbuf_printf(b, ",\"state\":\"%s\"", c->end ? "ended" : "ringing");
    else sbuf_adds(b, ",\"dir\":\"in\"");
    sbuf_adds(b, ",\"start\":");
    sbuf_json_time(b, c->start);
    sbuf_adds(b, ",\"end\":");
    sbuf_json_time(b, c->end);
    if (!as_event) sbuf_adds(b, ",\"answered\":false");
    sbuf_adds(b, "}");
}

static const char LONG_TEXT[] =
    "【中国电信】尊敬的客户，您好！您的号码 138****8000 本月套餐使用情况如下："
    "国内通用流量已使用 28.6GB（套餐内 30GB），剩余 1.4GB；国内语音已使用 126 分钟（套餐内 500 分钟）；"
    "短信已使用 12 条。本月账单将于 1 日出账，当前可用余额 56.30 元。"
    "为避免超出套餐产生额外费用，您可回复 KTLL 办理 5 元 1GB 日包，次日 0 点失效。"
    "温馨提示：流量使用情况存在延迟，仅供参考，以实际出账为准。"
    "Thank you for choosing China Telecom. For details please visit the app or dial 10000. "
    "回复 TD 退订此类提醒。";

static const struct { const char *peer; const char *body; } TEMPLATES[] = {
    { "1069055533", "【招商银行】您的验证码为 %06u，您正在进行网上支付，金额 268.00 元，切勿告知他人。" },
    { "+8613800138000", "Your verification code is %06u. It expires in 10 minutes. Do not share it with anyone." },
    { "+8613800138000", "晚上 7 点在 Starbucks 见？我订了 2 楼靠窗的位置 ☕️" },
    { "95588", "【工商银行】校验码：%s，您正在登录手机银行，如非本人操作请致电 95588。" },
    { "10690329", "【京东】您的取件码为 %04u，包裹已到京东快递驿站（3 号楼东侧），请于 18:00 前取件。" },
    { "+8613800138000", "OK 收到，下周一 10:00 meeting，记得带 MacBook 和转接头。" },
};

static const char *CALLERS[] = { "+8613800138000", "+8613800138000", "021-12345678", "4008123123" };

int backend_init(const char *store_dir)
{
    snprintf(g_dir, sizeof g_dir, "%s", store_dir ? store_dir : "");
    g_t0 = mono_s();
    g_rand = (unsigned)time(NULL);
    if (pipe(g_pipe) == 0) {
        for (int i = 0; i < 2; i++) {
            fcntl(g_pipe[i], F_SETFL, fcntl(g_pipe[i], F_GETFL) | O_NONBLOCK);
            fcntl(g_pipe[i], F_SETFD, FD_CLOEXEC);
        }
    }
    long long now = time(NULL);
    add_msg("10001", 0, now - 3 * 86400 - 3600, LONG_TEXT, 3, "received");
    add_msg("+8613800138000", 0, now - 26 * 3600, "test 1", 1, "received");
    add_msg("+8613800138000", 1, now - 26 * 3600 + 60, "收到，today 下午再说 👍", 1, "sent");
    add_msg("1069055533", 0, now - 5 * 3600,
            "【招商银行】您的验证码为 482916，您尾号 6688 的信用卡正在进行网上支付，请在 5 分钟内完成验证，切勿告知他人。", 1, "received");
    add_msg("+8613800138000", 0, now - 3 * 3600, "Your Apple ID Code is: 739204. Don't share it with anyone.", 1, "received");
    add_msg("95588", 0, now - 2 * 3600, "【工商银行】校验码：A7K9Q2，您正在进行网上银行登录，如非本人操作请勿泄露。", 1, "received");
    add_msg("+8613800138000", 1, now - 40 * 60, "明天 3pm 开会 meeting room B2，记得带 laptop。", 1, "failed");
    add_msg("+8613800138000", 0, now - 20 * 60, "订单号 2026121812345 已发货，预计 12 月 20 日送达。", 1, "received");
    add_msg("+8613800138000", 0, now - 5 * 60, "test 2", 1, "received");
    add_msg("10690329", 0, now - 90, "【某某快递】您的包裹已到驿站，部分内容缺失……", 2, "partial");
    add_call("+8613800138000", now - 50 * 60, now - 50 * 60 + 22);
    add_call("4008123123", now - 7 * 3600, now - 7 * 3600 + 9);
    g_next_gen = g_t0 + 20;
    g_next_status = g_t0 + 30;
    mlog("init: %d sms, %d calls (data dir %s is not used)", g_nmsg, g_ncall, g_dir);
    return 0;
}

int backend_event_fd(void) { return g_pipe[0]; }

static void drain_pipe(void)
{
    char buf[64];
    if (g_pipe[0] < 0) return;
    while (read(g_pipe[0], buf, sizeof buf) > 0) {}
}

static void emit_call(backend_emit_fn emit, void *ctx, const call *c)
{
    sbuf b = SBUF_INIT;
    call_json(&b, c, 1);
    emit("call", b.data, ctx);
    sbuf_free(&b);
}

static const msg *find_msg(long id)
{
    for (int i = 0; i < g_nmsg; i++) if (g_msgs[i].id == id) return &g_msgs[i];
    return NULL;
}

static call *find_call(long id)
{
    for (int i = 0; i < g_ncall; i++) if (g_calls[i].id == id) return &g_calls[i];
    return NULL;
}

static void emit_sms(backend_emit_fn emit, void *ctx, const msg *m)
{
    sbuf b = SBUF_INIT;
    msg_json(&b, m);
    emit("sms", b.data, ctx);
    sbuf_free(&b);
}

void backend_poll(backend_emit_fn emit, void *ctx)
{
    drain_pipe();
    for (int i = 0; i < g_npending; i++) {
        const msg *m = find_msg(g_pending_sms[i]);
        if (m) emit_sms(emit, ctx, m);
    }
    g_npending = 0;

    long long t = mono_s();
    long long now = time(NULL);
    if (g_ringing && t >= g_ring_end) {
        call *c = find_call(g_ringing);
        g_ringing = 0;
        if (c) {
            c->end = now;
            mlog("call %ld ended", c->id);
            emit_call(emit, ctx, c);
        }
    }
    if (t >= g_next_gen) {
        g_next_gen = t + 20;
        int k = g_gen_count++;
        if (k % 2 == 1 && !g_ringing) {
            call *c = add_call(CALLERS[(k / 2) % 4], now, 0);
            if (c) {
                g_ringing = c->id;
                g_ring_end = t + 8;
                mlog("call %ld ringing from %s", c->id, c->number);
                emit_call(emit, ctx, c);
            }
        } else {
            int n = (int)(sizeof TEMPLATES / sizeof TEMPLATES[0]);
            int ti = (k / 2) % n;
            char body[512], code[8];
            static const char AN[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            for (int i = 0; i < 6; i++) code[i] = AN[rnd() % (sizeof AN - 1)];
            code[6] = 0;
            if (strstr(TEMPLATES[ti].body, "%s")) snprintf(body, sizeof body, TEMPLATES[ti].body, code);
            else snprintf(body, sizeof body, TEMPLATES[ti].body, (rnd() * 7919u + rnd()) % 1000000u % (strstr(TEMPLATES[ti].body, "%04u") ? 10000u : 1000000u));
            const msg *m = add_msg(TEMPLATES[ti].peer, 0, now, body, 1, "received");
            if (m) {
                mlog("sms %ld from %s", m->id, m->peer);
                emit_sms(emit, ctx, m);
            }
        }
    }
    if (t >= g_next_status) {
        g_next_status = t + 30;
        g_rsrp += (double)((int)(rnd() % 9) - 4);
        if (g_rsrp > -78) g_rsrp = -78;
        if (g_rsrp < -122) g_rsrp = -122;
        sbuf b = SBUF_INIT;
        backend_status_json(&b);
        emit("status", b.data, ctx);
        sbuf_free(&b);
    }
}

static long rss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[128];
    long kb = -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "VmRSS:", 6)) { kb = strtol(line + 6, NULL, 10); break; }
    fclose(f);
    return kb;
}

static int bars_for(int rsrp)
{
    if (rsrp >= -85) return 5;
    if (rsrp >= -95) return 4;
    if (rsrp >= -105) return 3;
    if (rsrp >= -115) return 2;
    if (rsrp >= -125) return 1;
    return 0;
}

void backend_status_json(sbuf *b)
{
    int rsrp = (int)g_rsrp;
    long rss = rss_kb();
    sbuf_adds(b, "{\"ok\":true,\"time\":");
    sbuf_json_time(b, (long long)time(NULL));
    sbuf_printf(b, ",\"uptime_s\":%lld", mono_s() - g_t0);
    sbuf_adds(b, ",\"modem\":{\"operator\":\"中国电信\",\"rat\":\"LTE\",\"band\":\"B3\"");
    sbuf_printf(b, ",\"rsrp\":%d,\"rsrq\":%d,\"sinr\":%.1f,\"rssi\":%d,\"bars\":%d,\"registered\":true,\"ims\":null}",
                rsrp, -10 + (rsrp + 93) / 6, 12.5 + (rsrp + 93) / 3.0, rsrp + 30, bars_for(rsrp));
    sbuf_adds(b, ",\"data\":{\"connected\":true,\"ipv4\":\"10.1.2.3\"}");
    sbuf_adds(b, ",\"agent\":{\"version\":\"" MOCK_VERSION "\",\"rss_kb\":");
    if (rss >= 0) sbuf_printf(b, "%ld", rss); else sbuf_adds(b, "null");
    sbuf_adds(b, ",\"store_dir\":");
    sbuf_json_str(b, g_dir);
    sbuf_printf(b, ",\"sms_count\":%d,\"call_count\":%d,\"me_used\":%d,\"me_total\":255",
                g_nmsg, g_ncall, g_nmsg % 7);
    if (g_status_extra) g_status_extra(b);
    sbuf_adds(b, "}}");
}

void backend_set_status_extra(backend_status_extra_fn fn) { g_status_extra = fn; }

void backend_sms_list_json(sbuf *b, long since_id, int limit)
{
    long last = 0;
    int n = 0;
    sbuf_adds(b, "{\"ok\":true,\"messages\":[");
    for (int i = 0; i < g_nmsg && n < limit; i++) {
        if (g_msgs[i].id <= since_id) continue;
        if (n++) sbuf_adds(b, ",");
        msg_json(b, &g_msgs[i]);
        last = g_msgs[i].id;
    }
    if (!n) last = since_id;   /* nothing new: echo the cursor back */
    sbuf_printf(b, "],\"last_id\":%ld}", last);
}

void backend_calls_json(sbuf *b, long since_id, int limit)
{
    long last = 0;
    int n = 0;
    sbuf_adds(b, "{\"ok\":true,\"calls\":[");
    for (int i = 0; i < g_ncall && n < limit; i++) {
        if (g_calls[i].id <= since_id) continue;
        if (n++) sbuf_adds(b, ",");
        call_json(b, &g_calls[i], 0);
        last = g_calls[i].id;
    }
    if (!n) last = since_id;
    sbuf_printf(b, "],\"last_id\":%ld}", last);
}

static void poke(void)
{
    if (g_pipe[1] >= 0) { ssize_t w = write(g_pipe[1], "x", 1); (void)w; }
}

int backend_sms_send(const char *to, const char *body_utf8, sbuf *out)
{
    if (!to || !body_utf8 || !*to || !*body_utf8) {
        sbuf_adds(out, "{\"ok\":false,\"error\":\"缺少号码或正文\"}");
        return 400;
    }
    usleep(1200 * 1000);   /* pretend the modem takes a while */
    int fail = strstr(body_utf8, "fail") || strstr(body_utf8, "失败");
    size_t bytes = strlen(body_utf8);
    int parts = bytes <= 140 ? 1 : (int)((bytes + 133) / 134);
    const msg *m = add_msg(to, 1, (long long)time(NULL), body_utf8, parts, fail ? "failed" : "sent");
    if (!m) {
        sbuf_adds(out, "{\"ok\":false,\"error\":\"内存不足\"}");
        return 500;
    }
    if (g_npending < (int)(sizeof g_pending_sms / sizeof g_pending_sms[0])) g_pending_sms[g_npending++] = m->id;
    poke();
    mlog("send %ld to %s: %s", m->id, to, fail ? "failed (simulated)" : "sent");
    if (fail) {
        sbuf_printf(out, "{\"ok\":false,\"error\":\"发送失败（模拟）：网络拒绝，CMS ERROR 500\",\"id\":%ld}", m->id);
        return 502;
    }
    sbuf_printf(out, "{\"ok\":true,\"id\":%ld}", m->id);
    return 200;
}

int backend_sms_delete(const long *ids, int n, sbuf *out)
{
    int deleted = 0;
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < g_nmsg; i++) {
            if (g_msgs[i].id != ids[k]) continue;
            free(g_msgs[i].peer);
            free(g_msgs[i].body);
            memmove(&g_msgs[i], &g_msgs[i + 1], (size_t)(g_nmsg - i - 1) * sizeof *g_msgs);
            g_nmsg--;
            deleted++;
            break;
        }
    }
    mlog("delete: %d of %d ids", deleted, n);
    sbuf_printf(out, "{\"ok\":true,\"deleted\":%d}", deleted);
    return 200;
}

void backend_shutdown(void)
{
    for (int i = 0; i < g_nmsg; i++) { free(g_msgs[i].peer); free(g_msgs[i].body); }
    for (int i = 0; i < g_ncall; i++) free(g_calls[i].number);
    free(g_msgs);
    free(g_calls);
    g_msgs = NULL; g_calls = NULL;
    g_nmsg = g_ncall = 0;
    if (g_pipe[0] >= 0) close(g_pipe[0]);
    if (g_pipe[1] >= 0) close(g_pipe[1]);
    g_pipe[0] = g_pipe[1] = -1;
    mlog("shutdown");
}
