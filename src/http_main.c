/* http_main.c — djagent main(): single-threaded poll loop serving the embedded
 * web UI, the JSON API and Server-Sent Events. See ../docs/API.md.
 *
 * Design notes
 * - Every socket is non-blocking. Responses are built fully in memory (static
 *   assets are sent zero-copy from .rodata) and written as POLLOUT allows, so
 *   a slow client never stalls the loop. SSE clients whose backlog exceeds
 *   SSE_MAX_PENDING or that make no write progress for WRITE_TIMEOUT_MS are
 *   dropped.
 * - HTTP/1.1 subset: GET/HEAD/POST, Content-Length bodies up to 16 KB, no
 *   chunked requests, one request per connection (Connection: close). After
 *   the response we half-close and drain input briefly ("lingering close") so
 *   the client sees the response instead of a RST.
 * - Requests must carry an IPv4-literal Host (blocks DNS rebinding); POSTs
 *   must be application/json and, if an Origin is present, same-origin (blocks
 *   cross-site form posts from other pages open in Safari).
 * - backend_sms_send() blocks the whole loop (by contract, up to 60 s).
 * - Bark push (push.c) sees every backend event right after the SSE clients
 *   do; its curl child is polled here (push_fd + the 1 s tick), never waited
 *   for. /api/push/test only starts a push; the page polls GET /api/push. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "backend.h"
#include "jparse.h"
#include "push.h"
#include "sbuf.h"
#include "gen/web_assets.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MAX_CONNS        24
#define MAX_SSE          4
#define MAX_HDR          8192
#define MAX_BODY         16384
#define MAX_TARGET       1024
#define SSE_MAX_PENDING  (64 * 1024)
#define REQ_TIMEOUT_MS   15000
#define WRITE_TIMEOUT_MS 30000
#define LINGER_MS        2000
#define LINGER_MAX_BYTES (256 * 1024)
#define PING_MS          15000
#define BIND_RETRY_MS    3000
#define TICK_MS          1000

/* ------------------------------------------------------------------ util */

static int g_verbose;
static volatile sig_atomic_t g_stop;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...)
{
    char line[512];
    time_t t = time(NULL) + 8 * 3600;
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = (int)strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S+08 http: ", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    ssize_t w = write(2, line, len);
    (void)w;
}

static void set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

/* ------------------------------------------------------------- connections */

enum cstate { C_READ, C_WRITE, C_SSE, C_LINGER };

typedef struct {
    char method[8];
    char target[MAX_TARGET];
    char host[64];
    char origin[128];
    char ctype[64];
    char inm[64];          /* If-None-Match */
    long clen;             /* -1 if absent */
    int  chunked;
    size_t hdr_len;        /* bytes up to and including the blank line */
} req;

typedef struct {
    int fd;
    unsigned gen;
    enum cstate st;
    sbuf in, out;
    size_t out_off;
    const unsigned char *tail;   /* zero-copy body after out (static assets) */
    size_t tail_len, tail_off;
    long long deadline;
    long long opened;
    size_t drained;
    int have_hdr;
    req r;
    char peer[24];
} conn;

static conn *g_conns[MAX_CONNS];
static unsigned g_gen;
static sbuf g_ev;                /* scratch for formatting SSE events */

static void conn_close(int slot, const char *why)
{
    conn *c = g_conns[slot];
    if (!c) return;
    if (c->st == C_SSE) logf_("sse %s closed (%s)", c->peer, why);
    else if (g_verbose) logf_("conn %s closed (%s)", c->peer, why);
    close(c->fd);
    sbuf_free(&c->in);
    sbuf_free(&c->out);
    free(c);
    g_conns[slot] = NULL;
}

static size_t pending(const conn *c)
{
    return (c->out.len - c->out_off) + (c->tail_len - c->tail_off);
}

