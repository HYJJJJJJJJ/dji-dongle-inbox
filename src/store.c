/* store.c — see store.h. */
#define _GNU_SOURCE
#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "blog.h"

#define SEEN_DELETED_MAX 4096   /* hashes of deleted messages kept in state.json */
#define PEND_MAX_GROUPS  32

static char g_dir[256];
static char g_p_sms[300], g_p_calls[300], g_p_state[300];
static int  g_fd_sms = -1, g_fd_calls = -1;
static long g_next_sms = 1, g_next_call = 1;
static unsigned g_ref;

static st_sms  **g_sms;   static int g_nsms, g_capsms;
static st_call **g_call;  static int g_ncall, g_capcall;

/* --------------------------------------------------------- hash set */

static uint64_t *g_set; static size_t g_setcap, g_setn;
static uint64_t *g_del; static int g_ndel;     /* seen hashes of deleted messages (FIFO) */

static int set_has(uint64_t h)
{
    if (!g_setcap) return 0;
    if (!h) h = 1;
    for (size_t i = (size_t)(h % g_setcap);; i = (i + 1) % g_setcap) {
        if (g_set[i] == h) return 1;
        if (!g_set[i]) return 0;
    }
}

static void set_add(uint64_t h)
{
    if (!h) h = 1;
    if ((g_setn + 1) * 10 >= g_setcap * 7) {
        size_t ncap = g_setcap ? g_setcap * 2 : 1024;
        uint64_t *n = calloc(ncap, sizeof *n);
        if (!n) return;
        for (size_t i = 0; i < g_setcap; i++) {
            uint64_t v = g_set[i];
            if (!v) continue;
            size_t j = (size_t)(v % ncap);
            while (n[j]) j = (j + 1) % ncap;
            n[j] = v;
        }
        free(g_set);
        g_set = n;
        g_setcap = ncap;
    }
    size_t i = (size_t)(h % g_setcap);
    while (g_set[i]) {
        if (g_set[i] == h) return;
        i = (i + 1) % g_setcap;
    }
    g_set[i] = h;
    g_setn++;
}

int store_seen(uint64_t h) { return set_has(h); }

static void del_add(uint64_t h)
{
    if (!g_del) { g_del = calloc(SEEN_DELETED_MAX, sizeof *g_del); if (!g_del) return; }
    if (g_ndel == SEEN_DELETED_MAX) {
        memmove(g_del, g_del + 1, (SEEN_DELETED_MAX - 1) * sizeof *g_del);
        g_ndel--;
    }
    g_del[g_ndel++] = h;
}

/* --------------------------------------------------------- tiny JSON reader
 * Only reads what this file writes: one flat object per line whose values are
 * strings, numbers, true/false/null or arrays of strings. */

typedef struct { const char *k; size_t kl; char type; const char *v; size_t vl; } jfield;

