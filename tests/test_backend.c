/* test_backend.c — drives src/backend_qmi.c on macOS against a fake QMI layer
 * (no modem): startup scan, Event Report -> Raw Read -> decode -> store ->
 * "sms" events, multi-part assembly, dedup across paths, transfer-route,
 * 3GPP2 placeholder, All Call Status -> ringing/ended, status JSON, and the
 * send path (fake Raw Send; nothing leaves the Mac).
 *   cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I src \
 *      tests/test_backend.c src/backend_qmi.c src/pdu.c src/store.c src/sbuf.c -o out/test_backend */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* real TLV helpers from qmi_link.c, everything else renamed away and faked */
#define ql_init     real_ql_init
#define ql_fd       real_ql_fd
#define ql_poke     real_ql_poke
#define ql_up       real_ql_up
#define ql_name     real_ql_name
#define ql_req      real_ql_req
#define ql_next     real_ql_next
#define ql_tick     real_ql_tick
#define ql_dropped  real_ql_dropped
#define ql_shutdown real_ql_shutdown
#include "../src/qmi_link.c"
#undef ql_init
#undef ql_fd
#undef ql_poke
#undef ql_up
#undef ql_name
#undef ql_req
#undef ql_next
#undef ql_tick
#undef ql_dropped
#undef ql_shutdown

#include "backend.h"
#include "backend_qmi.h"
#include "pdu.h"

int ql_init(unsigned t); int ql_fd(void); void ql_poke(void); int ql_up(int s); const char *ql_name(int s);
int ql_req(int svc, unsigned msg_id, const void *req, unsigned req_len, void *resp, unsigned resp_cap,
           unsigned *resp_len, unsigned timeout_ms);
ql_ind *ql_next(void); unsigned ql_tick(void); unsigned long ql_dropped(void); void ql_shutdown(void);

static int g_fail, g_pass;
#define CHECK(cond, ...) do { \
    if (cond) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ---------------------------------------------------------------- fake modem */

typedef struct { int used; uint8_t storage; uint32_t idx; uint8_t tag, fmt; uint8_t data[256]; unsigned len; } fake_msg;
static fake_msg g_me[16];
static int g_fpipe[2] = {-1, -1};
static ql_ind *g_inds;
static int g_n_rawsend, g_n_delete, g_n_list_nomode, g_rawsend_fail;
static char g_sent_hex[8][400];

static void me_put(uint8_t storage, uint32_t idx, uint8_t tag, uint8_t fmt, const char *hex)
{
    for (int i = 0; i < 16; i++) if (!g_me[i].used) {
        g_me[i].used = 1; g_me[i].storage = storage; g_me[i].idx = idx; g_me[i].tag = tag; g_me[i].fmt = fmt;
        g_me[i].len = (unsigned)pdu_unhex(hex, g_me[i].data, sizeof g_me[i].data);
        return;
    }
}

static void push_ind(int svc, unsigned msg_id, const uint8_t *b, unsigned len)
{
    ql_ind *r = calloc(1, sizeof *r + len);
    r->svc = svc; r->msg_id = msg_id; r->len = len;
    memcpy(r->data, b, len);
    ql_ind **pp = &g_inds;
    while (*pp) pp = &(*pp)->next;
    *pp = r;
    ql_poke();
}

static void push_ind_hex(int svc, unsigned msg_id, const char *hex)
{
    uint8_t b[512];
    int n = pdu_unhex(hex, b, sizeof b);
    if (n < 0) { printf("bad test hex %s\n", hex); exit(2); }
    push_ind(svc, msg_id, b, (unsigned)n);
}