/* Write as much as the socket takes. Returns -1 if the connection was closed. */
static int conn_flush(int slot)
{
    conn *c = g_conns[slot];
    while (pending(c)) {
        const void *p;
        size_t n;
        if (c->out_off < c->out.len) { p = c->out.data + c->out_off; n = c->out.len - c->out_off; }
        else { p = c->tail + c->tail_off; n = c->tail_len - c->tail_off; }
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        if (w > 0) {
            if (c->out_off < c->out.len) c->out_off += (size_t)w;
            else c->tail_off += (size_t)w;
            c->deadline = now_ms() + WRITE_TIMEOUT_MS;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        conn_close(slot, w < 0 ? strerror(errno) : "write 0");
        return -1;
    }
    /* everything sent */
    if (c->out.cap > 16384) sbuf_free(&c->out); else sbuf_reset(&c->out);
    c->out_off = 0;
    c->tail = NULL;
    c->tail_len = c->tail_off = 0;
    if (c->st == C_WRITE) {
        shutdown(c->fd, SHUT_WR);
        c->st = C_LINGER;
        c->deadline = now_ms() + LINGER_MS;
    }
    return 0;
}

/* ---------------------------------------------------------------- responses */

static const char *reason(int code)
{
    switch (code) {
    case 200: return "OK";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 414: return "URI Too Long";
    case 415: return "Unsupported Media Type";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return code < 400 ? "OK" : "Error";
    }
}

static int g_resp_code;   /* last response code, for the verbose access log */

static void head(conn *c, int code, const char *ctype, size_t len, const char *extra)
{
    g_resp_code = code;
    sbuf_printf(&c->out, "HTTP/1.1 %d %s\r\nServer: djagent\r\n", code, reason(code));
    if (ctype) sbuf_printf(&c->out, "Content-Type: %s\r\n", ctype);
    sbuf_printf(&c->out, "Content-Length: %lu\r\n", (unsigned long)len);
    sbuf_adds(&c->out, "X-Content-Type-Options: nosniff\r\nConnection: close\r\n");
    if (extra) sbuf_adds(&c->out, extra);
    sbuf_adds(&c->out, "\r\n");
}

static void respond_json(conn *c, int code, const sbuf *body)
{
    int head_only = !strcmp(c->r.method, "HEAD");
    head(c, code, "application/json; charset=utf-8", body->len, "Cache-Control: no-store\r\n");
    if (!head_only) sbuf_add(&c->out, body->data, body->len);
    c->st = C_WRITE;
}

static void respond_err(conn *c, int code, const char *msg, const char *extra)
{
    sbuf b = SBUF_INIT;
    sbuf_adds(&b, "{\"ok\":false,\"error\":");
    sbuf_json_str(&b, msg);
    sbuf_adds(&b, "}");
    head(c, code, "application/json; charset=utf-8", b.len, extra ? extra : "Cache-Control: no-store\r\n");
    if (strcmp(c->r.method, "HEAD")) sbuf_add(&c->out, b.data, b.len);
    sbuf_free(&b);
    c->st = C_WRITE;
}

/* ---------------------------------------------------------------- SSE */

static int sse_count(void)
{
    int n = 0;
    for (int i = 0; i < MAX_CONNS; i++)
        if (g_conns[i] && g_conns[i]->st == C_SSE) n++;
    return n;
}

static void sse_format(sbuf *b, const char *event, const char *data)
{
    sbuf_reset(b);
    if (event) sbuf_printf(b, "event: %s\n", event);
    /* one "data:" line per line of payload (JSON from sbuf_json_str has none) */
    const char *p = data;
    for (;;) {
        const char *nl = strpbrk(p, "\r\n");
        sbuf_adds(b, "data: ");
        sbuf_add(b, p, nl ? (size_t)(nl - p) : strlen(p));
        sbuf_adds(b, "\n");
        if (!nl) break;
        p = nl + 1;
        if (nl[0] == '\r' && nl[1] == '\n') p++;
    }
    sbuf_adds(b, "\n");
}

static void sse_send_slot(int slot, const char *bytes, size_t n)
{
    conn *c = g_conns[slot];
    if (!c || c->st != C_SSE) return;
    sbuf_add(&c->out, bytes, n);
    if (c->out.oom) { conn_close(slot, "out of memory"); return; }
    if (pending(c) > SSE_MAX_PENDING) { conn_close(slot, "client too slow"); return; }
    conn_flush(slot);
}

static void sse_broadcast(const char *bytes, size_t n)
{
    for (int i = 0; i < MAX_CONNS; i++)
        if (g_conns[i] && g_conns[i]->st == C_SSE) sse_send_slot(i, bytes, n);
}

static void on_emit(const char *event, const char *json, void *ctx)
{
    (void)ctx;
    if (!event || !json) return;
    if (g_verbose) logf_("event %s (%lu bytes) -> %d clients", event, (unsigned long)strlen(json), sse_count());
    sse_format(&g_ev, event, json);
    if (!g_ev.oom) sse_broadcast(g_ev.data, g_ev.len);
    if (g_ev.cap > 16384) sbuf_free(&g_ev);
    push_on_event(event, json);
}

static void sse_start(int slot)
{
    conn *c = g_conns[slot];
    /* evict the oldest SSE connection when full */
    while (sse_count() >= MAX_SSE) {
        int oldest = -1;
        for (int i = 0; i < MAX_CONNS; i++)
            if (g_conns[i] && g_conns[i]->st == C_SSE &&
                (oldest < 0 || g_conns[i]->opened < g_conns[oldest]->opened))
                oldest = i;
        if (oldest < 0) break;
        conn_close(oldest, "too many SSE clients, evicting oldest");
    }
    g_resp_code = 200;
    sbuf_adds(&c->out,
              "HTTP/1.1 200 OK\r\nServer: djagent\r\n"
              "Content-Type: text/event-stream; charset=utf-8\r\n"
              "Cache-Control: no-store\r\nX-Accel-Buffering: no\r\n"
              "X-Content-Type-Options: nosniff\r\n\r\n"
              "retry: 3000\n\n");
    sbuf st = SBUF_INIT;
    backend_status_json(&st);
    if (st.len && !st.oom) {
        sse_format(&g_ev, "status", st.data);
        sbuf_add(&c->out, g_ev.data, g_ev.len);
    }
    sbuf_free(&st);
    sbuf_free(&c->in);
    c->st = C_SSE;
    c->opened = now_ms();
    c->deadline = c->opened + WRITE_TIMEOUT_MS;
    logf_("sse %s open (%d/%d)", c->peer, sse_count(), MAX_SSE);
}

/* ------------------------------------------------------------ request parse */

static void copy_trim(char *dst, size_t cap, const char *s, size_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    if (n >= cap) n = cap - 1;
    memcpy(dst, s, n);
    dst[n] = 0;
}

/* Parse the request head in buf[0..hdr_len). Returns 0 or an HTTP error code. */
static int parse_head(const char *buf, size_t hdr_len, req *r)
{
    const char *p = buf, *end = buf + hdr_len;
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol) return 400;
    /* request line: METHOD SP target SP HTTP/x.y */
    const char *sp1 = memchr(p, ' ', (size_t)(eol - p));
    if (!sp1 || sp1 - p >= (long)sizeof r->method || sp1 == p) return 400;
    memcpy(r->method, p, (size_t)(sp1 - p));
    r->method[sp1 - p] = 0;
    const char *t = sp1 + 1;
    const char *sp2 = memchr(t, ' ', (size_t)(eol - t));
    if (!sp2 || sp2 == t) return 400;
    if (sp2 - t >= MAX_TARGET) return 414;
    memcpy(r->target, t, (size_t)(sp2 - t));
    r->target[sp2 - t] = 0;
    if (strncmp(sp2 + 1, "HTTP/1.", 7)) return 400;
    if (r->target[0] != '/') return 400;

    r->clen = -1;
    r->chunked = 0;
    r->host[0] = r->origin[0] = r->ctype[0] = r->inm[0] = 0;
    for (p = eol + 1; p < end; p = eol + 1) {
        eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) break;
        size_t n = (size_t)(eol - p);
        if (n && p[n - 1] == '\r') n--;
        if (!n) break;
        const char *colon = memchr(p, ':', n);
        if (!colon) return 400;
        size_t kn = (size_t)(colon - p);
        const char *v = colon + 1;
        size_t vn = n - kn - 1;
#define IS(k) (kn == sizeof(k) - 1 && !strncasecmp(p, k, kn))
        if (IS("Content-Length")) {
            char tmp[24];
            copy_trim(tmp, sizeof tmp, v, vn);
            char *e;
            errno = 0;
            long l = strtol(tmp, &e, 10);
            if (!tmp[0] || *e || errno || l < 0) return 400;
            if (r->clen >= 0 && r->clen != l) return 400;
            r->clen = l;
        } else if (IS("Transfer-Encoding")) {
            r->chunked = 1;
        } else if (IS("Host")) {
            copy_trim(r->host, sizeof r->host, v, vn);
        } else if (IS("Origin")) {
            copy_trim(r->origin, sizeof r->origin, v, vn);
        } else if (IS("Content-Type")) {
            copy_trim(r->ctype, sizeof r->ctype, v, vn);
        } else if (IS("If-None-Match")) {
            copy_trim(r->inm, sizeof r->inm, v, vn);
        }
#undef IS
    }
    return 0;
}

