/* backend_qmi.c — the real djagent backend (backend.h) on the QDC507 modem.
 *
 * - SMS in: WMS Set Event Report (new MT message) -> Event Report indication
 *   -> Raw Read of (storage, index) right away (DJOneHub deletes ME every
 *   ~8 s) or decode the transfer-route payload -> dedup by TPDU hash ->
 *   store -> "sms" event. Long SMS are assembled in memory (store.c).
 * - Startup scan of NV (= AT "ME") and UIM via List Messages + Raw Read.
 * - Calls: Voice Indication Register (call events) -> All Call Status
 *   snapshots -> "call" ringing / ended. Listen only.
 * - Status: NAS Serving System / Signal Info / RF Band Info, WMS store size
 *   are queried from backend_poll() every 30 s into a cache;
 *   backend_status_json() never blocks (cache + /tmp/ip4_address_file +
 *   /proc/self/status).
 * - SMS out: Raw Send (GW point-to-point), one request per part, <= 19 s
 *   each. DJAGENT_DRYRUN_SEND=1 only logs the PDUs.
 * - ME pruning (delete oldest already-stored SMS above 80 %) only with
 *   DJAGENT_PRUNE_ME=1. Nothing else ever deletes or reconfigures anything.
 * Every raw indication is logged as hex together with its decoding. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "backend.h"
#include "backend_qmi.h"
#include "blog.h"
#include "pdu.h"
#include "qmi_link.h"
#include "store.h"

#define AGENT_VERSION    "0.1.0"
#define STATUS_EVERY_S   30
#define PARTIAL_AGE_S    600
#define REQ_TIMEOUT_MS   5000
#define SEND_BUDGET_MS   50000
#define SEND_PART_MS     19000
#define MAX_EVENTS       256
#define MAX_ACTIVE_CALLS 8
#define UNK              INT_MIN

static const char TXT_UNSUPPORTED[] = "[\xE4\xB8\x8D\xE6\x94\xAF\xE6\x8C\x81\xE7\x9A\x84\xE7\x9F\xAD\xE4\xBF\xA1"
                                      "\xE6\xA0\xBC\xE5\xBC\x8F]";                 /* [不支持的短信格式] */
static const char TXT_MALFORMED[]   = "[\xE6\x97\xA0\xE6\xB3\x95\xE8\xA7\xA3\xE6\x9E\x90\xE7\x9A\x84\xE7\x9F\xAD"
                                      "\xE4\xBF\xA1]";                             /* [无法解析的短信] */

static long long g_t0;
static int g_verbose, g_dryrun, g_prune;
static int g_scan_pending;
static long long g_next_status;
static uint8_t g_resp[8192];          /* main-thread scratch for responses */
static backend_status_extra_fn g_status_extra;

static long long mono_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec;
}

void bq_set_verbose(int v) { g_verbose = v; }

static void log_tlv(const char *what, const uint8_t *b, unsigned len)
{
    char d[1200];
    tlv_dump(b, len, d, sizeof d);
    blog("%s (%u bytes): %s", what, len, d);
}

/* ------------------------------------------------------------------ events */

static struct { const char *ev; char *json; } g_evq[MAX_EVENTS];
static int g_nev;

static void queue_event(const char *ev, sbuf *json)
{
    if (json->oom || !json->data) return;
    if (g_nev >= MAX_EVENTS) { blog("event queue full, dropping %s event", ev); return; }
    g_evq[g_nev].ev = ev;
    g_evq[g_nev].json = strdup(json->data);
    if (g_evq[g_nev].json) g_nev++;
    ql_poke();
}

static void queue_sms(const st_sms *m)
{
    sbuf b = SBUF_INIT;
    store_sms_json(&b, m);
    queue_event("sms", &b);
    sbuf_free(&b);
}

static void queue_call(const st_call *c, const char *state)
{
    sbuf b = SBUF_INIT;
    store_call_json(&b, c, state);
    queue_event("call", &b);
    sbuf_free(&b);
}

static void on_partial(const st_sms *m, void *ctx) { (void)ctx; queue_sms(m); }

/* ------------------------------------------------------------------ status */

static struct {
    long long at;                     /* mono time of last refresh (0 = never) */
    int registered;                   /* -1 unknown */
    char rat[16], oper[64], band[16];
    int rsrp, rsrq, rssi, sinr10;     /* UNK when not available; sinr in 0.1 dB */
    long me_used, me_total;           /* -1 unknown */
} g_st = { .registered = -1, .rsrp = UNK, .rsrq = UNK, .rssi = UNK, .sinr10 = UNK,
           .me_used = -1, .me_total = -1 };

static const char *rat_name(uint8_t ri)
{
    switch (ri) {
    case 0x01: return "CDMA";
    case 0x02: return "EVDO";
    case 0x04: return "GSM";
    case 0x05: return "WCDMA";
    case 0x08: return "LTE";
    case 0x09: return "TD-SCDMA";
    case 0x0C: return "NR5G";
    default:   return NULL;
    }
}

static const char *cn_operator(unsigned mcc, unsigned mnc)
{
    if (mcc != 460) return NULL;
    switch (mnc) {
    case 0: case 2: case 4: case 7: case 8: return "\xE4\xB8\xAD\xE5\x9B\xBD\xE7\xA7\xBB\xE5\x8A\xA8";  /* 中国移动 */
    case 1: case 6: case 9:                 return "\xE4\xB8\xAD\xE5\x9B\xBD\xE8\x81\x94\xE9\x80\x9A";  /* 中国联通 */
    case 3: case 5: case 11:                return "\xE4\xB8\xAD\xE5\x9B\xBD\xE7\x94\xB5\xE4\xBF\xA1";  /* 中国电信 */
    case 15:                                return "\xE4\xB8\xAD\xE5\x9B\xBD\xE5\xB9\xBF\xE7\x94\xB5";  /* 中国广电 */
    default:                                return NULL;
    }
}