int ql_init(unsigned t)
{
    (void)t;
    if (pipe(g_fpipe)) return -1;
    for (int i = 0; i < 2; i++) fcntl(g_fpipe[i], F_SETFL, fcntl(g_fpipe[i], F_GETFL) | O_NONBLOCK);
    return 0;
}
int ql_fd(void) { return g_fpipe[0]; }
void ql_poke(void) { if (g_fpipe[1] >= 0) { ssize_t w = write(g_fpipe[1], "x", 1); (void)w; } }
int ql_up(int s) { (void)s; return 1; }
const char *ql_name(int s) { return s == QL_WMS ? "WMS" : s == QL_VOICE ? "VOICE" : "NAS"; }
unsigned ql_tick(void) { return 0; }
unsigned long ql_dropped(void) { return 0; }
void ql_shutdown(void) { if (g_fpipe[0] >= 0) { close(g_fpipe[0]); close(g_fpipe[1]); g_fpipe[0] = g_fpipe[1] = -1; } }

ql_ind *ql_next(void)
{
    char b[64];
    while (g_fpipe[0] >= 0 && read(g_fpipe[0], b, sizeof b) > 0) {}
    ql_ind *r = g_inds;
    if (r) { g_inds = r->next; r->next = NULL; }
    return r;
}

static unsigned resp_hex(void *resp, unsigned cap, const char *hex)
{
    int n = pdu_unhex(hex, resp, cap);
    return n < 0 ? 0 : (unsigned)n;
}

int ql_req(int svc, unsigned msg_id, const void *req, unsigned req_len, void *resp, unsigned resp_cap,
           unsigned *resp_len, unsigned timeout_ms)
{
    (void)timeout_ms;
    const uint8_t *q = req;
    uint16_t vl;
    const uint8_t *v;
    uint8_t *r = resp;
    unsigned n = 0;
    static const char OK[] = "02040000000000";
    if (svc == QL_WMS && msg_id == QMI_WMS_SET_EVENT_REPORT) n = resp_hex(r, resp_cap, OK);
    else if (svc == QL_VOICE && msg_id == QMI_VOICE_INDICATION_REGISTER) n = resp_hex(r, resp_cap, OK);
    else if (svc == QL_WMS && msg_id == QMI_WMS_GET_ROUTES)   /* captured on the module */
        n = resp_hex(r, resp_cap, "02040000000000 011A00 0600000001030001010100020001000301010004010100050101 10010000");
    else if (svc == QL_NAS && msg_id == QMI_NAS_GET_SERVING_SYSTEM)
        n = resp_hex(r, resp_cap, "02040000000000 010600010201020108 120700CC010B00024354");
    else if (svc == QL_NAS && msg_id == QMI_NAS_GET_SIGNAL_INFO)
        n = resp_hex(r, resp_cap, "02040000000000 140600BCF097FFFAFF");
    else if (svc == QL_NAS && msg_id == QMI_NAS_GET_RF_BAND_INFO)
        n = resp_hex(r, resp_cap, "02040000000000 01060001087A003A07");
    else if (svc == QL_WMS && msg_id == QMI_WMS_GET_STORE_MAX_SIZE)
        n = resp_hex(r, resp_cap, "02040000000000 01040017000000 10040015000000");
    else if (svc == QL_WMS && msg_id == QMI_WMS_LIST_MESSAGES) {
        v = tlv_find(q, req_len, 0x01, &vl);
        if (!tlv_find(q, req_len, 0x11, &vl)) {               /* like the module: mode TLV required */
            g_n_list_nomode++;
            n = resp_hex(r, resp_cap, "02040001001100");
        } else {
            uint8_t st = v[0];
            unsigned cnt = 0;
            n = tlv_put(r, 0x02, "\0\0\0\0", 4);
            uint8_t body[200];
            unsigned bl = 4;
            for (int i = 0; i < 16; i++) if (g_me[i].used && g_me[i].storage == st) {
                body[bl++] = (uint8_t)g_me[i].idx; body[bl++] = 0; body[bl++] = 0; body[bl++] = 0;
                body[bl++] = g_me[i].tag; cnt++;
            }
            body[0] = (uint8_t)cnt; body[1] = body[2] = body[3] = 0;
            n += tlv_put(r + n, 0x01, body, (uint16_t)bl);
        }
    } else if (svc == QL_WMS && msg_id == QMI_WMS_RAW_READ) {
        v = tlv_find(q, req_len, 0x01, &vl);
        fake_msg *m = NULL;
        for (int i = 0; i < 16; i++)
            if (g_me[i].used && g_me[i].storage == v[0] && g_me[i].idx == rd32(v + 1)) m = &g_me[i];
        if (!m) n = resp_hex(r, resp_cap, "02040001003200");    /* NoEntry (50) */
        else {
            uint8_t body[300];
            body[0] = m->tag; body[1] = m->fmt; body[2] = (uint8_t)m->len; body[3] = (uint8_t)(m->len >> 8);
            memcpy(body + 4, m->data, m->len);
            n = tlv_put(r, 0x02, "\0\0\0\0", 4);
            n += tlv_put(r + n, 0x01, body, (uint16_t)(4 + m->len));
        }
    } else if (svc == QL_WMS && msg_id == QMI_WMS_RAW_SEND) {
        v = tlv_find(q, req_len, 0x01, &vl);
        if (g_n_rawsend < 8 && v && vl >= 3) pdu_hex(v + 3, rd16(v + 1), g_sent_hex[g_n_rawsend]);
        CHECK(v && v[0] == 0x06 && 3u + rd16(v + 1) == vl, "raw send TLV layout");
        g_n_rawsend++;
        if (g_rawsend_fail) n = resp_hex(r, resp_cap, "02040001002000 12030015006F");   /* error 32, RP 21, TP 0x6F */
        else n = resp_hex(r, resp_cap, "02040000000000 0102002A00");
    } else if (msg_id == QMI_WMS_DELETE) {
        g_n_delete++;
        n = resp_hex(r, resp_cap, OK);
    } else {
        n = resp_hex(r, resp_cap, "02040001005E00");             /* NotSupported */
    }
    if (resp_len) *resp_len = n;
    v = tlv_find(r, n, 0x02, &vl);
    if (!v) return QL_E_NORESULT;
    return rd16(v) == 0 ? 0 : rd16(v + 2);
}