/* Host must be an IPv4 literal (optionally :port): a DNS name could be a
 * rebinding attack aimed at the SMS API from some other web page. */
static int host_ok(const char *h)
{
    char ip[32];
    const char *colon = strchr(h, ':');
    size_t n = colon ? (size_t)(colon - h) : strlen(h);
    if (!n || n >= sizeof ip) return 0;
    memcpy(ip, h, n);
    ip[n] = 0;
    struct in_addr a;
    if (inet_pton(AF_INET, ip, &a) != 1) return 0;
    if (colon) {
        const char *q = colon + 1;
        if (!*q) return 0;
        for (; *q; q++) if (*q < '0' || *q > '9') return 0;
    }
    return 1;
}

static int origin_ok(const req *r)
{
    if (!r->origin[0]) return 1;                    /* non-browser client */
    if (strncmp(r->origin, "http://", 7)) return 0;
    return !strcmp(r->origin + 7, r->host);
}

/* Look up name=<integer> in a query string. Returns 1 found, 0 absent,
 * -1 present but invalid. */
static int query_long(const char *q, const char *name, long *v)
{
    size_t nl = strlen(name);
    while (q && *q) {
        const char *amp = strchr(q, '&');
        size_t seg = amp ? (size_t)(amp - q) : strlen(q);
        if (seg > nl && !strncmp(q, name, nl) && q[nl] == '=') {
            char tmp[24];
            size_t vn = seg - nl - 1;
            if (!vn || vn >= sizeof tmp) return -1;
            memcpy(tmp, q + nl + 1, vn);
            tmp[vn] = 0;
            char *e;
            errno = 0;
            long x = strtol(tmp, &e, 10);
            if (*e || errno) return -1;
            *v = x;
            return 1;
        }
        q = amp ? amp + 1 : NULL;
    }
    return 0;
}