static const char *skip_ws(const char *p, const char *e)
{
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static const char *scan_str(const char *p, const char *e)   /* p after '"'; returns the closing quote */
{
    while (p < e && *p != '"') p += (*p == '\\' && p + 1 < e) ? 2 : 1;
    return p < e ? p : NULL;
}

static int jparse_line(const char *s, size_t n, jfield *f, int maxf)
{
    const char *p = s, *e = s + n;
    int nf = 0;
    p = skip_ws(p, e);
    if (p >= e || *p != '{') return -1;
    p++;
    for (;;) {
        p = skip_ws(p, e);
        if (p < e && *p == '}') return nf;
        if (p >= e || *p != '"') return -1;
        const char *ks = p + 1, *ke = scan_str(ks, e);
        if (!ke) return -1;
        p = skip_ws(ke + 1, e);
        if (p >= e || *p != ':') return -1;
        p = skip_ws(p + 1, e);
        if (p >= e) return -1;
        jfield fl = {ks, (size_t)(ke - ks), 0, NULL, 0};
        if (*p == '"') {
            const char *vs = p + 1, *ve = scan_str(vs, e);
            if (!ve) return -1;
            fl.type = 's'; fl.v = vs; fl.vl = (size_t)(ve - vs);
            p = ve + 1;
        } else if (*p == '[') {
            const char *vs = p;
            int inq = 0;
            for (p++; p < e; p++) {
                if (inq) { if (*p == '\\') p++; else if (*p == '"') inq = 0; }
                else if (*p == '"') inq = 1;
                else if (*p == ']') break;
            }
            if (p >= e) return -1;
            p++;
            fl.type = 'a'; fl.v = vs; fl.vl = (size_t)(p - vs);
        } else {
            const char *vs = p;
            while (p < e && *p != ',' && *p != '}' && *p != ' ') p++;
            fl.type = 'n'; fl.v = vs; fl.vl = (size_t)(p - vs);
        }
        if (nf < maxf) f[nf++] = fl;
        p = skip_ws(p, e);
        if (p < e && *p == ',') { p++; continue; }
        if (p < e && *p == '}') return nf;
        return -1;
    }
}

static const jfield *jget(const jfield *f, int nf, const char *key)
{
    size_t kl = strlen(key);
    for (int i = 0; i < nf; i++)
        if (f[i].kl == kl && !memcmp(f[i].k, key, kl)) return &f[i];
    return NULL;
}

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void put_utf8(sbuf *b, unsigned cp)
{
    char t[4];
    if (cp < 0x80) { t[0] = (char)cp; sbuf_add(b, t, 1); }
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); sbuf_add(b, t, 2); }
    else if (cp < 0x10000) { t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                             t[2] = (char)(0x80 | (cp & 0x3F)); sbuf_add(b, t, 3); }
    else { t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
           t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); sbuf_add(b, t, 4); }
}

static unsigned rd_u4(const char *p)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) { int h = hexv(p[i]); if (h < 0) return 0xFFFD; v = v << 4 | (unsigned)h; }
    return v;
}

static char *junescape(const char *v, size_t vl)
{
    sbuf b = SBUF_INIT;
    sbuf_add(&b, "", 0);
    for (size_t i = 0; i < vl; i++) {
        char c = v[i];
        if (c != '\\' || i + 1 >= vl) { sbuf_add(&b, &c, 1); continue; }
        c = v[++i];
        switch (c) {
        case 'n': sbuf_add(&b, "\n", 1); break;
        case 'r': sbuf_add(&b, "\r", 1); break;
        case 't': sbuf_add(&b, "\t", 1); break;
        case 'b': sbuf_add(&b, "\b", 1); break;
        case 'f': sbuf_add(&b, "\f", 1); break;
        case 'u': {
            if (i + 4 >= vl) break;
            unsigned cp = rd_u4(v + i + 1);
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 < vl && v[i + 1] == '\\' && v[i + 2] == 'u') {
                unsigned lo = rd_u4(v + i + 3);
                if (lo >= 0xDC00 && lo <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 6; }
            }
            if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
            if (cp) put_utf8(&b, cp);
            break;
        }
        default: sbuf_add(&b, &c, 1); break;   /* \" \\ \/ */
        }
    }
    if (b.oom) { sbuf_free(&b); return NULL; }
    return b.data;
}

static char *jstr(const jfield *f)          /* NULL for null/missing */
{
    if (!f || f->type != 's') return NULL;
    return junescape(f->v, f->vl);
}

static long long jnum(const jfield *f, long long dflt)
{
    if (!f || f->type != 'n' || !f->vl || !strncmp(f->v, "null", 4)) return dflt;
    return strtoll(f->v, NULL, 10);
}

static int jbool(const jfield *f) { return f && f->type == 'n' && f->vl == 4 && !strncmp(f->v, "true", 4); }

/* iterate the string items of an array field */
static int jarr_next(const char **pp, const char *end, const char **s, size_t *sl)
{
    const char *p = *pp;
    while (p < end && *p != '"') p++;
    if (p >= end) return 0;
    const char *ve = scan_str(p + 1, end);
    if (!ve) return 0;
    *s = p + 1;
    *sl = (size_t)(ve - p - 1);
    *pp = ve + 1;
    return 1;
}

static uint64_t parse_h16(const char *s, size_t n)
{
    uint64_t v = 0;
    if (n != 16) return 0;
    for (size_t i = 0; i < n; i++) { int h = hexv(s[i]); if (h < 0) return 0; v = v << 4 | (uint64_t)h; }
    return v;
}