/* ---------------------------------------------------------------- events */

static char g_ev[64][700];
static int g_nev_seen;
static void on_emit(const char *ev, const char *json, void *ctx)
{
    (void)ctx;
    if (g_nev_seen < 64) snprintf(g_ev[g_nev_seen], sizeof g_ev[0], "%s %s", ev, json);
    g_nev_seen++;
    printf("  EVENT %s %s\n", ev, json);
}
static int count_ev(const char *prefix, const char *needle)
{
    int c = 0;
    for (int i = 0; i < g_nev_seen && i < 64; i++)
        if (!strncmp(g_ev[i], prefix, strlen(prefix)) && (!needle || strstr(g_ev[i], needle))) c++;
    return c;
}
static void reset_ev(void) { g_nev_seen = 0; }

/* DELIVER PDUs (with SMSC +8613800200500, sender +8613800138000, 2026-12-18 15:30:45+08) */
#define SMSC "0891683108200005F0"
#define OA   "0D91683108108300F0"
#define SCTS "62218151035423"

/* Remove the per-run test directory without a shell: nftw, depth-first, no
 * symlink following, and only for paths that contain our own "-test-" marker. */
#include <ftw.h>
static int rm_ent(const char *p, const struct stat *sb, int fl, struct FTW *f)
{ (void)sb; (void)fl; (void)f; return remove(p); }
static void rm_test_dir(const char *dir)
{
    if (!strstr(dir, "-test-")) { printf("refusing to delete %s\n", dir); return; }
    nftw(dir, rm_ent, 16, FTW_DEPTH | FTW_PHYS);
}

