/* qmi_link.c — see qmi_link.h. */
#define _GNU_SOURCE
#include "qmi_link.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "blog.h"

/* ---- QCCI ABI (old qmi_client_* names; verified exported on the module) */
typedef struct qmi_client_struct *qmi_client_type;
typedef struct qmi_idl_service_object *qmi_idl_service_object_type;
typedef void (*qcci_ind_cb)(qmi_client_type, unsigned int, void *, unsigned int, void *);
typedef void (*qcci_err_cb)(qmi_client_type, int, void *);
typedef int (*init_instance_fn)(qmi_idl_service_object_type, unsigned int, qcci_ind_cb, void *,
                                void *, uint32_t, qmi_client_type *);
typedef int (*send_raw_fn)(qmi_client_type, unsigned int, void *, unsigned int, void *, unsigned int,
                           unsigned int *, unsigned int);
typedef int (*release_fn)(qmi_client_type);
typedef int (*reg_err_fn)(qmi_client_type, qcci_err_cb, void *);
typedef qmi_idl_service_object_type (*get_svc_fn)(int32_t, int32_t, int32_t);
typedef int32_t (*idl_get_u32_fn)(const void *, uint32_t *);

#define QMI_CLIENT_INSTANCE_ANY 0xFFFFu
#define QUEUE_MAX       256
#define RECONNECT_S     10

/* qmi_client_os_params differs between QCCI versions (80 / 96 bytes on armel
 * glibc 2.22). qmi_client_init_instance does not touch it in either version;
 * give it a zeroed, 8-byte aligned, process-lifetime 256-byte block anyway. */
typedef union { unsigned char b[256]; long long a; void *p; } os_params_t;

/* Version triples read from the module's libqmiservices.so.1 disassembly
 * (strict-equality check inside *_get_service_object_internal_*). */
static const struct { const char *name, *sym; int32_t maj, min, tool; uint32_t sid; } SVC[QL_NSVC] = {
    {"WMS",   "wms_get_service_object_internal_v01",   1, 0x18, 6, 0x05},
    {"VOICE", "voice_get_service_object_internal_v02", 2, 0x4D, 6, 0x09},
    {"NAS",   "nas_get_service_object_internal_v01",   1, 0xBA, 6, 0x03},
};

static init_instance_fn p_init;
static send_raw_fn      p_send;
static release_fn       p_release;
static reg_err_fn       p_reg_err;

static struct {
    qmi_idl_service_object_type obj;
    qmi_client_type h;
    unsigned  gen;           /* bumped on every connect; tags callback ctx */
    volatile unsigned lost_gen;
    long long next_try;
} g_s[QL_NSVC];
static os_params_t g_osp[QL_NSVC];

static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static ql_ind *g_qhead, *g_qtail;
static int g_qn;
static unsigned long g_dropped;
static int g_pipe[2] = {-1, -1};
static unsigned g_reconnected;

static long long mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

const char *ql_name(int svc) { return svc >= 0 && svc < QL_NSVC ? SVC[svc].name : "?"; }
int ql_fd(void) { return g_pipe[0]; }
int ql_up(int svc) { return svc >= 0 && svc < QL_NSVC && g_s[svc].h != NULL; }
unsigned long ql_dropped(void) { return g_dropped; }

void ql_poke(void)
{
    if (g_pipe[1] >= 0) { ssize_t w = write(g_pipe[1], "x", 1); (void)w; }
}

/* ---- callbacks: QCCI reader threads. Copy + wake only. */

static void enqueue(int svc, unsigned msg_id, const void *buf, unsigned len)
{
    ql_ind *r = malloc(sizeof *r + len);
    if (!r) { __sync_fetch_and_add(&g_dropped, 1); return; }
    r->next = NULL;
    r->svc = svc;
    r->msg_id = msg_id;
    r->len = len;
    if (len && buf) memcpy(r->data, buf, len);
    pthread_mutex_lock(&g_qlock);
    if (g_qn >= QUEUE_MAX) {
        pthread_mutex_unlock(&g_qlock);
        free(r);
        __sync_fetch_and_add(&g_dropped, 1);
        return;
    }
    if (g_qtail) g_qtail->next = r; else g_qhead = r;
    g_qtail = r;
    g_qn++;
    pthread_mutex_unlock(&g_qlock);
    ql_poke();
}

static void on_ind(qmi_client_type h, unsigned int msg_id, void *buf, unsigned int len, void *ctx)
{
    (void)h;
    unsigned v = (unsigned)(uintptr_t)ctx;
    enqueue((int)(v & 0xF), msg_id, buf, len);
}