static void for_each_hash(const jfield *fh, void (*fn)(uint64_t))
{
    if (!fh || fh->type != 'a') return;
    const char *p = fh->v, *e = fh->v + fh->vl, *s;
    size_t sl;
    while (jarr_next(&p, e, &s, &sl)) {
        uint64_t h = parse_h16(s, sl);
        if (h) fn(h);
    }
}

/* --------------------------------------------------------- file helpers */

static int write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int append_line(int *fd, const char *path, sbuf *line)
{
    if (line->oom) { blog("store: out of memory building a line for %s", path); return -1; }
    if (*fd < 0) {
        *fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
        if (*fd < 0) { blog("store: open %s: %s", path, strerror(errno)); return -1; }
    }
    sbuf_add(line, "\n", 1);
    if (write_all(*fd, line->data, line->len) || fsync(*fd)) {
        blog("store: write %s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

static void fsync_dir(void)
{
    int d = open(g_dir, O_RDONLY | O_CLOEXEC);
    if (d >= 0) { fsync(d); close(d); }
}

static int replace_file(const char *path, const char *data, size_t n)
{
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { blog("store: open %s: %s", tmp, strerror(errno)); return -1; }
    if (write_all(fd, data, n) || fsync(fd)) {
        blog("store: write %s: %s", tmp, strerror(errno));
        close(fd); unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path)) { blog("store: rename %s: %s", tmp, strerror(errno)); unlink(tmp); return -1; }
    fsync_dir();
    return 0;
}

static void save_state(void)
{
    sbuf b = SBUF_INIT;
    sbuf_printf(&b, "{\"next_sms_id\":%ld,\"next_call_id\":%ld,\"ref\":%u,\"seen\":[",
                g_next_sms, g_next_call, g_ref & 0xFF);
    for (int i = 0; i < g_ndel; i++) sbuf_printf(&b, "%s\"%016llx\"", i ? "," : "", (unsigned long long)g_del[i]);
    sbuf_adds(&b, "]}\n");
    if (!b.oom) replace_file(g_p_state, b.data, b.len);
    sbuf_free(&b);
}

static int mkdir_p(const char *path)
{
    char t[256];
    snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(t, 0755) && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(t, 0755) && errno != EEXIST) return -1;
    return 0;
}

/* --------------------------------------------------------- records */

static const char *status_name(int st)
{
    switch (st) {
    case ST_SENDING: return "sending";
    case ST_SENT:    return "sent";
    case ST_FAILED:  return "failed";
    case ST_PARTIAL: return "partial";
    default:         return "received";
    }
}

static int status_from(const char *s, size_t n)
{
    static const char *names[] = {"received", "sending", "sent", "failed", "partial"};
    for (int i = 0; i < 5; i++) if (strlen(names[i]) == n && !memcmp(names[i], s, n)) return i;
    return ST_RECEIVED;
}

static void sms_free(st_sms *m) { if (m) { free(m->peer); free(m->body); free(m); } }
static void call_free(st_call *c) { if (c) { free(c->number); free(c); } }

static int sms_index(long id)
{
    int lo = 0, hi = g_nsms - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_sms[mid]->id == id) return mid;
        if (g_sms[mid]->id < id) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

static int call_index(long id)
{
    int lo = 0, hi = g_ncall - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_call[mid]->id == id) return mid;
        if (g_call[mid]->id < id) lo = mid + 1; else hi = mid - 1;
    }
    return -1;
}

/* insert keeping ascending id order (normally at the end); evict oldest */
static int sms_insert(st_sms *m)
{
    if (g_nsms == g_capsms) {
        int cap = g_capsms ? g_capsms * 2 : 64;
        if (cap > STORE_MEM_MAX + 1) cap = STORE_MEM_MAX + 1;
        st_sms **p = realloc(g_sms, (size_t)cap * sizeof *p);
        if (!p) return -1;
        g_sms = p; g_capsms = cap;
    }
    int pos = g_nsms;
    while (pos > 0 && g_sms[pos - 1]->id > m->id) pos--;
    memmove(g_sms + pos + 1, g_sms + pos, (size_t)(g_nsms - pos) * sizeof *g_sms);
    g_sms[pos] = m;
    g_nsms++;
    if (g_nsms > STORE_MEM_MAX) {
        sms_free(g_sms[0]);
        memmove(g_sms, g_sms + 1, (size_t)(g_nsms - 1) * sizeof *g_sms);
        g_nsms--;
    }
    return 0;
}