/* ------------------------------------------------------------ handlers */

static const web_asset *find_asset(const char *path)
{
    if (!strcmp(path, "/")) path = "/index.html";
    for (size_t i = 0; i < WEB_ASSETS_N; i++)
        if (!strcmp(web_assets[i].path, path)) return &web_assets[i];
    return NULL;
}

static void serve_static(conn *c, const char *path)
{
    const web_asset *a = find_asset(path);
    if (!a) { respond_err(c, 404, "没有这个页面", NULL); return; }
    char extra[192];
    snprintf(extra, sizeof extra, "Cache-Control: no-cache\r\nETag: %s\r\n%s", a->etag,
             a->gz ? "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n" : "");
    if (c->r.inm[0] && !strcmp(c->r.inm, a->etag)) {
        g_resp_code = 304;
        sbuf_printf(&c->out, "HTTP/1.1 304 Not Modified\r\nServer: djagent\r\n%sConnection: close\r\n\r\n", extra);
        c->st = C_WRITE;
        return;
    }
    head(c, 200, a->mime, a->len, extra);
    if (strcmp(c->r.method, "HEAD")) {
        c->tail = a->data;
        c->tail_len = a->len;
        c->tail_off = 0;
    }
    c->st = C_WRITE;
}

static int valid_number(const char *s)
{
    size_t n = strlen(s);
    if (n < 3 || n > 20) return 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '+' && i == 0) continue;
        if (s[i] < '0' || s[i] > '9') return 0;
    }
    return n > 1 || s[0] != '+';
}

static void flush_all(void)
{
    for (int i = 0; i < MAX_CONNS; i++)
        if (g_conns[i] && pending(g_conns[i])) conn_flush(i);
}

/* POST /api/push and /api/push/test (origin and content type already checked) */
static void api_push_post(conn *c, const char *path, const char *body, size_t blen)
{
    sbuf out = SBUF_INIT;
    int code;
    if (!strcmp(path, "/api/push/test")) {
        code = push_test(&out);                   /* body ignored */
        logf_("push test -> %d", code);
    } else {
        enum { E, SV, K, SM, CA, BO, N };
        jfield f[N] = {{"enabled", JF_BOOL, 0, 0, NULL, 0}, {"server", JF_STR, 0, 0, NULL, 0},
                       {"key", JF_STR, 0, 0, NULL, 0},      {"sms", JF_BOOL, 0, 0, NULL, 0},
                       {"call", JF_BOOL, 0, 0, NULL, 0},    {"body", JF_BOOL, 0, 0, NULL, 0}};
        const char *err = NULL;
        if (jfields_parse(body, blen, f, N, &err)) { respond_err(c, 400, err, NULL); return; }
#define B(i) (f[i].present && !f[i].is_null ? (int)f[i].num : -1)
        code = push_set(B(E), f[SV].str, f[K].str, B(SM), B(CA), B(BO), &out);
#undef B
        jfields_free(f, N);
    }
    if (!out.len || out.oom) respond_err(c, 500, "推送模块没有返回结果", NULL);
    else respond_json(c, code, &out);
    sbuf_free(&out);
}