/* LTE downlink EARFCN -> band (3GPP TS 36.101 table 5.7.3-1, common bands) */
static int lte_band_from_earfcn(unsigned e)
{
    static const struct { unsigned lo, hi; int band; } T[] = {
        {0, 599, 1}, {600, 1199, 2}, {1200, 1949, 3}, {1950, 2399, 4}, {2400, 2649, 5},
        {2750, 3449, 7}, {3450, 3799, 8}, {3800, 4149, 9}, {5010, 5179, 12}, {5180, 5279, 13},
        {5730, 5849, 17}, {5850, 5999, 18}, {6000, 6149, 19}, {6150, 6449, 20}, {8040, 8689, 25},
        {8690, 9039, 26}, {9210, 9659, 28}, {36200, 36349, 34}, {37750, 38249, 38},
        {38250, 38649, 39}, {38650, 39649, 40}, {39650, 41589, 41}, {66436, 67335, 66},
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
        if (e >= T[i].lo && e <= T[i].hi) return T[i].band;
    return 0;
}

/* QMI NAS active band enum -> E-UTRA band (libqmi QmiNasActiveBand) */
static int lte_band_from_enum(unsigned v)
{
    if (v >= 120 && v <= 133) return (int)v - 119;          /* B1..B14 */
    static const struct { unsigned v; int band; } T[] = {
        {134, 17}, {135, 33}, {136, 34}, {137, 35}, {138, 36}, {139, 37}, {140, 38}, {141, 39},
        {142, 40}, {143, 18}, {144, 19}, {145, 20}, {146, 21}, {147, 24}, {148, 25}, {149, 41},
        {150, 42}, {151, 43}, {152, 23}, {153, 26}, {154, 32}, {158, 28}, {159, 29}, {160, 30},
        {161, 66}, {163, 46}, {164, 27}, {165, 31}, {166, 71}, {167, 47}, {168, 48},
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) if (T[i].v == v) return T[i].band;
    return 0;
}

/* Blocking QMI queries (a few ms each); only called from backend_init,
 * backend_poll and the ME prune path — never from backend_status_json. */
static void refresh_status(void)
{
    unsigned rl;
    int rc;
    uint16_t vl;
    const uint8_t *v;
    uint8_t req[16];
    g_st.at = mono_s();

    /* NAS Get Serving System: registration, radio interface, PLMN */
    g_st.registered = -1; g_st.rat[0] = 0; g_st.oper[0] = 0;
    rc = ql_req(QL_NAS, QMI_NAS_GET_SERVING_SYSTEM, NULL, 0, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    if (g_verbose) { blog("NAS Get Serving System rc=%d", rc); log_tlv("  resp", g_resp, rl); }
    if (rc == 0) {
        if ((v = tlv_find(g_resp, rl, 0x01, &vl)) && vl >= 5) {
            g_st.registered = v[0] == 1;
            unsigned n = v[4];
            const char *best = NULL;
            for (unsigned i = 0; i < n && 5u + i < vl; i++) {
                const char *r = rat_name(v[5 + i]);
                if (r && (!best || v[5 + i] == 0x08)) best = r;
            }
            if (best) snprintf(g_st.rat, sizeof g_st.rat, "%s", best);
        }
        if ((v = tlv_find(g_resp, rl, 0x12, &vl)) && vl >= 5) {
            unsigned mcc = rd16(v), mnc = rd16(v + 2), dl = v[4];
            const char *cn = cn_operator(mcc, mnc);
            if (cn) snprintf(g_st.oper, sizeof g_st.oper, "%s", cn);
            else if (dl && 5u + dl <= vl) {
                size_t k = dl < sizeof g_st.oper - 1 ? dl : sizeof g_st.oper - 1;
                memcpy(g_st.oper, v + 5, k);
                g_st.oper[k] = 0;
                for (size_t j = 0; j < k; j++) if ((unsigned char)g_st.oper[j] < 0x20) g_st.oper[j] = ' ';
            } else if (mcc) snprintf(g_st.oper, sizeof g_st.oper, "%03u-%02u", mcc, mnc);
        }
    }

    /* NAS Get Signal Info */
    g_st.rsrp = g_st.rsrq = g_st.rssi = g_st.sinr10 = UNK;
    rc = ql_req(QL_NAS, QMI_NAS_GET_SIGNAL_INFO, NULL, 0, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    if (g_verbose) { blog("NAS Get Signal Info rc=%d", rc); log_tlv("  resp", g_resp, rl); }
    if (rc == 0) {
        if ((v = tlv_find(g_resp, rl, 0x14, &vl)) && vl >= 6) {         /* LTE */
            g_st.rssi = (int8_t)v[0];
            g_st.rsrq = (int8_t)v[1];
            g_st.rsrp = (int16_t)rd16(v + 2);
            g_st.sinr10 = (int16_t)rd16(v + 4);
        } else if ((v = tlv_find(g_resp, rl, 0x13, &vl)) && vl >= 1) { /* WCDMA */
            g_st.rssi = (int8_t)v[0];
        } else if ((v = tlv_find(g_resp, rl, 0x12, &vl)) && vl >= 1) { /* GSM */
            g_st.rssi = (int8_t)v[0];
        } else if ((v = tlv_find(g_resp, rl, 0x10, &vl)) && vl >= 1) { /* CDMA */
            g_st.rssi = (int8_t)v[0];
        }
    }

    /* NAS Get RF Band Info: LTE band from EARFCN, enum as fallback */
    g_st.band[0] = 0;
    rc = ql_req(QL_NAS, QMI_NAS_GET_RF_BAND_INFO, NULL, 0, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    if (g_verbose) { blog("NAS Get RF Band Info rc=%d", rc); log_tlv("  resp", g_resp, rl); }
    if (rc == 0 && (v = tlv_find(g_resp, rl, 0x01, &vl)) && vl >= 1) {
        unsigned n = v[0];
        for (unsigned i = 0; i < n && 1u + 5 * (i + 1) <= vl; i++) {
            const uint8_t *e = v + 1 + 5 * i;
            if (e[0] != 0x08) continue;
            unsigned be = rd16(e + 1), ch = rd16(e + 3);
            int b1 = lte_band_from_earfcn(ch), b2 = lte_band_from_enum(be);
            if (g_verbose) blog("  LTE active band enum %u (-> B%d), EARFCN %u (-> B%d)", be, b2, ch, b1);
            if (b1 || b2) snprintf(g_st.band, sizeof g_st.band, "B%d", b1 ? b1 : b2);
            break;
        }
    }

    /* WMS Get Store Max Size for NV (= AT "ME") */
    g_st.me_used = g_st.me_total = -1;
    uint8_t st = QMI_WMS_STORAGE_NV, md = QMI_WMS_MODE_GW;
    unsigned n = tlv_put(req, 0x01, &st, 1);
    n += tlv_put(req + n, 0x10, &md, 1);
    rc = ql_req(QL_WMS, QMI_WMS_GET_STORE_MAX_SIZE, req, n, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    if (g_verbose) { blog("WMS Get Store Max Size (NV) rc=%d", rc); log_tlv("  resp", g_resp, rl); }
    if (rc == 0 && (v = tlv_find(g_resp, rl, 0x01, &vl)) && vl >= 4) {
        g_st.me_total = (long)rd32(v);
        if ((v = tlv_find(g_resp, rl, 0x10, &vl)) && vl >= 4 && (long)rd32(v) <= g_st.me_total)
            g_st.me_used = g_st.me_total - (long)rd32(v);
    }
}

static int read_ipv4(char *out, size_t cap)
{
    /* /tmp/ip4_address_file on the module: "<wwan ip>\n<dns1>\n<dns2>\n" */
    FILE *f = fopen("/tmp/ip4_address_file", "r");
    out[0] = 0;
    if (!f) return 0;
    char line[64];
    if (fgets(line, sizeof line, f)) {
        size_t n = strcspn(line, " \t\r\n");
        line[n] = 0;
        unsigned a, b, c, d;
        char extra;
        if (n && sscanf(line, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 && a <= 255 && b <= 255 &&
            c <= 255 && d <= 255 && (a | b | c | d))
            snprintf(out, cap, "%s", line);
    }
    fclose(f);
    return out[0] != 0;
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

static void json_int_or_null(sbuf *b, const char *key, long v, int known)
{
    sbuf_printf(b, ",\"%s\":", key);
    if (known) sbuf_printf(b, "%ld", v); else sbuf_adds(b, "null");
}

/* Non-blocking: modem fields come from the cache refreshed by backend_poll. */
void backend_status_json(sbuf *b)
{
    char ip[32];
    int conn = read_ipv4(ip, sizeof ip);
    long rss = rss_kb();
    sbuf_adds(b, "{\"ok\":true,\"time\":");
    sbuf_json_time(b, (long long)time(NULL));
    sbuf_printf(b, ",\"uptime_s\":%lld,\"modem\":{\"operator\":", mono_s() - g_t0);
    sbuf_json_str(b, g_st.oper[0] ? g_st.oper : NULL);
    sbuf_adds(b, ",\"rat\":");
    sbuf_json_str(b, g_st.rat[0] ? g_st.rat : NULL);
    sbuf_adds(b, ",\"band\":");
    sbuf_json_str(b, g_st.band[0] ? g_st.band : NULL);
    json_int_or_null(b, "rsrp", g_st.rsrp, g_st.rsrp != UNK);
    json_int_or_null(b, "rsrq", g_st.rsrq, g_st.rsrq != UNK);
    sbuf_adds(b, ",\"sinr\":");
    if (g_st.sinr10 != UNK) sbuf_printf(b, "%.1f", g_st.sinr10 / 10.0); else sbuf_adds(b, "null");
    json_int_or_null(b, "rssi", g_st.rssi, g_st.rssi != UNK);
    json_int_or_null(b, "bars", g_st.rsrp != UNK ? bars_for(g_st.rsrp) : 0, g_st.rsrp != UNK);
    sbuf_adds(b, ",\"registered\":");
    sbuf_adds(b, g_st.registered < 0 ? "null" : g_st.registered ? "true" : "false");
    sbuf_adds(b, ",\"ims\":null}");
    sbuf_printf(b, ",\"data\":{\"connected\":%s,\"ipv4\":", conn ? "true" : "false");
    sbuf_json_str(b, conn ? ip : NULL);
    sbuf_printf(b, "},\"agent\":{\"version\":\"%s\"", AGENT_VERSION);
    json_int_or_null(b, "rss_kb", rss, rss >= 0);
    sbuf_adds(b, ",\"store_dir\":");
    sbuf_json_str(b, store_dir());
    sbuf_printf(b, ",\"sms_count\":%d,\"call_count\":%d", store_sms_count(), store_call_count());
    json_int_or_null(b, "me_used", g_st.me_used, g_st.me_used >= 0);
    json_int_or_null(b, "me_total", g_st.me_total, g_st.me_total >= 0);
    if (g_status_extra) g_status_extra(b);
    sbuf_adds(b, "}}");
}

void backend_set_status_extra(backend_status_extra_fn fn) { g_status_extra = fn; }

/* ------------------------------------------------------------------ SMS in */

enum { ING_NEW, ING_DUP, ING_SKIP, ING_ERR };

static const char *storage_name(uint8_t s)
{
    return s == QMI_WMS_STORAGE_NV ? "NV(ME)" : s == QMI_WMS_STORAGE_UIM ? "UIM(SM)" : "?";
}

/* Decode + dedup + store one message payload. fmt is the WMS message
 * format; has_smsc says whether d starts with the SMSC address. */
static int ingest(uint8_t fmt, const uint8_t *d, unsigned len, int has_smsc, const char *src)
{
    char hex[2 * 300 + 1];
    if (len > 300) len = 300;
    pdu_hex(d, len, hex);
    const char *hexp = hex;
    long long now = (long long)time(NULL);

    if (fmt != QMI_WMS_FORMAT_GW_PP) {
        uint8_t tmp[301];
        tmp[0] = fmt;
        memcpy(tmp + 1, d, len);
        uint64_t h = pdu_hash(tmp, len + 1);
        if (store_seen(h)) { blog("SMS %s: format 0x%02X duplicate, skipped", src, fmt); return ING_DUP; }
        blog("SMS %s: unsupported format 0x%02X (%s), raw=%s", src, fmt,
             fmt == QMI_WMS_FORMAT_CDMA ? "3GPP2/CDMA" : "other", hex);
        const st_sms *m = store_add_sms(NULL, 0, now, TXT_UNSUPPORTED, 1, ST_RECEIVED, &h, 1, &hexp, 1);
        if (m) { blog("SMS stored id=%ld (unsupported format)", m->id); queue_sms(m); }
        return ING_NEW;
    }

    pdu_msg m;
    int rc = pdu_decode_deliver(d, len, has_smsc, &m);
    if (rc == -1 && !has_smsc) {              /* transfer-route: try the other SMSC convention */
        pdu_msg m2;
        if (pdu_decode_deliver(d, len, 1, &m2) == 0) {
            blog("SMS %s: decoded only WITH an SMSC prefix", src);
            m = m2;
            rc = 0;
        }
    }
    if (rc == -2) {
        blog("SMS %s: TP-MTI=%u is not SMS-DELIVER (stored MO / status report), skipped; raw=%s", src,
             m.first_octet & 3, hex);
        return ING_SKIP;
    }
    if (rc != 0) {
        uint64_t h = pdu_hash(d, len);
        if (store_seen(h)) return ING_DUP;
        blog("SMS %s: malformed PDU, storing placeholder; raw=%s", src, hex);
        const st_sms *s = store_add_sms(NULL, 0, now, TXT_MALFORMED, 1, ST_RECEIVED, &h, 1, &hexp, 1);
        if (s) queue_sms(s);
        return ING_NEW;
    }
    uint64_t h = pdu_hash(d + m.tpdu_off, len - m.tpdu_off);
    char peer[64];
    if ((m.addr_toa & 0x70) == 0x50) snprintf(peer, sizeof peer, "%s", m.addr);
    else pdu_norm_number(m.addr, peer, sizeof peer);
    long long ts = m.scts_utc > 0 ? m.scts_utc : now;
    blog("SMS %s: from=%s (raw %s toa=0x%02X) smsc=%s scts=20%02d-%02d-%02d %02d:%02d:%02d tz=%+d/4h "
         "pid=0x%02X dcs=0x%02X alphabet=%d concat=%s%u %u/%u%s hash=%016llx text=\"%s\"",
         src, peer, m.addr, m.addr_toa, m.smsc[0] ? m.smsc : "-", m.year % 100, m.mon, m.day, m.hour,
         m.min, m.sec, m.tz_quarters, m.pid, m.dcs, m.alphabet,
         m.has_concat ? (m.concat_ref16 ? "ref16=" : "ref8=") : "none ", m.concat_ref, m.concat_seq,
         m.concat_total, m.truncated ? " TRUNCATED-UD" : "", (unsigned long long)h, m.text);
    if (store_seen(h)) { blog("SMS %s: duplicate (hash already stored), skipped", src); return ING_DUP; }
    const st_sms *s;
    if (m.has_concat) {
        s = store_feed_part(peer, ts, m.text, m.concat_ref16, m.concat_ref, m.concat_total, m.concat_seq,
                            h, hex, mono_s());
        if (!s) {
            blog("SMS %s: part %u/%u of ref %u held for assembly (%d groups pending)", src, m.concat_seq,
                 m.concat_total, m.concat_ref, store_pending_groups());
            return ING_NEW;
        }
    } else {
        s = store_add_sms(peer, 0, ts, m.text, 1, ST_RECEIVED, &h, 1, &hexp, 1);
    }
    if (s) {
        blog("SMS stored id=%ld parts=%d from=%s", s->id, s->parts, s->peer ? s->peer : "-");
        queue_sms(s);
    }
    return ING_NEW;
}

static int raw_read(uint8_t storage, uint32_t idx, uint8_t mode, const char *src, int *ing)
{
    static uint8_t rbuf[1024];
    uint8_t req[16], sid[5] = {storage, (uint8_t)idx, (uint8_t)(idx >> 8), (uint8_t)(idx >> 16),
                               (uint8_t)(idx >> 24)};
    unsigned n = tlv_put(req, 0x01, sid, 5), rl;
    n += tlv_put(req + n, 0x10, &mode, 1);
    int rc = ql_req(QL_WMS, QMI_WMS_RAW_READ, req, n, rbuf, sizeof rbuf, &rl, REQ_TIMEOUT_MS);
    if (rc) {
        blog("WMS Raw Read %s#%u mode %u -> rc=%d%s", storage_name(storage), idx, mode, rc,
             rc == 49 || rc == 50 ? " (gone: probably already deleted by DJOneHub's AT+CMGD)" : "");
        if (g_verbose || rc > 0) log_tlv("  resp", rbuf, rl);
        return rc;
    }
    uint16_t vl;
    const uint8_t *v = tlv_find(rbuf, rl, 0x01, &vl);
    if (!v || vl < 4 || 4u + rd16(v + 2) > vl) { log_tlv("WMS Raw Read: bad response", rbuf, rl); return -1; }
    unsigned dl = rd16(v + 2);
    char hex[2 * 300 + 1];
    pdu_hex(v + 4, dl > 300 ? 300 : dl, hex);
    blog("WMS Raw Read %s#%u: tag=%u format=0x%02X len=%u data=%s", storage_name(storage), idx, v[0], v[1], dl, hex);
    *ing = ingest(v[1], v + 4, dl, 1, src);
    return 0;
}

static void on_wms_event_report(const uint8_t *b, unsigned len)
{
    uint16_t vl;
    const uint8_t *v;
    uint8_t mode = QMI_WMS_MODE_GW;
    int ims = -1;
    if ((v = tlv_find(b, len, 0x12, &vl)) && vl >= 1) mode = v[0];
    if ((v = tlv_find(b, len, 0x16, &vl)) && vl >= 1) ims = v[0];
    if ((v = tlv_find(b, len, 0x10, &vl)) && vl >= 5) {
        uint8_t storage = v[0];
        uint32_t idx = rd32(v + 1);
        blog("WMS new MT message: storage=%s index=%u mode=%u sms_on_ims=%d", storage_name(storage), idx, mode, ims);
        int ing = ING_ERR;
        raw_read(storage, idx, mode, "indication", &ing);
    }
    if ((v = tlv_find(b, len, 0x11, &vl)) && vl >= 8) {
        unsigned dl = rd16(v + 6);
        blog("WMS transfer-route MT: ack_indicator=%u transaction_id=%u format=0x%02X len=%u (not ACKed by djagent)",
             v[0], rd32(v + 1), v[5], dl);
        if (8u + dl <= vl) ingest(v[5], v + 8, dl, 0, "transfer-route");
        else blog("WMS transfer-route: length %u exceeds TLV (%u)", dl, vl);
    }
}

/* List Messages (mandatory TLV only; retry with a mode TLV on MissingArgument) */
static int list_messages(uint8_t storage, uint32_t *idx, uint8_t *tag, int cap)
{
    /* Request variants: 0 = storage TLV only (QMI_SPEC.md advice), 1 = plus
     * message_mode as TLV 0x11 (Qualcomm IDL), 2 = plus 0x12 (libqmi). The
     * first one that does not answer MissingArgument is remembered. */
    static int variant = 0;
    static const char *vname[3] = {"storage only", "storage + IDL mode TLV 0x11", "storage + libqmi mode TLV 0x12"};
    uint8_t req[16], md = QMI_WMS_MODE_GW;
    unsigned rl;
    int rc;
    for (;;) {
        unsigned n = tlv_put(req, 0x01, &storage, 1);
        if (variant == 1) n += tlv_put(req + n, 0x11, &md, 1);
        if (variant == 2) n += tlv_put(req + n, 0x12, &md, 1);
        rc = ql_req(QL_WMS, QMI_WMS_LIST_MESSAGES, req, n, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
        if (rc != QMI_ERR_MISSING_ARG || variant == 2) break;
        blog("WMS List Messages %s (%s) -> rc=17 MissingArgument, trying %s", storage_name(storage),
             vname[variant], vname[variant + 1]);
        variant++;
    }
    const char *variant_name = vname[variant];
    if (rc) { blog("WMS List Messages %s (%s) -> rc=%d", storage_name(storage), variant_name, rc); log_tlv("  resp", g_resp, rl); return -1; }
    uint16_t vl;
    const uint8_t *v = tlv_find(g_resp, rl, 0x01, &vl);
    if (!v || vl < 4) { log_tlv("WMS List Messages: no list TLV", g_resp, rl); return -1; }
    uint32_t cnt = rd32(v);
    int k = 0;
    for (uint32_t i = 0; i < cnt && 4u + 5 * (i + 1) <= vl && k < cap; i++, k++) {
        idx[k] = rd32(v + 4 + 5 * i);
        tag[k] = v[8 + 5 * i];
    }
    blog("WMS List Messages %s (%s): %u entries", storage_name(storage), variant_name, cnt);
    if (g_verbose) log_tlv("  resp", g_resp, rl);
    return k;
}

int bq_scan(void)
{
    static const uint8_t stores[2] = {QMI_WMS_STORAGE_NV, QMI_WMS_STORAGE_UIM};
    static uint32_t idx[512];
    static uint8_t tag[512];
    int total_new = 0;
    g_scan_pending = 0;
    if (!ql_up(QL_WMS)) { blog("scan: WMS not connected"); return 0; }
    for (int s = 0; s < 2; s++) {
        int n = list_messages(stores[s], idx, tag, 512);
        int c[4] = {0, 0, 0, 0}, mo = 0, fail = 0;
        for (int i = 0; i < n; i++) {
            if (tag[i] == 0x02 || tag[i] == 0x03) { mo++; continue; }   /* MO sent / not sent */
            int ing = ING_ERR;
            if (raw_read(stores[s], idx[i], QMI_WMS_MODE_GW, "scan", &ing)) { fail++; continue; }
            c[ing]++;
        }
        if (n >= 0)
            blog("scan %s: %d listed, %d new, %d duplicate, %d skipped, %d MO, %d read errors",
                 storage_name(stores[s]), n, c[ING_NEW], c[ING_DUP], c[ING_SKIP], mo, fail);
        total_new += c[ING_NEW];
    }
    return total_new;
}

/* ------------------------------------------------------------------ ME prune (opt-in) */

typedef struct { uint32_t idx; long long ts; } prune_cand;

static int cmp_cand(const void *a, const void *b)
{
    const prune_cand *x = a, *y = b;
    return x->ts < y->ts ? -1 : x->ts > y->ts;
}

static void maybe_prune_me(void)
{
    if (!g_prune) return;
    refresh_status();
    if (g_st.me_total <= 0 || g_st.me_used < 0 || g_st.me_used * 100 <= g_st.me_total * 80) return;
    static uint32_t idx[512];
    static uint8_t tag[512];
    static prune_cand cand[512];
    static uint8_t rbuf[1024];
    int n = list_messages(QMI_WMS_STORAGE_NV, idx, tag, 512), nc = 0;
    for (int i = 0; i < n; i++) {
        if (tag[i] > 1) continue;
        uint8_t req[16], sid[5] = {QMI_WMS_STORAGE_NV, (uint8_t)idx[i], (uint8_t)(idx[i] >> 8),
                                   (uint8_t)(idx[i] >> 16), (uint8_t)(idx[i] >> 24)}, md = QMI_WMS_MODE_GW;
        unsigned q = tlv_put(req, 0x01, sid, 5), rl;
        q += tlv_put(req + q, 0x10, &md, 1);
        if (ql_req(QL_WMS, QMI_WMS_RAW_READ, req, q, rbuf, sizeof rbuf, &rl, REQ_TIMEOUT_MS)) continue;
        uint16_t vl;
        const uint8_t *v = tlv_find(rbuf, rl, 0x01, &vl);
        if (!v || vl < 4 || 4u + rd16(v + 2) > vl || v[1] != QMI_WMS_FORMAT_GW_PP) continue;
        pdu_msg m;
        if (pdu_decode_deliver(v + 4, rd16(v + 2), 1, &m)) continue;
        if (!store_seen(pdu_hash(v + 4 + m.tpdu_off, rd16(v + 2) - m.tpdu_off))) continue;   /* not ours yet */
        cand[nc].idx = idx[i];
        cand[nc].ts = m.scts_utc;
        nc++;
    }
    qsort(cand, (size_t)nc, sizeof cand[0], cmp_cand);
    long target = g_st.me_total * 70 / 100, used = g_st.me_used;
    blog("ME prune: %ld/%ld used, %d stored candidates, target %ld", used, g_st.me_total, nc, target);
    for (int i = 0; i < nc && used > target; i++) {
        uint8_t req[24], st = QMI_WMS_STORAGE_NV, md = QMI_WMS_MODE_GW, ib[4];
        ib[0] = (uint8_t)cand[i].idx; ib[1] = (uint8_t)(cand[i].idx >> 8);
        ib[2] = (uint8_t)(cand[i].idx >> 16); ib[3] = (uint8_t)(cand[i].idx >> 24);
        unsigned q = tlv_put(req, 0x01, &st, 1), rl;
        q += tlv_put(req + q, 0x10, ib, 4);
        q += tlv_put(req + q, 0x12, &md, 1);
        int rc = ql_req(QL_WMS, QMI_WMS_DELETE, req, q, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
        blog("ME prune: delete NV#%u (scts %lld) -> rc=%d", cand[i].idx, cand[i].ts, rc);
        if (rc == 0) used--;
    }
    refresh_status();
}

/* ------------------------------------------------------------------ calls */

static struct {
    int used;
    uint8_t call_id;
    long store_id;          /* 0 until stored + "ringing" emitted */
    char number[64];
    int answered;
    long long start;
} g_ac[MAX_ACTIVE_CALLS];

static const char *call_state_name(uint8_t s)
{
    static const char *n[] = {"UNKNOWN", "ORIGINATION", "INCOMING", "CONVERSATION", "CC_IN_PROGRESS",
                              "ALERTING", "HOLD", "WAITING", "DISCONNECTING", "END", "SETUP", "PRE_ALERTING"};
    return s < sizeof n / sizeof n[0] ? n[s] : "?";
}

/* find the remote number for call_id in an All Call Status 0x10 TLV */
static int find_number(const uint8_t *v, uint16_t vl, uint8_t id, char *out, size_t cap, int *pi)
{
    if (!v || vl < 1) return 0;
    unsigned off = 1;
    for (unsigned k = 0; k < v[0]; k++) {
        if (off + 3 > vl) return 0;
        unsigned nl = v[off + 2];
        if (off + 3 + nl > vl) return 0;
        if (v[off] == id) {
            size_t m = nl < cap - 1 ? nl : cap - 1;
            memcpy(out, v + off + 3, m);
            out[m] = 0;
            *pi = v[off + 1];
            return 1;
        }
        off += 3 + nl;
    }
    return 0;
}

static void call_store_ringing(int i)
{
    const st_call *c = store_add_call(g_ac[i].number[0] ? g_ac[i].number : NULL, g_ac[i].start);
    if (!c) return;
    g_ac[i].store_id = c->id;
    blog("CALL stored id=%ld number=%s -> ringing", c->id, c->number ? c->number : "null");
    queue_call(c, "ringing");
}

static void call_end(int i)
{
    if (g_ac[i].store_id) {
        long long now = (long long)time(NULL);
        store_update_call(g_ac[i].store_id, g_ac[i].number[0] ? g_ac[i].number : NULL, now, g_ac[i].answered);
        const st_call *c = store_call_find(g_ac[i].store_id);
        if (c) {
            blog("CALL id=%ld ended (answered=%d)", c->id, g_ac[i].answered);
            queue_call(c, "ended");
        }
    }
    g_ac[i].used = 0;
}

static void on_all_call_status(const uint8_t *b, unsigned len)
{
    uint16_t cl, nl = 0;
    const uint8_t *ci = tlv_find(b, len, 0x01, &cl);
    const uint8_t *rn = tlv_find(b, len, 0x10, &nl);
    if (!ci || cl < 1) { blog("VOICE All Call Status without call info TLV"); return; }
    unsigned n = ci[0];
    if (1u + 7 * n > cl) { blog("VOICE All Call Status: %u calls but TLV is %u bytes", n, cl); return; }
    int present[MAX_ACTIVE_CALLS] = {0};
    long long now = (long long)time(NULL);
    for (unsigned k = 0; k < n; k++) {
        const uint8_t *e = ci + 1 + 7 * k;
        uint8_t id = e[0], state = e[1], type = e[2], dir = e[3], mode = e[4];
        char raw[96] = "", num[64] = "";
        int pi = -1, has = find_number(rn, nl, id, raw, sizeof raw, &pi);
        if (has && pi == 0 && raw[0]) pdu_norm_number(raw, num, sizeof num);
        blog("CALL id=%u state=%s(0x%02X) type=0x%02X dir=%s mode=0x%02X number_raw=%s pi=%d -> number=%s",
             id, call_state_name(state), state, type, dir == 2 ? "MT" : dir == 1 ? "MO" : "?", mode,
             has ? raw : "(absent)", pi, num[0] ? num : "null");
        if (dir != 2) continue;                       /* only incoming calls are recorded */
        int i;
        for (i = 0; i < MAX_ACTIVE_CALLS; i++) if (g_ac[i].used && g_ac[i].call_id == id) break;
        if (i == MAX_ACTIVE_CALLS) {
            for (i = 0; i < MAX_ACTIVE_CALLS && g_ac[i].used; i++) {}
            if (i == MAX_ACTIVE_CALLS) { blog("CALL table full, ignoring call id %u", id); continue; }
            memset(&g_ac[i], 0, sizeof g_ac[i]);
            g_ac[i].used = 1;
            g_ac[i].call_id = id;
            g_ac[i].start = now;
        }
        present[i] = 1;
        int number_changed = 0;
        if (num[0] && strcmp(num, g_ac[i].number)) {
            snprintf(g_ac[i].number, sizeof g_ac[i].number, "%s", num);
            number_changed = 1;
        }
        if (state == 0x03) g_ac[i].answered = 1;     /* CONVERSATION (someone else answered) */
        int alerting = state == 0x02 || state == 0x07 || state == 0x05;   /* INCOMING, WAITING, ALERTING */
        if (!g_ac[i].store_id && (alerting || g_ac[i].number[0] || state == 0x09)) {
            call_store_ringing(i);
        } else if (g_ac[i].store_id && number_changed && state != 0x09) {
            store_update_call(g_ac[i].store_id, g_ac[i].number, 0, g_ac[i].answered);
            const st_call *c = store_call_find(g_ac[i].store_id);
            if (c) queue_call(c, "ringing");
        }
        if (state == 0x09) call_end(i);
    }
    for (int i = 0; i < MAX_ACTIVE_CALLS; i++)
        if (g_ac[i].used && !present[i]) {
            blog("CALL id=%u vanished from the snapshot, treating as ended", g_ac[i].call_id);
            call_end(i);
        }
}

/* ------------------------------------------------------------------ registration */

static void wms_register(void)
{
    uint8_t req[8], one = 1;
    unsigned n = tlv_put(req, 0x10, &one, 1), rl;
    int rc = ql_req(QL_WMS, QMI_WMS_SET_EVENT_REPORT, req, n, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    char hex[64];
    pdu_hex(g_resp, rl > 24 ? 24 : rl, hex);
    blog("WMS Set Event Report (new MT message on) -> rc=%d, raw response %u bytes: %s", rc, rl, hex);
}

static void voice_register(void)
{
    uint8_t req[8], one = 1;
    unsigned n = tlv_put(req, 0x13, &one, 1), rl;
    int rc = ql_req(QL_VOICE, QMI_VOICE_INDICATION_REGISTER, req, n, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    char hex[64];
    pdu_hex(g_resp, rl > 24 ? 24 : rl, hex);
    blog("VOICE Indication Register (call events on) -> rc=%d%s, raw response %u bytes: %s", rc,
         rc == QMI_ERR_NO_EFFECT ? " (NoEffect = already on)" : "", rl, hex);
}

int bq_routes(sbuf *out)
{
    unsigned rl;
    int rc = ql_req(QL_WMS, QMI_WMS_GET_ROUTES, NULL, 0, g_resp, sizeof g_resp, &rl, REQ_TIMEOUT_MS);
    char d[1200];
    tlv_dump(g_resp, rl, d, sizeof d);
    sbuf_printf(out, "WMS Get Routes rc=%d raw: %s\n", rc, d);
    if (rc) return rc;
    uint16_t vl;
    const uint8_t *v = tlv_find(g_resp, rl, 0x01, &vl);
    if (v && vl >= 2) {
        unsigned cnt = rd16(v);
        static const char *act[] = {"discard", "store+notify", "transfer-only", "transfer+ack"};
        for (unsigned i = 0; i < cnt && 2u + 4 * (i + 1) <= vl; i++) {
            const uint8_t *e = v + 2 + 4 * i;
            sbuf_printf(out, "  route %u: type=%u(%s) class=%u storage=0x%02X(%s) action=%u(%s)\n", i, e[0],
                        e[0] == 0 ? "point-to-point" : "?", e[1], e[2], storage_name(e[2]), e[3],
                        e[3] < 4 ? act[e[3]] : "?");
        }
    }
    if ((v = tlv_find(g_resp, rl, 0x10, &vl)) && vl >= 1)
        sbuf_printf(out, "  transfer_status_report=%u\n", v[0]);
    return 0;
}

/* ------------------------------------------------------------------ backend.h */

int backend_init(const char *store_dir_)
{
    g_t0 = mono_s();
    const char *e;
    g_dryrun = (e = getenv("DJAGENT_DRYRUN_SEND")) && *e == '1';
    g_prune = (e = getenv("DJAGENT_PRUNE_ME")) && *e == '1';
    blog("djagent qmi backend %s starting (dryrun_send=%d prune_me=%d)", AGENT_VERSION, g_dryrun, g_prune);
    if (store_open(store_dir_)) return -1;
    if (ql_init(2000)) { blog("QMI libraries unusable"); store_close(); return -1; }
    if (ql_up(QL_WMS)) wms_register();
    if (ql_up(QL_VOICE)) voice_register();
    if (ql_up(QL_WMS)) {
        sbuf r = SBUF_INIT;
        bq_routes(&r);
        if (r.data) {                                 /* log line by line */
            char *save = NULL;
            for (char *l = strtok_r(r.data, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) blog("%s", l);
        }
        sbuf_free(&r);
    }
    refresh_status();                                 /* fill the status cache once */
    g_scan_pending = 1;
    g_next_status = mono_s() + STATUS_EVERY_S;
    return 0;
}

int backend_event_fd(void) { return ql_fd(); }

void backend_poll(backend_emit_fn emit, void *ctx)
{
    ql_ind *r;
    int got_sms = 0;
    while ((r = ql_next())) {
        /* NAS sends unsolicited indications every few seconds (signal/serving system);
         * logging them always would grow the tmpfs log by ~100 KB/hour. */
        if (g_verbose || r->svc != QL_NAS || r->msg_id == QL_MSG_SERVICE_ERROR) {
            log_tlv(r->msg_id == QL_MSG_SERVICE_ERROR ? "IND service-error" : "IND", r->data, r->len);
            blog("  ^ from %s msg_id=0x%04X", ql_name(r->svc), r->msg_id);
        }
        if (r->msg_id == QL_MSG_SERVICE_ERROR) {
            int err = 0;
            if (r->len >= sizeof err) memcpy(&err, r->data, sizeof err);
            blog("%s: QCCI error callback (error %d)", ql_name(r->svc), err);
        } else if (r->svc == QL_WMS && r->msg_id == QMI_WMS_EVENT_REPORT_IND) {
            on_wms_event_report(r->data, r->len);
            got_sms = 1;
        } else if (r->svc == QL_VOICE && r->msg_id == QMI_VOICE_ALL_CALL_STATUS_IND) {
            on_all_call_status(r->data, r->len);
        }
        free(r);
    }
    unsigned up = ql_tick();
    if (up & (1u << QL_WMS)) { wms_register(); g_scan_pending = 1; }
    if (up & (1u << QL_VOICE)) voice_register();
    if (g_scan_pending && ql_up(QL_WMS)) { bq_scan(); got_sms = 1; }
    if (got_sms) maybe_prune_me();
    store_flush_partials(mono_s(), PARTIAL_AGE_S, 0, on_partial, NULL);
    if (mono_s() >= g_next_status) {
        g_next_status = mono_s() + STATUS_EVERY_S;
        refresh_status();
        sbuf b = SBUF_INIT;
        backend_status_json(&b);
        queue_event("status", &b);
        sbuf_free(&b);
    }
    for (int i = 0; i < g_nev; i++) {
        if (emit) emit(g_evq[i].ev, g_evq[i].json, ctx);
        free(g_evq[i].json);
    }
    g_nev = 0;
}

static void list_json(sbuf *out, long since, int limit, int calls)
{
    if (limit <= 0) limit = 500;
    if (limit > 2000) limit = 2000;
    long last = 0;
    int n = 0;
    sbuf_adds(out, calls ? "{\"ok\":true,\"calls\":[" : "{\"ok\":true,\"messages\":[");
    int cnt = calls ? store_call_count() : store_sms_count();
    for (int i = 0; i < cnt && n < limit; i++) {
        long id = calls ? store_call_at(i)->id : store_sms_at(i)->id;
        if (id <= since) continue;
        if (n++) sbuf_adds(out, ",");
        if (calls) store_call_json(out, store_call_at(i), NULL);
        else store_sms_json(out, store_sms_at(i));
        last = id;
    }
    if (!n) last = since;
    sbuf_printf(out, "],\"last_id\":%ld}", last);
}

void backend_sms_list_json(sbuf *out, long since_id, int limit) { list_json(out, since_id, limit, 0); }
void backend_calls_json(sbuf *out, long since_id, int limit) { list_json(out, since_id, limit, 1); }

static void err_json(sbuf *out, const char *msg, long id)
{
    sbuf_adds(out, "{\"ok\":false,\"error\":");
    sbuf_json_str(out, msg);
    if (id > 0) sbuf_printf(out, ",\"id\":%ld", id);
    sbuf_adds(out, "}");
}

#define TXT_BAD_NUMBER "\xE5\x8F\xB7\xE7\xA0\x81\xE6\xA0\xBC\xE5\xBC\x8F\xE4\xB8\x8D\xE5\xAF\xB9"   /* 号码格式不对 */

/* to/body were validated by the HTTP layer (+?digits 3-20, valid UTF-8 1-1000
 * code points); re-checked cheaply here because tool_qmicli calls this too. */
int backend_sms_send(const char *to, const char *body, sbuf *out)
{
    size_t tl = to ? strlen(to) : 0;
    int ok_num = tl >= 3 && tl <= 20;
    for (size_t i = 0; ok_num && i < tl; i++)
        if (!((to[i] >= '0' && to[i] <= '9') || (to[i] == '+' && i == 0))) ok_num = 0;
    if (!ok_num) { err_json(out, TXT_BAD_NUMBER, 0); return 400; }
    if (!body || !*body) { err_json(out, "\xE6\xAD\xA3\xE6\x96\x87\xE4\xB8\xBA\xE7\xA9\xBA", 0); return 400; }  /* 正文为空 */

    pdu_part *parts = malloc(sizeof *parts * PDU_MAX_PARTS);
    if (!parts) { err_json(out, "out of memory", 0); return 500; }
    int alpha = 0;
    int np = pdu_encode_submit(to, body, 0, parts, PDU_MAX_PARTS, &alpha);
    if (np > 1) {
        uint8_t ref = store_next_concat_ref();
        np = pdu_encode_submit(to, body, ref, parts, PDU_MAX_PARTS, &alpha);
    }
    if (np < 0) {
        free(parts);
        err_json(out, np == -1 ? TXT_BAD_NUMBER :
                      np == -2 ? "\xE6\xAD\xA3\xE6\x96\x87\xE4\xB8\x8D\xE6\x98\xAF\xE6\x9C\x89\xE6\x95\x88\xE7\x9A\x84 UTF-8" : /* 正文不是有效的 UTF-8 */
                                 "\xE6\xAD\xA3\xE6\x96\x87\xE5\xA4\xAA\xE9\x95\xBF", 0);                                  /* 正文太长 */
        return 400;
    }
    char peer[64];
    pdu_norm_number(to, peer, sizeof peer);
    const st_sms *m = store_add_sms(peer, 1, (long long)time(NULL), body, np, ST_SENDING, NULL, 0, NULL, 0);
    if (!m) { free(parts); err_json(out, "\xE5\xAD\x98\xE5\x82\xA8\xE5\xA4\xB1\xE8\xB4\xA5", 0); return 500; }  /* 存储失败 */
    long id = m->id;
    blog("SEND id=%ld to=%s parts=%d alphabet=%s%s", id, to, np, alpha == PDU_ALPHA_GSM7 ? "GSM7" : "UCS2",
         g_dryrun ? " DRYRUN" : "");

    char errbuf[200] = "";
    int status = ST_SENT;
    if (g_dryrun) {
        for (int k = 0; k < np; k++) {
            char hex[2 * PDU_PART_MAX + 1];
            pdu_hex(parts[k].data, parts[k].len, hex);
            blog("DRYRUN Raw Send part %d/%d (format 0x06, %zu bytes): %s", k + 1, np, parts[k].len, hex);
        }
        status = ST_FAILED;
        snprintf(errbuf, sizeof errbuf, "DRYRUN \xE6\xA8\xA1\xE5\xBC\x8F\xEF\xBC\x9A\xE5\x8F\xAA\xE6\x89\x93\xE5\x8D\xB0 PDU"
                 "\xEF\xBC\x8C\xE6\x9C\xAA\xE5\xAE\x9E\xE9\x99\x85\xE5\x8F\x91\xE9\x80\x81");       /* DRYRUN 模式：只打印 PDU，未实际发送 */
    } else if (!ql_up(QL_WMS)) {
        status = ST_FAILED;
        snprintf(errbuf, sizeof errbuf, "\xE8\xB0\x83\xE5\x88\xB6\xE8\xA7\xA3\xE8\xB0\x83\xE5\x99\xA8\xE6\x9C\xAA\xE8\xBF\x9E\xE6\x8E\xA5");  /* 调制解调器未连接 */
    } else {
        struct timespec t0;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        for (int k = 0; k < np; k++) {
            struct timespec t1;
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long elapsed = (long)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
            long left = SEND_BUDGET_MS - elapsed;
            if (left < 1000) {
                status = ST_FAILED;
                snprintf(errbuf, sizeof errbuf, "\xE5\x8F\x91\xE9\x80\x81\xE8\xB6\x85\xE6\x97\xB6\xEF\xBC\x88\xE5\xB7\xB2\xE5\x8F\x91 %d/%d \xE6\xAE\xB5\xEF\xBC\x89", k, np);  /* 发送超时（已发 k/np 段） */
                break;
            }
            uint8_t req[8 + PDU_PART_MAX];
            req[0] = 0x01;
            req[1] = (uint8_t)(3 + parts[k].len);
            req[2] = (uint8_t)((3 + parts[k].len) >> 8);
            req[3] = QMI_WMS_FORMAT_GW_PP;
            req[4] = (uint8_t)parts[k].len;
            req[5] = (uint8_t)(parts[k].len >> 8);
            memcpy(req + 6, parts[k].data, parts[k].len);
            unsigned rl;
            int rc = ql_req(QL_WMS, QMI_WMS_RAW_SEND, req, 6 + (unsigned)parts[k].len, g_resp, sizeof g_resp,
                            &rl, (unsigned)(left < SEND_PART_MS ? left : SEND_PART_MS));
            char d[400];
            tlv_dump(g_resp, rl, d, sizeof d);
            blog("WMS Raw Send part %d/%d -> rc=%d resp: %s", k + 1, np, rc, d);
            if (rc) {
                status = ST_FAILED;
                uint16_t vl;
                const uint8_t *v = tlv_find(g_resp, rl, 0x12, &vl);   /* GSM/WCDMA cause: rp u16, tp u8 */
                if (rc < 0)
                    snprintf(errbuf, sizeof errbuf, "\xE8\xB0\x83\xE5\x88\xB6\xE8\xA7\xA3\xE8\xB0\x83\xE5\x99\xA8\xE6\x97\xA0\xE5\x93\x8D\xE5\xBA\x94\xEF\xBC\x88QCCI %d\xEF\xBC\x89", rc);  /* 调制解调器无响应（QCCI n） */
                else if (v && vl >= 3)
                    snprintf(errbuf, sizeof errbuf, "\xE5\x8F\x91\xE9\x80\x81\xE5\xA4\xB1\xE8\xB4\xA5\xEF\xBC\x88QMI %d\xEF\xBC\x8CRP cause %u\xEF\xBC\x8CTP cause %u\xEF\xBC\x89", rc, rd16(v), v[2]);  /* 发送失败（QMI n，RP cause，TP cause） */
                else
                    snprintf(errbuf, sizeof errbuf, "\xE5\x8F\x91\xE9\x80\x81\xE5\xA4\xB1\xE8\xB4\xA5\xEF\xBC\x88QMI %d\xEF\xBC\x89", rc);  /* 发送失败（QMI n） */
                if (k > 0) {
                    size_t l = strlen(errbuf);
                    snprintf(errbuf + l, sizeof errbuf - l, " %d/%d", k, np);
                }
                break;
            }
        }
    }
    free(parts);
    store_set_sms_status(id, status);
    m = store_sms_find(id);
    if (m) queue_sms(m);
    if (status == ST_SENT) {
        sbuf_printf(out, "{\"ok\":true,\"id\":%ld}", id);
        return 200;
    }
    err_json(out, errbuf, id);
    return 502;
}

int backend_sms_delete(const long *ids, int n, sbuf *out)
{
    int d = store_delete_sms(ids, n);
    sbuf_printf(out, "{\"ok\":true,\"deleted\":%d}", d);
    return 200;
}

void backend_shutdown(void)
{
    blog("backend shutdown");
    ql_shutdown();
    store_close();
    for (int i = 0; i < g_nev; i++) free(g_evq[i].json);
    g_nev = 0;
}