static int call_insert(st_call *c)
{
    if (g_ncall == g_capcall) {
        int cap = g_capcall ? g_capcall * 2 : 32;
        if (cap > STORE_MEM_MAX + 1) cap = STORE_MEM_MAX + 1;
        st_call **p = realloc(g_call, (size_t)cap * sizeof *p);
        if (!p) return -1;
        g_call = p; g_capcall = cap;
    }
    int pos = g_ncall;
    while (pos > 0 && g_call[pos - 1]->id > c->id) pos--;
    memmove(g_call + pos + 1, g_call + pos, (size_t)(g_ncall - pos) * sizeof *g_call);
    g_call[pos] = c;
    g_ncall++;
    if (g_ncall > STORE_MEM_MAX) {
        call_free(g_call[0]);
        memmove(g_call, g_call + 1, (size_t)(g_ncall - 1) * sizeof *g_call);
        g_ncall--;
    }
    return 0;
}

static void sms_line(sbuf *b, const st_sms *m, const uint64_t *h, int nh, const char *const *pdu, int npdu)
{
    sbuf_printf(b, "{\"id\":%ld,\"peer\":", m->id);
    sbuf_json_str(b, m->peer);
    sbuf_printf(b, ",\"dir\":\"%s\",\"ts\":%lld,\"body\":", m->out ? "out" : "in", m->ts);
    sbuf_json_str(b, m->body);
    sbuf_printf(b, ",\"parts\":%d,\"status\":\"%s\"", m->parts, status_name(m->status));
    if (nh > 0) {
        sbuf_adds(b, ",\"h\":[");
        for (int i = 0; i < nh; i++) sbuf_printf(b, "%s\"%016llx\"", i ? "," : "", (unsigned long long)h[i]);
        sbuf_adds(b, "]");
    }
    if (npdu > 0) {
        sbuf_adds(b, ",\"pdu\":[");
        for (int i = 0; i < npdu; i++) { if (i) sbuf_adds(b, ","); sbuf_json_str(b, pdu[i] ? pdu[i] : ""); }
        sbuf_adds(b, "]");
    }
    sbuf_adds(b, "}");
}

static void call_line(sbuf *b, const st_call *c)
{
    sbuf_printf(b, "{\"id\":%ld,\"number\":", c->id);
    sbuf_json_str(b, c->number);
    sbuf_printf(b, ",\"dir\":\"in\",\"start\":%lld,\"end\":", c->start);
    if (c->end > 0) sbuf_printf(b, "%lld", c->end); else sbuf_adds(b, "null");
    sbuf_printf(b, ",\"answered\":%s}", c->answered ? "true" : "false");
}

/* --------------------------------------------------------- load */

static void load_state(void)
{
    FILE *f = fopen(g_p_state, "r");
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    sbuf all = SBUF_INIT;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) sbuf_add(&all, line, (size_t)n);
    free(line);
    fclose(f);
    jfield fl[8];
    int nf = all.len ? jparse_line(all.data, all.len, fl, 8) : -1;
    if (nf < 0) { blog("store: %s unreadable, ignored", g_p_state); sbuf_free(&all); return; }
    g_next_sms = (long)jnum(jget(fl, nf, "next_sms_id"), 1);
    g_next_call = (long)jnum(jget(fl, nf, "next_call_id"), 1);
    g_ref = (unsigned)jnum(jget(fl, nf, "ref"), 0);
    const jfield *fs = jget(fl, nf, "seen");
    if (fs && fs->type == 'a') {
        const char *p = fs->v, *e = fs->v + fs->vl, *s;
        size_t sl;
        while (jarr_next(&p, e, &s, &sl)) {
            uint64_t h = parse_h16(s, sl);
            if (h) { del_add(h); set_add(h); }
        }
    }
    sbuf_free(&all);
}