static void api_post(conn *c, const char *path)
{
    const char *body = c->in.data + c->r.hdr_len;
    size_t blen = (size_t)c->r.clen;
    if (!origin_ok(&c->r)) { respond_err(c, 403, "不允许跨站请求", NULL); return; }
    if (strncasecmp(c->r.ctype, "application/json", 16)) {
        respond_err(c, 415, "请求体必须是 application/json", NULL);
        return;
    }
    if (!strncmp(path, "/api/push", 9)) { api_push_post(c, path, body, blen); return; }
    jreq jr;
    const char *err = NULL;
    if (jreq_parse(body, blen, &jr, &err)) { respond_err(c, 400, err, NULL); return; }
    sbuf out = SBUF_INIT;
    int code;
    if (!strcmp(path, "/api/sms/send")) {
        if (!jr.to || !jr.body) { respond_err(c, 400, "缺少 to 或 body", NULL); goto done; }
        if (!valid_number(jr.to)) { respond_err(c, 400, "号码只能包含开头的 + 和数字，长度 3–20", NULL); goto done; }
        size_t chars = utf8_count(jr.body);
        if (chars < 1 || chars > 1000) { respond_err(c, 400, "正文长度要在 1–1000 个字符之间", NULL); goto done; }
        flush_all();   /* push out whatever is queued before we block */
        long long t0 = now_ms();
        code = backend_sms_send(jr.to, jr.body, &out);
        logf_("send to %s (%lu chars) -> %d in %lld ms", jr.to, (unsigned long)chars, code, now_ms() - t0);
    } else {
        if (jr.n_ids < 0) { respond_err(c, 400, "缺少 ids", NULL); goto done; }
        if (jr.n_ids == 0) { respond_err(c, 400, "ids 不能为空", NULL); goto done; }
        code = backend_sms_delete(jr.ids, jr.n_ids, &out);
        logf_("delete %d ids -> %d", jr.n_ids, code);
    }
    if (!out.len || out.oom) respond_err(c, 500, "后端没有返回结果", NULL);
    else respond_json(c, code, &out);
done:
    sbuf_free(&out);
    jreq_free(&jr);
}

static void dispatch(int slot)
{
    conn *c = g_conns[slot];
    req *r = &c->r;
    if (!host_ok(r->host)) { respond_err(c, 403, "Host 必须是 IP 地址", NULL); return; }

    char *q = strchr(r->target, '?');
    if (q) *q++ = 0;
    const char *path = r->target;
    int is_get = !strcmp(r->method, "GET") || !strcmp(r->method, "HEAD");
    int is_post = !strcmp(r->method, "POST");

    if (strncmp(path, "/api/", 5)) {
        if (!is_get) { respond_err(c, 405, "只支持 GET", "Allow: GET, HEAD\r\nCache-Control: no-store\r\n"); return; }
        serve_static(c, path);
        return;
    }
    if (!strcmp(path, "/api/sms/send") || !strcmp(path, "/api/sms/delete") || !strcmp(path, "/api/push/test")) {
        if (!is_post) { respond_err(c, 405, "只支持 POST", "Allow: POST\r\nCache-Control: no-store\r\n"); return; }
        api_post(c, path);
        return;
    }
    if (!strcmp(path, "/api/push")) {
        if (is_post) { api_post(c, path); return; }
        if (!is_get) { respond_err(c, 405, "只支持 GET、POST", "Allow: GET, HEAD, POST\r\nCache-Control: no-store\r\n"); return; }
        sbuf out = SBUF_INIT;
        int code = push_get_json(&out);
        if (!out.len || out.oom) respond_err(c, 500, "推送模块没有返回结果", NULL);
        else respond_json(c, code, &out);
        sbuf_free(&out);
        return;
    }
    int list_sms = !strcmp(path, "/api/sms"), list_calls = !strcmp(path, "/api/calls");
    int status = !strcmp(path, "/api/status"), events = !strcmp(path, "/api/events");
    if (!list_sms && !list_calls && !status && !events) { respond_err(c, 404, "没有这个接口", NULL); return; }
    if (!is_get) { respond_err(c, 405, "只支持 GET", "Allow: GET, HEAD\r\nCache-Control: no-store\r\n"); return; }

    if (events) {
        if (strcmp(r->method, "GET")) { respond_err(c, 405, "只支持 GET", "Allow: GET\r\n"); return; }
        sse_start(slot);
        return;
    }
    sbuf out = SBUF_INIT;
    if (status) {
        backend_status_json(&out);
    } else {
        long since = 0, limit = 500;
        int rs = query_long(q, "since", &since), rl = query_long(q, "limit", &limit);
        if (rs < 0) { respond_err(c, 400, "since 必须是整数", NULL); return; }
        if (rl < 0) { respond_err(c, 400, "limit 必须是整数", NULL); return; }
        if (since < 0) since = 0;
        if (limit < 1) limit = 1;
        if (limit > 2000) limit = 2000;
        if (list_sms) backend_sms_list_json(&out, since, (int)limit);
        else backend_calls_json(&out, since, (int)limit);
    }
    if (!out.len || out.oom) respond_err(c, 500, "后端没有返回结果", NULL);
    else respond_json(c, 200, &out);
    sbuf_free(&out);
}