static void on_err(qmi_client_type h, int err, void *ctx)
{
    (void)h;
    unsigned v = (unsigned)(uintptr_t)ctx;
    int svc = (int)(v & 0xF);
    if (svc >= QL_NSVC) return;
    __sync_lock_test_and_set(&g_s[svc].lost_gen, v >> 4);
    enqueue(svc, QL_MSG_SERVICE_ERROR, &err, sizeof err);
}

/* ---- main thread */

static qmi_idl_service_object_type get_obj(void *lib, void *encdec, int svc)
{
    get_svc_fn f;
    *(void **)&f = dlsym(lib, SVC[svc].sym);
    if (!f) { blog("%s: dlsym %s failed", SVC[svc].name, SVC[svc].sym); return NULL; }
    int32_t maj = SVC[svc].maj, min = SVC[svc].min, tool = SVC[svc].tool;
    qmi_idl_service_object_type o = f(maj, min, tool);
    if (!o) {
        blog("%s: (%d,0x%02X,%d) -> NULL, searching minor/tool", SVC[svc].name, maj, min, tool);
        for (int32_t t = 1; t <= 0x10 && !o; t++)
            for (int32_t m = 0; m <= 0xFF && !o; m++)
                if ((o = f(maj, m, t))) { min = m; tool = t; }
        if (!o) { blog("%s: no service object for major %d", SVC[svc].name, maj); return NULL; }
    }
    uint32_t sid = 0xFFFFFFFFu;
    idl_get_u32_fn gsid = NULL;
    if (encdec) *(void **)&gsid = dlsym(encdec, "qmi_idl_get_service_id");
    if (gsid) gsid(o, &sid);
    blog("%s: service object %p from (%d,0x%02X,%d), service_id 0x%02X%s", SVC[svc].name, (void *)o,
         maj, min, tool, sid, sid == SVC[svc].sid ? "" : " (UNEXPECTED)");
    return o;
}

static int connect_svc(int svc, unsigned timeout_ms)
{
    qmi_client_type h = NULL;
    unsigned gen = ++g_s[svc].gen;
    void *ctx = (void *)(uintptr_t)((unsigned)svc | (gen << 4));
    long long t0 = mono_s();
    int rc = p_init(g_s[svc].obj, QMI_CLIENT_INSTANCE_ANY, on_ind, ctx, &g_osp[svc], timeout_ms, &h);
    if (rc != 0 || !h) {
        blog("%s: qmi_client_init_instance rc=%d (after %llds)", SVC[svc].name, rc, mono_s() - t0);
        return -1;
    }
    int erc = p_reg_err(h, on_err, ctx);
    if (erc) blog("%s: qmi_client_register_error_cb rc=%d (continuing)", SVC[svc].name, erc);
    g_s[svc].h = h;
    blog("%s: client %p connected", SVC[svc].name, (void *)h);
    return 0;
}