static void load_sms(void)
{
    FILE *f = fopen(g_p_sms, "r");
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    long lines = 0, bad = 0;
    while ((n = getline(&line, &cap, f)) > 0) {
        jfield fl[16];
        int nf = jparse_line(line, (size_t)n, fl, 16);
        long id = nf > 0 ? (long)jnum(jget(fl, nf, "id"), 0) : 0;
        if (id <= 0) { bad++; continue; }
        lines++;
        for_each_hash(jget(fl, nf, "h"), set_add);
        if (id >= g_next_sms) g_next_sms = id + 1;
        int idx = sms_index(id);
        if (idx < 0 && g_nsms == STORE_MEM_MAX && id < g_sms[0]->id) continue;   /* older than kept window */
        st_sms *m = calloc(1, sizeof *m);
        if (!m) break;
        m->id = id;
        m->peer = jstr(jget(fl, nf, "peer"));
        m->body = jstr(jget(fl, nf, "body"));
        if (!m->body) m->body = strdup("");
        m->ts = jnum(jget(fl, nf, "ts"), 0);
        m->parts = (int)jnum(jget(fl, nf, "parts"), 1);
        const jfield *fd = jget(fl, nf, "dir");
        m->out = fd && fd->type == 's' && fd->vl == 3 && !memcmp(fd->v, "out", 3);
        const jfield *fs = jget(fl, nf, "status");
        m->status = fs && fs->type == 's' ? status_from(fs->v, fs->vl) : ST_RECEIVED;
        if (idx >= 0) { sms_free(g_sms[idx]); g_sms[idx] = m; }    /* later line wins */
        else if (sms_insert(m)) { sms_free(m); break; }
    }
    free(line);
    fclose(f);
    if (bad) blog("store: %s: %ld unparsable lines skipped", g_p_sms, bad);
    (void)lines;
}

static void load_calls(void)
{
    FILE *f = fopen(g_p_calls, "r");
    if (!f) return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, f)) > 0) {
        jfield fl[12];
        int nf = jparse_line(line, (size_t)n, fl, 12);
        long id = nf > 0 ? (long)jnum(jget(fl, nf, "id"), 0) : 0;
        if (id <= 0) continue;
        if (id >= g_next_call) g_next_call = id + 1;
        int idx = call_index(id);
        if (idx < 0 && g_ncall == STORE_MEM_MAX && id < g_call[0]->id) continue;
        st_call *c = calloc(1, sizeof *c);
        if (!c) break;
        c->id = id;
        c->number = jstr(jget(fl, nf, "number"));
        c->start = jnum(jget(fl, nf, "start"), 0);
        c->end = jnum(jget(fl, nf, "end"), 0);
        c->answered = jbool(jget(fl, nf, "answered"));
        if (idx >= 0) { call_free(g_call[idx]); g_call[idx] = c; }
        else if (call_insert(c)) { call_free(c); break; }
    }
    free(line);
    fclose(f);
}