/* Called after new input arrived on a C_READ connection. May leave the
 * connection in C_READ (need more bytes) or move it to C_WRITE / C_SSE. */
static void try_request(int slot)
{
    conn *c = g_conns[slot];
    if (!c->have_hdr) {
        const char *e = NULL;
        size_t lim = c->in.len < MAX_HDR ? c->in.len : MAX_HDR;
        for (size_t i = 3; i < lim; i++)
            if (c->in.data[i] == '\n' && c->in.data[i - 1] == '\r' &&
                c->in.data[i - 2] == '\n' && c->in.data[i - 3] == '\r') { e = c->in.data + i + 1; break; }
        if (!e) {
            if (c->in.len >= MAX_HDR) { strcpy(c->r.method, "GET"); respond_err(c, 431, "请求头太大", NULL); }
            return;
        }
        c->r.hdr_len = (size_t)(e - c->in.data);
        int rc = parse_head(c->in.data, c->r.hdr_len, &c->r);
        if (rc) {
            if (!c->r.method[0]) strcpy(c->r.method, "GET");
            if (!c->r.target[0]) strcpy(c->r.target, "?");
            respond_err(c, rc, rc == 414 ? "地址太长" : "请求格式错误", NULL);
            return;
        }
        c->have_hdr = 1;
        if (c->r.chunked) { respond_err(c, 501, "不支持分块传输的请求体", NULL); return; }
        if (c->r.clen > MAX_BODY) { respond_err(c, 413, "请求体超过 16 KB", NULL); return; }
        if (c->r.clen < 0) {
            if (!strcmp(c->r.method, "POST")) { respond_err(c, 411, "缺少 Content-Length", NULL); return; }
            c->r.clen = 0;
        }
    }
    if (c->in.len < c->r.hdr_len + (size_t)c->r.clen) return;   /* need more body */
    dispatch(slot);
}

static void on_readable(int slot)
{
    conn *c = g_conns[slot];
    char buf[4096];
    for (;;) {
        ssize_t n = recv(c->fd, buf, sizeof buf, 0);
        if (n > 0) {
            if (c->st == C_READ) {
                sbuf_add(&c->in, buf, (size_t)n);
                if (c->in.oom) { conn_close(slot, "out of memory"); return; }
                long long t0 = now_ms();
                try_request(slot);
                c = g_conns[slot];
                if (!c) return;
                if (c->st != C_READ) {
                    if (g_verbose && c->st != C_SSE)
                        logf_("%s %s %s -> %d (%lu bytes, %lld ms)", c->peer, c->r.method, c->r.target,
                              g_resp_code, (unsigned long)pending(c), now_ms() - t0);
                    if (c->st == C_WRITE) {
                        sbuf_free(&c->in);
                        c->deadline = now_ms() + WRITE_TIMEOUT_MS;
                    }
                    if (conn_flush(slot) < 0) return;
                }
            } else if (c->st == C_LINGER) {
                c->drained += (size_t)n;
                if (c->drained > LINGER_MAX_BYTES) { conn_close(slot, "linger limit"); return; }
            }
            /* C_SSE / C_WRITE: extra input is ignored */
            if ((size_t)n < sizeof buf) return;
            continue;
        }
        if (n == 0) {
            conn_close(slot, c->st == C_LINGER ? "done" : "peer closed");
            return;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
        conn_close(slot, strerror(errno));
        return;
    }
}

/* ------------------------------------------------------------ listen / accept */

static struct sockaddr_in g_addr;
static char g_addr_str[32];

static int try_bind(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { logf_("socket: %s", strerror(errno)); return -1; }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&g_addr, sizeof g_addr) < 0 || listen(fd, 16) < 0) {
        logf_("bind %s failed: %s (retry in %d s)", g_addr_str, strerror(errno), BIND_RETRY_MS / 1000);
        close(fd);
        return -1;
    }
    set_nonblock(fd);
    logf_("listening on http://%s/", g_addr_str);
    return fd;
}