int main(int argc, char **argv)
{
    char dir[256];
    int dl = snprintf(dir, sizeof dir, "%s/backend-test-%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
    if (dl < 0 || (size_t)dl >= sizeof dir) { printf("test dir path too long\n"); return 2; }
    bq_set_verbose(0);

    /* pre-existing messages for the startup scan */
    me_put(QMI_WMS_STORAGE_NV, 0, 1, 0x06, SMSC "04" OA "0000" SCTS "05E8329BFD06");          /* "hello" */
    me_put(QMI_WMS_STORAGE_NV, 1, 2, 0x06, "0011000D91683108108300F00000A705E8329BFD06");    /* MO SUBMIT */
    me_put(QMI_WMS_STORAGE_UIM, 0, 0, 0x06, "00040581" "0180F6" "0008" SCTS "044F60597D"); /* 10086 "你好" */

    printf("== init + startup scan\n");
    CHECK(backend_init(dir) == 0, "init");
    backend_poll(on_emit, NULL);
    CHECK(g_n_list_nomode == 1, "List without mode TLV tried once, then remembered (%d)", g_n_list_nomode);
    CHECK(count_ev("sms", "\"body\":\"hello\"") == 1 && count_ev("sms", "\"peer\":\"10086\"") == 1 &&
          count_ev("sms", NULL) == 2, "scan stored 2 (MO skipped), events %d", count_ev("sms", NULL));
    CHECK(count_ev("sms", "\"ts\":\"2026-12-18T15:30:45+08:00\"") == 2, "SCTS used as ts");

    printf("== status JSON (cache filled at init, canned module responses)\n");
    sbuf b = SBUF_INIT;
    backend_status_json(&b);
    printf("  %s\n", b.data);
    CHECK(strstr(b.data, "\"operator\":\"中国电信\"") && strstr(b.data, "\"rat\":\"LTE\"") &&
          strstr(b.data, "\"band\":\"B3\"") && strstr(b.data, "\"rsrp\":-105") && strstr(b.data, "\"rsrq\":-16") &&
          strstr(b.data, "\"sinr\":-0.6") && strstr(b.data, "\"rssi\":-68") && strstr(b.data, "\"bars\":3") &&
          strstr(b.data, "\"registered\":true") && strstr(b.data, "\"me_used\":2") && strstr(b.data, "\"me_total\":23"),
          "status fields");
    sbuf_free(&b);

    printf("== new SMS indication -> Raw Read (two-part UCS2, out of order) + duplicate\n");
    reset_ev();
    me_put(QMI_WMS_STORAGE_NV, 6, 1, 0x06, SMSC "44" OA "0008" SCTS "0A0500034202024E16754C");  /* 2/2 世界 */
    me_put(QMI_WMS_STORAGE_NV, 5, 1, 0x06, SMSC "44" OA "0008" SCTS "0A0500034202014F60597D");  /* 1/2 你好 */
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "100500" "0106000000" "12010001");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", NULL) == 0, "first part held");
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "100500" "0105000000" "12010001");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", "\"body\":\"你好世界\"") == 1 && count_ev("sms", "\"parts\":2") == 1, "assembled 2 parts");
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "100500" "0105000000" "12010001");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", NULL) == 1, "duplicate part ignored");

    printf("== indication for a message DJOneHub already deleted\n");
    reset_ev();
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "100500" "0109000000");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", NULL) == 0, "no event when Raw Read fails");

    printf("== transfer-route (no SMSC): same TPDU as stored 'hello' = dup, new one = stored\n");
    reset_ev();
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "112100" "01" "07000000" "06" "1900" "04" OA "0000" SCTS "05E8329BFD06");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", NULL) == 0, "transfer-route dup of scanned message");
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "112100" "01" "08000000" "06" "1900" "04" OA "0000" "62218151035523" "05E8329BFD06");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", "\"ts\":\"2026-12-18T15:30:55+08:00\"") == 1, "transfer-route stored");

    printf("== 3GPP2 (format 0x00) -> placeholder\n");
    reset_ev();
    me_put(QMI_WMS_STORAGE_NV, 7, 1, 0x00, "000002100202070292E4C5C9B13D0806010008");
    push_ind_hex(QL_WMS, QMI_WMS_EVENT_REPORT_IND, "100500" "0107000000" "12010000");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", "不支持的短信格式") == 1 && count_ev("sms", "\"peer\":null") == 1, "3GPP2 placeholder");

    printf("== incoming call: SETUP (no number) -> INCOMING (+number) -> END\n");
    reset_ev();
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND, "010800" "01" "010A02020400 00");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("call", NULL) == 0, "no event before alerting/number");
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND,
                 "010800" "01" "01020202040000" "100F00" "01" "01" "00" "0B" "3133383030313338303030");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("call", "\"state\":\"ringing\"") == 1 && count_ev("call", "\"number\":\"+8613800138000\"") == 1,
          "ringing with normalised number");
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND, "010800" "01" "01090202040000");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("call", "\"state\":\"ended\"") == 1, "ended");

    printf("== withheld number, and a call that vanishes from the snapshot\n");
    reset_ev();
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND, "010800" "01" "02020202040000" "100400" "01" "02" "01" "00");
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND, "010800" "01" "02090202040000");
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND,
                 "010800" "01" "03020202040000" "100D00" "01" "03" "00" "09" "2B3836313030383600");
    push_ind_hex(QL_VOICE, QMI_VOICE_ALL_CALL_STATUS_IND, "010100" "00");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("call", "\"number\":null,\"state\":\"ringing\"") == 1 &&
          count_ev("call", "\"number\":null,\"state\":\"ended\"") == 1, "withheld call");
    CHECK(count_ev("call", "\"state\":\"ended\"") == 2, "vanished call ended");
    b = (sbuf)SBUF_INIT;
    backend_calls_json(&b, 0, 10);
    printf("  calls: %s\n", b.data);
    CHECK(strstr(b.data, "\"answered\":false") && strstr(b.data, "\"last_id\":3"), "calls list");
    sbuf_free(&b);

    printf("== send: single GSM7, 3-part UCS2, modem failure (fake Raw Send)\n");
    reset_ev();
    b = (sbuf)SBUF_INIT;
    int code = backend_sms_send("13800138000", "hello", &b);
    printf("  -> %d %s\n", code, b.data);
    CHECK(code == 200 && strstr(b.data, "\"ok\":true") && g_n_rawsend == 1 &&
          !strcmp(g_sent_hex[0], "0011000B813108108300F00000A705E8329BFD06"), "single send %s", g_sent_hex[0]);
    sbuf_reset(&b);
    char longtxt[1200] = "";
    for (int i = 0; i < 150; i++) strcat(longtxt, "长");
    code = backend_sms_send("+8613800138000", longtxt, &b);
    printf("  -> %d %s (raw sends %d)\n", code, b.data, g_n_rawsend);
    CHECK(code == 200 && g_n_rawsend == 4, "3-part send");
    sbuf_reset(&b);
    g_rawsend_fail = 1;
    code = backend_sms_send("+8613800138000", "x", &b);
    printf("  -> %d %s\n", code, b.data);
    CHECK(code == 502 && strstr(b.data, "RP cause 21") && strstr(b.data, "\"id\":"), "failure reported");
    sbuf_free(&b);
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", "\"status\":\"sent\"") == 2 && count_ev("sms", "\"status\":\"failed\"") == 1 &&
          count_ev("sms", "\"parts\":3") == 1 && count_ev("sms", "\"peer\":\"+8613800138000\"") == 3,
          "send events");
    CHECK(g_n_delete == 0, "no Delete without DJAGENT_PRUNE_ME");

    printf("== list + restart: everything persisted, nothing re-ingested\n");
    backend_shutdown();
    reset_ev();
    CHECK(backend_init(dir) == 0, "re-init");
    backend_poll(on_emit, NULL);
    CHECK(count_ev("sms", NULL) == 0, "scan after restart finds only known messages");
    b = (sbuf)SBUF_INIT;
    backend_sms_list_json(&b, 0, 500);
    printf("  sms: %.600s...\n", b.data);
    CHECK(strstr(b.data, "\"last_id\":8"), "8 messages after restart");
    sbuf_free(&b);
    backend_shutdown();

    rm_test_dir(dir);
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