int store_open(const char *dir)
{
    snprintf(g_dir, sizeof g_dir, "%s", dir && *dir ? dir : "/tmp/djagent");
    if (mkdir_p(g_dir)) { blog("store: mkdir %s: %s", g_dir, strerror(errno)); return -1; }
    snprintf(g_p_sms, sizeof g_p_sms, "%s/sms.jsonl", g_dir);
    snprintf(g_p_calls, sizeof g_p_calls, "%s/calls.jsonl", g_dir);
    snprintf(g_p_state, sizeof g_p_state, "%s/state.json", g_dir);
    load_state();
    load_sms();
    load_calls();
    /* probe that the directory is writable now rather than on the first SMS */
    g_fd_sms = open(g_p_sms, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    g_fd_calls = open(g_p_calls, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (g_fd_sms < 0 || g_fd_calls < 0) { blog("store: cannot write in %s: %s", g_dir, strerror(errno)); return -1; }
    blog("store: %s: %d sms, %d calls in memory, %zu known PDU hashes, next ids sms %ld call %ld",
         g_dir, g_nsms, g_ncall, g_setn, g_next_sms, g_next_call);
    return 0;
}

const char *store_dir(void) { return g_dir; }

/* --------------------------------------------------------- sms */

const st_sms *store_add_sms(const char *peer, int out, long long ts, const char *body, int parts,
                            int status, const uint64_t *h, int nh, const char *const *pdu_hex, int npdu)
{
    st_sms *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->id = g_next_sms++;
    m->peer = peer && *peer ? strdup(peer) : NULL;
    m->body = strdup(body ? body : "");
    m->ts = ts;
    m->parts = parts;
    m->out = out;
    m->status = status;
    if (!m->body) { sms_free(m); return NULL; }
    for (int i = 0; i < nh; i++) set_add(h[i]);
    sbuf b = SBUF_INIT;
    sms_line(&b, m, h, nh, pdu_hex, npdu);
    append_line(&g_fd_sms, g_p_sms, &b);       /* on failure the record still lives in memory */
    sbuf_free(&b);
    if (sms_insert(m)) { sms_free(m); return NULL; }
    return m;
}

int store_set_sms_status(long id, int status)
{
    int idx = sms_index(id);
    if (idx < 0) return -1;
    st_sms *m = g_sms[idx];
    m->status = status;
    sbuf b = SBUF_INIT;
    sms_line(&b, m, NULL, 0, NULL, 0);
    int rc = append_line(&g_fd_sms, g_p_sms, &b);
    sbuf_free(&b);
    return rc;
}

static int in_ids(long id, const long *ids, int n)
{
    for (int i = 0; i < n; i++) if (ids[i] == id) return i;
    return -1;
}

static void del_add_cb(uint64_t h) { del_add(h); }

int store_delete_sms(const long *ids, int n)
{
    int found = 0;
    char *hit = calloc((size_t)(n > 0 ? n : 1), 1);
    if (!hit) return 0;
    /* rewrite the file without the deleted ids, remembering their hashes */
    FILE *f = fopen(g_p_sms, "r");
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_p_sms);
    int out = f ? open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
    int ok = f && out >= 0;
    if (ok) {
        char *line = NULL;
        size_t cap = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, f)) > 0) {
            jfield fl[16];
            int nf = jparse_line(line, (size_t)len, fl, 16);
            long id = nf > 0 ? (long)jnum(jget(fl, nf, "id"), 0) : 0;
            int k = id > 0 ? in_ids(id, ids, n) : -1;
            if (k >= 0) {
                for_each_hash(jget(fl, nf, "h"), del_add_cb);
                hit[k] = 1;
                continue;
            }
            if (write_all(out, line, (size_t)len)) { ok = 0; break; }
        }
        free(line);
        if (ok && fsync(out)) ok = 0;
    }
    if (f) fclose(f);
    if (out >= 0) close(out);
    if (ok) {
        if (rename(tmp, g_p_sms)) { blog("store: rename: %s", strerror(errno)); ok = 0; unlink(tmp); }
        else {
            fsync_dir();
            if (g_fd_sms >= 0) close(g_fd_sms);
            g_fd_sms = -1;                         /* reopen the new file on next append */
        }
    } else if (out >= 0) {
        unlink(tmp);
    }
    if (!ok && f) blog("store: rewriting %s failed; deletion kept in memory only", g_p_sms);

    for (int i = 0; i < n; i++) {
        int idx = sms_index(ids[i]);
        if (idx < 0) continue;
        sms_free(g_sms[idx]);
        memmove(g_sms + idx, g_sms + idx + 1, (size_t)(g_nsms - idx - 1) * sizeof *g_sms);
        g_nsms--;
        hit[i] = 1;
    }
    for (int i = 0; i < n; i++) found += hit[i];
    free(hit);
    save_state();
    blog("store: deleted %d of %d ids", found, n);
    return found;
}

int store_sms_count(void) { return g_nsms; }
const st_sms *store_sms_at(int i) { return (i >= 0 && i < g_nsms) ? g_sms[i] : NULL; }
const st_sms *store_sms_find(long id) { int i = sms_index(id); return i >= 0 ? g_sms[i] : NULL; }