int ql_init(unsigned connect_timeout_ms)
{
    if (pipe(g_pipe)) { blog("pipe: %s", strerror(errno)); return -1; }
    for (int i = 0; i < 2; i++) {
        fcntl(g_pipe[i], F_SETFL, fcntl(g_pipe[i], F_GETFL) | O_NONBLOCK);
        fcntl(g_pipe[i], F_SETFD, FD_CLOEXEC);
    }
    /* encdec first (no deps), then cci, then services; all RTLD_GLOBAL */
    void *encdec = dlopen("libqmi_encdec.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!encdec) { blog("dlopen libqmi_encdec.so.1: %s", dlerror()); return -1; }
    void *cci = dlopen("libqmi_cci.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!cci) { blog("dlopen libqmi_cci.so.1: %s", dlerror()); return -1; }
    void *svcs = dlopen("libqmiservices.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!svcs) { blog("dlopen libqmiservices.so.1: %s", dlerror()); return -1; }
    *(void **)&p_init = dlsym(cci, "qmi_client_init_instance");
    *(void **)&p_send = dlsym(cci, "qmi_client_send_raw_msg_sync");
    *(void **)&p_release = dlsym(cci, "qmi_client_release");
    *(void **)&p_reg_err = dlsym(cci, "qmi_client_register_error_cb");
    if (!p_init || !p_send || !p_release || !p_reg_err) { blog("dlsym qmi_client_*: missing"); return -1; }
    for (int s = 0; s < QL_NSVC; s++) {
        g_s[s].obj = get_obj(svcs, encdec, s);
        if (!g_s[s].obj) return -1;
    }
    long long now = mono_s();
    for (int s = 0; s < QL_NSVC; s++)
        if (connect_svc(s, connect_timeout_ms)) g_s[s].next_try = now + RECONNECT_S;
    return 0;
}

int ql_req(int svc, unsigned msg_id, const void *req, unsigned req_len,
           void *resp, unsigned resp_cap, unsigned *resp_len, unsigned timeout_ms)
{
    static uint8_t dummy;
    unsigned rlen = 0;
    if (resp_len) *resp_len = 0;
    if (svc < 0 || svc >= QL_NSVC || !g_s[svc].h) return QL_E_DOWN;
    int rc = p_send(g_s[svc].h, msg_id, req_len ? (void *)req : &dummy, req_len, resp, resp_cap, &rlen,
                    timeout_ms);
    if (resp_len) *resp_len = rlen;
    if (rc != 0) return rc < 0 ? rc : -rc;
    if (rlen >= resp_cap) blog("%s: response to 0x%04X filled the %u-byte buffer (may be truncated)",
                               SVC[svc].name, msg_id, resp_cap);
    uint16_t vl;
    const uint8_t *v = tlv_find(resp, rlen, QMI_TLV_RESULT, &vl);
    if (!v || vl < 4) return QL_E_NORESULT;
    if (rd16(v) == 0) return 0;
    return rd16(v + 2) ? rd16(v + 2) : 1;
}

ql_ind *ql_next(void)
{
    char buf[64];
    while (g_pipe[0] >= 0 && read(g_pipe[0], buf, sizeof buf) > 0) {}
    pthread_mutex_lock(&g_qlock);
    ql_ind *r = g_qhead;
    if (r) {
        g_qhead = r->next;
        if (!g_qhead) g_qtail = NULL;
        g_qn--;
        r->next = NULL;
    }
    pthread_mutex_unlock(&g_qlock);
    return r;
}

unsigned ql_tick(void)
{
    long long now = mono_s();
    for (int s = 0; s < QL_NSVC; s++) {
        if (g_s[s].h && g_s[s].lost_gen == g_s[s].gen) {
            blog("%s: service error reported, releasing client %p; reconnect in %ds", SVC[s].name,
                 (void *)g_s[s].h, RECONNECT_S);
            p_release(g_s[s].h);
            g_s[s].h = NULL;
            g_s[s].next_try = now + RECONNECT_S;
        }
        if (!g_s[s].h && g_s[s].obj && now >= g_s[s].next_try) {
            if (connect_svc(s, 1000) == 0) g_reconnected |= 1u << s;
            else g_s[s].next_try = now + RECONNECT_S;
        }
    }
    unsigned r = g_reconnected;
    g_reconnected = 0;
    return r;
}

void ql_shutdown(void)
{
    for (int s = 0; s < QL_NSVC; s++) {
        if (!g_s[s].h) continue;
        int rc = p_release(g_s[s].h);
        blog("%s: released client (rc=%d)", SVC[s].name, rc);
        g_s[s].h = NULL;
    }
    ql_ind *r;
    while ((r = ql_next())) free(r);
    for (int i = 0; i < 2; i++) if (g_pipe[i] >= 0) { close(g_pipe[i]); g_pipe[i] = -1; }
}

/* ---- TLV helpers */

const uint8_t *tlv_find(const uint8_t *b, unsigned len, uint8_t type, uint16_t *vlen)
{
    unsigned off = 0;
    while (off + 3 <= len) {
        uint16_t l = rd16(b + off + 1);
        if (off + 3 + l > len) return NULL;
        if (b[off] == type) { *vlen = l; return b + off + 3; }
        off += 3u + l;
    }
    return NULL;
}

unsigned tlv_put(uint8_t *d, uint8_t type, const void *v, uint16_t len)
{
    d[0] = type;
    d[1] = (uint8_t)len;
    d[2] = (uint8_t)(len >> 8);
    if (len) memcpy(d + 3, v, len);
    return 3u + len;
}

void tlv_dump(const uint8_t *b, unsigned len, char *out, size_t cap)
{
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    unsigned off = 0;
    if (!cap) return;
    out[0] = 0;
    while (off + 3 <= len && o + 16 < cap) {
        uint16_t l = rd16(b + off + 1);
        o += (size_t)snprintf(out + o, cap - o, "%s%02X[%u]:", off ? " " : "", b[off], l);
        if (o >= cap) break;
        if (off + 3 + l > len) { snprintf(out + o, cap - o, "<truncated>"); return; }
        for (unsigned i = 0; i < l && o + 3 < cap; i++) {
            out[o++] = hx[b[off + 3 + i] >> 4];
            out[o++] = hx[b[off + 3 + i] & 15];
        }
        out[o < cap ? o : cap - 1] = 0;
        off += 3u + l;
    }
    if (off < len && o + 12 < cap) snprintf(out + o, cap - o, " +%u bytes", len - off);
}