static void on_accept(int lfd)
{
    for (;;) {
        struct sockaddr_in sa;
        socklen_t sl = sizeof sa;
        int fd = accept(lfd, (struct sockaddr *)&sa, &sl);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) logf_("accept: %s", strerror(errno));
            return;
        }
        int slot = -1;
        for (int i = 0; i < MAX_CONNS; i++) if (!g_conns[i]) { slot = i; break; }
        if (slot < 0) {
            /* full: evict the oldest connection that has not sent anything yet
             * (Safari opens speculative connections), else refuse */
            int victim = -1;
            for (int i = 0; i < MAX_CONNS; i++)
                if (g_conns[i]->st == C_READ && g_conns[i]->in.len == 0 &&
                    (victim < 0 || g_conns[i]->opened < g_conns[victim]->opened))
                    victim = i;
            if (victim < 0) { logf_("too many connections, refusing"); close(fd); continue; }
            conn_close(victim, "evicted idle");
            slot = victim;
        }
        conn *c = calloc(1, sizeof *c);
        if (!c) { close(fd); continue; }
        set_nonblock(fd);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
        c->fd = fd;
        c->gen = ++g_gen;
        c->st = C_READ;
        c->opened = now_ms();
        c->deadline = c->opened + REQ_TIMEOUT_MS;
        inet_ntop(AF_INET, &sa.sin_addr, c->peer, sizeof c->peer);
        g_conns[slot] = c;
    }
}

/* ------------------------------------------------------------------ main */

static void on_signal(int sig) { (void)sig; g_stop = 1; }

static int parse_listen(const char *s)
{
    char ip[32];
    const char *colon = strrchr(s, ':');
    if (!colon || (size_t)(colon - s) >= sizeof ip) return -1;
    memcpy(ip, s, (size_t)(colon - s));
    ip[colon - s] = 0;
    char *e;
    long port = strtol(colon + 1, &e, 10);
    if (*e || port < 1 || port > 65535) return -1;
    memset(&g_addr, 0, sizeof g_addr);
    g_addr.sin_family = AF_INET;
    g_addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &g_addr.sin_addr) != 1) return -1;
    snprintf(g_addr_str, sizeof g_addr_str, "%s:%ld", ip, port);
    return 0;
}

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s [-l 192.168.225.1:80] [-d /tmp/djagent] [-v]\n", argv0);
}