uint8_t store_next_concat_ref(void)
{
    g_ref = (g_ref + 1) & 0xFF;
    save_state();
    return (uint8_t)g_ref;
}

/* --------------------------------------------------------- calls */

const st_call *store_add_call(const char *number, long long start)
{
    st_call *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->id = g_next_call++;
    c->number = number && *number ? strdup(number) : NULL;
    c->start = start;
    sbuf b = SBUF_INIT;
    call_line(&b, c);
    append_line(&g_fd_calls, g_p_calls, &b);
    sbuf_free(&b);
    if (call_insert(c)) { call_free(c); return NULL; }
    return c;
}

int store_update_call(long id, const char *number, long long end, int answered)
{
    int idx = call_index(id);
    if (idx < 0) return -1;
    st_call *c = g_call[idx];
    if (number && *number && (!c->number || strcmp(c->number, number))) {
        char *d = strdup(number);
        if (d) { free(c->number); c->number = d; }
    }
    if (end > 0) c->end = end;
    c->answered = answered;
    sbuf b = SBUF_INIT;
    call_line(&b, c);
    int rc = append_line(&g_fd_calls, g_p_calls, &b);
    sbuf_free(&b);
    return rc;
}

int store_call_count(void) { return g_ncall; }
const st_call *store_call_at(int i) { return (i >= 0 && i < g_ncall) ? g_call[i] : NULL; }
const st_call *store_call_find(long id) { int i = call_index(id); return i >= 0 ? g_call[i] : NULL; }

/* --------------------------------------------------------- JSON */

void store_sms_json(sbuf *b, const st_sms *m)
{
    sbuf_printf(b, "{\"id\":%ld,\"peer\":", m->id);
    sbuf_json_str(b, m->peer);
    sbuf_printf(b, ",\"dir\":\"%s\",\"ts\":", m->out ? "out" : "in");
    sbuf_json_time(b, m->ts);
    sbuf_adds(b, ",\"body\":");
    sbuf_json_str(b, m->body);
    sbuf_printf(b, ",\"parts\":%d,\"status\":\"%s\"}", m->parts, status_name(m->status));
}

void store_call_json(sbuf *b, const st_call *c, const char *state)
{
    sbuf_printf(b, "{\"id\":%ld,\"number\":", c->id);
    sbuf_json_str(b, c->number);
    if (state) sbuf_printf(b, ",\"state\":\"%s\"", state);
    else sbuf_adds(b, ",\"dir\":\"in\"");
    sbuf_adds(b, ",\"start\":");
    sbuf_json_time(b, c->start);
    sbuf_adds(b, ",\"end\":");
    sbuf_json_time(b, c->end);
    if (!state) sbuf_printf(b, ",\"answered\":%s", c->answered ? "true" : "false");
    sbuf_adds(b, "}");
}

/* --------------------------------------------------------- multi-part */

typedef struct pend {
    struct pend *next;
    char     *peer;
    int       ref16;
    unsigned  ref;
    int       total, have;
    long long first_mono, ts;
    char    **text;
    char    **pdu;
    uint64_t *h;
} pend;

static pend *g_pend;
static int g_npend;

static void pend_free(pend *g)
{
    if (!g) return;
    for (int i = 0; i < g->total; i++) {
        if (g->text) free(g->text[i]);
        if (g->pdu) free(g->pdu[i]);
    }
    free(g->text); free(g->pdu); free(g->h); free(g->peer); free(g);
}

static const st_sms *pend_commit(pend *g, int status)
{
    sbuf body = SBUF_INIT;
    uint64_t hs[256];
    const char *pdus[256];
    int nh = 0;
    sbuf_add(&body, "", 0);
    for (int i = 0; i < g->total; i++) {
        if (!g->text[i]) continue;
        sbuf_adds(&body, g->text[i]);
        hs[nh] = g->h[i];
        pdus[nh] = g->pdu[i];
        nh++;
    }
    const st_sms *m = body.oom ? NULL :
        store_add_sms(g->peer, 0, g->ts, body.data, status == ST_PARTIAL ? g->have : g->total, status,
                      hs, nh, pdus, nh);
    sbuf_free(&body);
    return m;
}

static void pend_unlink(pend *g)
{
    for (pend **pp = &g_pend; *pp; pp = &(*pp)->next)
        if (*pp == g) { *pp = g->next; g_npend--; return; }
}

static int str_eq(const char *a, const char *b) { return !strcmp(a ? a : "", b ? b : ""); }

const st_sms *store_feed_part(const char *peer, long long ts, const char *text, int ref16,
                              unsigned ref, int total, int seq, uint64_t h, const char *pdu_hex,
                              long long now_mono)
{
    if (total < 2 || total > 255 || seq < 1 || seq > total) return NULL;
    pend *g = g_pend;
    for (; g; g = g->next)
        if (g->ref16 == ref16 && g->ref == ref && g->total == total && str_eq(g->peer, peer)) break;
    if (!g) {
        if (g_npend >= PEND_MAX_GROUPS) {          /* keep memory bounded: store the oldest as partial */
            pend *old = g_pend, *o;
            for (o = g_pend; o; o = o->next) if (o->first_mono < old->first_mono) old = o;
            blog("store: too many pending multi-part groups, storing the oldest as partial");
            pend_unlink(old);
            pend_commit(old, ST_PARTIAL);
            pend_free(old);
        }
        g = calloc(1, sizeof *g);
        if (!g) return NULL;
        g->peer = peer && *peer ? strdup(peer) : NULL;
        g->ref16 = ref16; g->ref = ref; g->total = total;
        g->first_mono = now_mono;
        g->text = calloc((size_t)total, sizeof *g->text);
        g->pdu = calloc((size_t)total, sizeof *g->pdu);
        g->h = calloc((size_t)total, sizeof *g->h);
        if (!g->text || !g->pdu || !g->h) { pend_free(g); return NULL; }
        g->next = g_pend;
        g_pend = g;
        g_npend++;
    }
    if (g->text[seq - 1]) return NULL;             /* duplicate segment */
    g->text[seq - 1] = strdup(text ? text : "");
    g->pdu[seq - 1] = pdu_hex ? strdup(pdu_hex) : NULL;
    g->h[seq - 1] = h;
    g->have++;
    set_add(h);
    if (seq == 1 || !g->ts || (ts && ts < g->ts && !g->text[0])) g->ts = ts;
    if (g->have < g->total) return NULL;
    pend_unlink(g);
    const st_sms *m = pend_commit(g, ST_RECEIVED);
    pend_free(g);
    return m;
}

int store_flush_partials(long long now_mono, long long max_age_s, int force, store_sms_cb cb, void *ctx)
{
    int n = 0;
    pend *g = g_pend;
    while (g) {
        pend *next = g->next;
        if (force || now_mono - g->first_mono >= max_age_s) {
            pend_unlink(g);
            blog("store: multi-part ref %u from %s: %d of %d parts after %llds, storing as partial",
                 g->ref, g->peer ? g->peer : "?", g->have, g->total, now_mono - g->first_mono);
            const st_sms *m = pend_commit(g, ST_PARTIAL);
            if (m && cb) cb(m, ctx);
            if (m) n++;
            pend_free(g);
        }
        g = next;
    }
    return n;
}

int store_pending_groups(void) { return g_npend; }

void store_close(void)
{
    store_flush_partials(0, 0, 1, NULL, NULL);
    if (g_dir[0]) save_state();
    for (int i = 0; i < g_nsms; i++) sms_free(g_sms[i]);
    for (int i = 0; i < g_ncall; i++) call_free(g_call[i]);
    free(g_sms); free(g_call);
    g_sms = NULL; g_call = NULL;
    g_nsms = g_capsms = g_ncall = g_capcall = 0;
    free(g_set); g_set = NULL; g_setcap = g_setn = 0;
    free(g_del); g_del = NULL; g_ndel = 0;
    if (g_fd_sms >= 0) close(g_fd_sms);
    if (g_fd_calls >= 0) close(g_fd_calls);
    g_fd_sms = g_fd_calls = -1;
    g_next_sms = g_next_call = 1;
    g_ref = 0;
}