int main(int argc, char **argv)
{
    const char *listen_s = "192.168.225.1:80", *dir = "/tmp/djagent";
    int opt;
    while ((opt = getopt(argc, argv, "l:d:vh")) != -1) {
        switch (opt) {
        case 'l': listen_s = optarg; break;
        case 'd': dir = optarg; break;
        case 'v': g_verbose = 1; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 64;
        }
    }
    if (parse_listen(listen_s)) { fprintf(stderr, "bad -l address: %s\n", listen_s); return 64; }

#ifdef __GLIBC__
    /* Keep RSS low: one malloc arena even with backend threads, and give big
     * response buffers back to the kernel instead of growing the heap. */
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_signal;     /* no SA_RESTART: poll() returns EINTR */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    size_t web_bytes = 0;
    for (size_t i = 0; i < WEB_ASSETS_N; i++) web_bytes += web_assets[i].len;
    logf_("djagent http starting: listen %s, data dir %s, %lu embedded files (%lu bytes)",
          g_addr_str, dir, (unsigned long)WEB_ASSETS_N, (unsigned long)web_bytes);

    /* the data dir holds the store and push.json; any backend may rely on it */
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) logf_("mkdir %s: %s", dir, strerror(errno));
    if (backend_init(dir) != 0) { logf_("backend_init failed, exiting"); return 1; }
    {
        /* tapping a push opens the web UI: http://<listen address>/ */
        char web_url[48];
        unsigned port = ntohs(g_addr.sin_port);
        char ip[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &g_addr.sin_addr, ip, sizeof ip);
        if (port == 80) snprintf(web_url, sizeof web_url, "http://%s/", ip);
        else snprintf(web_url, sizeof web_url, "http://%s:%u/", ip, port);
        push_init(dir, web_url);
        backend_set_status_extra(push_status_json);
    }

    int lfd = -1;
    long long now = now_ms(), next_bind = now, last_tick = now, next_ping = now + PING_MS;
    struct pollfd pfd[MAX_CONNS + 3];
    int slot_of[MAX_CONNS + 3];
    unsigned gen_of[MAX_CONNS + 3];

    while (!g_stop) {
        now = now_ms();
        if (lfd < 0 && now >= next_bind) {
            lfd = try_bind();
            next_bind = now + BIND_RETRY_MS;
        }
        if (now - last_tick >= TICK_MS) {
            last_tick = now;
            backend_poll(on_emit, NULL);
            push_poll();
            now = now_ms();
        } else if (push_wait_ms() >= 0) {
            push_poll();                 /* curl closed stdout: reap it now, not next tick */
        }
        if (now >= next_ping) {
            next_ping = now + PING_MS;
            sse_broadcast(": ping\n\n", 8);
        }
        for (int i = 0; i < MAX_CONNS; i++) {
            conn *c = g_conns[i];
            if (!c || now < c->deadline) continue;
            if (c->st == C_SSE) {
                if (pending(c)) conn_close(i, "write stalled");
                else c->deadline = now + WRITE_TIMEOUT_MS;
            } else {
                conn_close(i, c->st == C_READ ? "request timeout" :
                              c->st == C_WRITE ? "write stalled" : "linger done");
            }
        }

        int n = 0;
        if (lfd >= 0) { pfd[n].fd = lfd; pfd[n].events = POLLIN; slot_of[n] = -1; n++; }
        int bfd = backend_event_fd();
        if (bfd >= 0) { pfd[n].fd = bfd; pfd[n].events = POLLIN; slot_of[n] = -2; n++; }
        int pushfd = push_fd();
        if (pushfd >= 0) { pfd[n].fd = pushfd; pfd[n].events = POLLIN; slot_of[n] = -3; n++; }
        for (int i = 0; i < MAX_CONNS; i++) {
            conn *c = g_conns[i];
            if (!c) continue;
            pfd[n].fd = c->fd;
            pfd[n].events = POLLIN | (pending(c) ? POLLOUT : 0);
            slot_of[n] = i;
            gen_of[n] = c->gen;
            n++;
        }
        long long wait = TICK_MS - (now - last_tick);
        if (next_ping - now < wait) wait = next_ping - now;
        if (lfd < 0 && next_bind - now < wait) wait = next_bind - now;
        int pw = push_wait_ms();
        if (pw >= 0 && pw < wait) wait = pw;
        if (wait < 0) wait = 0;

        int rc = poll(pfd, (nfds_t)n, (int)wait);
        if (rc < 0) {
            if (errno == EINTR) continue;
            logf_("poll: %s", strerror(errno));
            break;
        }
        if (rc == 0) continue;
        for (int k = 0; k < n; k++) {
            short re = pfd[k].revents;
            if (!re) continue;
            if (slot_of[k] == -2) {
                backend_poll(on_emit, NULL);
                push_poll();
            } else if (slot_of[k] == -3) {
                push_poll();
            } else if (slot_of[k] >= 0) {
                int s = slot_of[k];
                if (!g_conns[s] || g_conns[s]->gen != gen_of[k]) continue;   /* closed meanwhile */
                if (re & POLLOUT) { if (conn_flush(s) < 0) continue; }
                if (re & (POLLIN | POLLHUP | POLLERR)) on_readable(s);
            }
        }
        if (lfd >= 0 && (pfd[0].revents & POLLIN)) on_accept(lfd);
    }

    logf_("shutting down");
    for (int i = 0; i < MAX_CONNS; i++) conn_close(i, "shutdown");
    if (lfd >= 0) close(lfd);
    push_shutdown();
    backend_shutdown();
    sbuf_free(&g_ev);
    logf_("bye");
    return 0;
}
