/* pdu.c — see pdu.h. References: 3GPP TS 23.040 (PDU layout, UDH, SCTS) and
 * TS 23.038 (DCS, GSM 7-bit default alphabet + extension table). The decoder
 * started from QMI_SPEC.md appendix B and was reworked: SUBMIT decoding,
 * lenient UD truncation, SCTS validation + UTC conversion, lone-surrogate and
 * 8-bit handling, concat sanity checks. */
#include "pdu.h"

#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------ GSM 7-bit */

/* Default alphabet -> Unicode (Unicode GSM0338.TXT). 0x1B is the escape to
 * the extension table; the table value (NBSP) is only used for "ESC ESC". */
static const uint16_t gsm7_base[128] = {
    0x0040, 0x00A3, 0x0024, 0x00A5, 0x00E8, 0x00E9, 0x00F9, 0x00EC,
    0x00F2, 0x00E7, 0x000A, 0x00D8, 0x00F8, 0x000D, 0x00C5, 0x00E5,
    0x0394, 0x005F, 0x03A6, 0x0393, 0x039B, 0x03A9, 0x03A0, 0x03A8,
    0x03A3, 0x0398, 0x039E, 0x00A0, 0x00C6, 0x00E6, 0x00DF, 0x00C9,
    0x0020, 0x0021, 0x0022, 0x0023, 0x00A4, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x00A1, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005A, 0x00C4, 0x00D6, 0x00D1, 0x00DC, 0x00A7,
    0x00BF, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007A, 0x00E4, 0x00F6, 0x00F1, 0x00FC, 0x00E0,
};

static const struct { uint8_t code; uint16_t cp; } gsm7_ext_tab[] = {
    {0x0A, 0x000C}, {0x14, 0x005E}, {0x28, 0x007B}, {0x29, 0x007D},
    {0x2F, 0x005C}, {0x3C, 0x005B}, {0x3D, 0x007E}, {0x3E, 0x005D},
    {0x40, 0x007C}, {0x65, 0x20AC},
};

static uint16_t gsm7_ext_to_cp(uint8_t c)
{
    for (size_t i = 0; i < sizeof gsm7_ext_tab / sizeof gsm7_ext_tab[0]; i++)
        if (gsm7_ext_tab[i].code == c) return gsm7_ext_tab[i].cp;
    /* TS 23.038 6.2.1.1: undefined extension codes show the default char */
    return gsm7_base[c & 0x7F];
}

static int gsm7_base_index(uint32_t cp)
{
    if (cp == 0x00C7) return 0x09;   /* GSM0338.TXT note: 0x09 shown as capital C-cedilla */
    for (int i = 0; i < 128; i++)
        if (i != 0x1B && gsm7_base[i] == cp) return i;
    return -1;
}

static int gsm7_ext_index(uint32_t cp)
{
    for (size_t i = 0; i < sizeof gsm7_ext_tab / sizeof gsm7_ext_tab[0]; i++)
        if (gsm7_ext_tab[i].cp == cp) return gsm7_ext_tab[i].code;
    return -1;
}

/* ------------------------------------------------------------ UTF-8 */

static size_t utf8_put(char *o, size_t cap, size_t pos, uint32_t cp)
{
    unsigned char b[4];
    size_t n;
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) cp = 0xFFFD;
    if (cp < 0x80)         { b[0] = (unsigned char)cp; n = 1; }
    else if (cp < 0x800)   { b[0] = (unsigned char)(0xC0 | (cp >> 6)); b[1] = (unsigned char)(0x80 | (cp & 0x3F)); n = 2; }
    else if (cp < 0x10000) { b[0] = (unsigned char)(0xE0 | (cp >> 12)); b[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
                             b[2] = (unsigned char)(0x80 | (cp & 0x3F)); n = 3; }
    else                   { b[0] = (unsigned char)(0xF0 | (cp >> 18)); b[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
                             b[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F)); b[3] = (unsigned char)(0x80 | (cp & 0x3F)); n = 4; }
    if (pos + n + 1 > cap) return pos;   /* no room: drop, keep NUL */
    memcpy(o + pos, b, n);
    o[pos + n] = 0;
    return pos + n;
}

/* Strict UTF-8 decode of one code point at s[*i]. Returns cp or -1. */
static long utf8_next(const unsigned char *s, size_t n, size_t *i)
{
    size_t k = *i;
    unsigned c = s[k];
    uint32_t cp;
    int extra;
    if (c < 0x80) { *i = k + 1; return c; }
    if (c >= 0xC2 && c <= 0xDF) { cp = c & 0x1F; extra = 1; }
    else if (c >= 0xE0 && c <= 0xEF) { cp = c & 0x0F; extra = 2; }
    else if (c >= 0xF0 && c <= 0xF4) { cp = c & 0x07; extra = 3; }
    else return -1;
    if (k + (size_t)extra >= n) return -1;
    for (int j = 1; j <= extra; j++) {
        unsigned cc = s[k + (size_t)j];
        if ((cc & 0xC0) != 0x80) return -1;
        cp = (cp << 6) | (cc & 0x3F);
    }
    if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return -1;
    *i = k + 1 + (size_t)extra;
    return (long)cp;
}

static int utf8_valid_text(const uint8_t *p, size_t n)
{
    size_t i = 0;
    while (i < n) {
        if (p[i] == 0) return 0;
        if (utf8_next(p, n, &i) < 0) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------ helpers */

/* Unpack nsept septets starting at bit start_bit (LSB-first, 23.038
 * 6.1.2.1.1) and convert to UTF-8. Stops early at the end of the buffer. */
static size_t gsm7_unpack_utf8(const uint8_t *b, size_t blen, size_t start_bit, size_t nsept,
                               char *out, size_t cap)
{
    size_t pos = 0;
    int esc = 0;
    if (cap) out[0] = 0;
    for (size_t k = 0; k < nsept; k++) {
        size_t bit = start_bit + 7 * k, i = bit >> 3;
        unsigned s = (unsigned)(bit & 7), v;
        if (bit + 7 > blen * 8) break;
        v = (unsigned)b[i] >> s;
        if (s > 1) v |= (unsigned)b[i + 1] << (8 - s);
        v &= 0x7F;
        if (esc) { pos = utf8_put(out, cap, pos, gsm7_ext_to_cp((uint8_t)v)); esc = 0; }
        else if (v == 0x1B) esc = 1;
        else pos = utf8_put(out, cap, pos, gsm7_base[v]);
    }
    if (esc) pos = utf8_put(out, cap, pos, 0x20);   /* lone trailing ESC shows as space */
    return pos;
}

static void bcd_to_str(const uint8_t *p, size_t ndigits, char *out, size_t cap)
{
    static const char map[] = "0123456789*#abc";
    size_t o = 0;
    for (size_t i = 0; i < ndigits && o + 1 < cap; i++) {
        unsigned nib = (i & 1) ? (p[i / 2] >> 4) : (p[i / 2] & 0x0F);
        if (nib == 0x0F) break;
        out[o++] = map[nib];
    }
    if (cap) out[o] = 0;
}

static int bcd2(uint8_t b, int *ok)
{
    int lo = b & 0x0F, hi = b >> 4;
    if (lo > 9 || hi > 9) *ok = 0;
    return lo * 10 + hi;
}

long long pdu_civil_to_epoch(int y, int mon, int d, int h, int mi, int s)
{
    /* days_from_civil (H. Hinnant), valid for any year */
    unsigned m = (unsigned)mon;
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + (long long)doe - 719468;
    return days * 86400 + h * 3600 + mi * 60 + s;
}

static int dcs_alphabet(uint8_t dcs)
{
    uint8_t g = dcs >> 4;
    if (g <= 0x07) {                     /* 00xx general, 01xx auto-deletion */
        if (dcs & 0x20) return PDU_ALPHA_COMPRESSED;
        switch ((dcs >> 2) & 3) {
        case 1: return PDU_ALPHA_8BIT;
        case 2: return PDU_ALPHA_UCS2;
        default: return PDU_ALPHA_GSM7;  /* 11 reserved -> default alphabet */
        }
    }
    if (g == 0x0E) return PDU_ALPHA_UCS2;            /* MWI store, UCS2 */
    if (g == 0x0F) return (dcs & 0x04) ? PDU_ALPHA_8BIT : PDU_ALPHA_GSM7;
    return PDU_ALPHA_GSM7;               /* 1000..1011 reserved, 1100/1101 MWI */
}

static int decode_smsc(const uint8_t *p, size_t n, pdu_msg *m, size_t *i)
{
    if (n < 1) return -1;
    uint8_t sl = p[0];
    if ((size_t)1 + sl > n) return -1;
    if (sl >= 2) {
        size_t o = 0;
        if ((p[1] & 0x70) == 0x10) m->smsc[o++] = '+';
        bcd_to_str(p + 2, (size_t)(sl - 1) * 2, m->smsc + o, sizeof m->smsc - o);
    }
    *i = (size_t)1 + sl;
    return 0;
}

static int decode_addr(const uint8_t *p, size_t n, size_t *pi, pdu_msg *m)
{
    size_t i = *pi;
    if (i + 2 > n) return -1;
    uint8_t alen = p[i++], toa = p[i++];
    size_t bytes = ((size_t)alen + 1) / 2;
    if (i + bytes > n) return -1;
    m->addr_toa = toa;
    if ((toa & 0x70) == 0x50) {          /* TON 101: alphanumeric, GSM 7-bit packed */
        gsm7_unpack_utf8(p + i, bytes, 0, (size_t)alen * 4 / 7, m->addr, sizeof m->addr);
    } else {
        size_t o = 0;
        if ((toa & 0x70) == 0x10 && alen) m->addr[o++] = '+';
        bcd_to_str(p + i, alen, m->addr + o, sizeof m->addr - o);
    }
    *pi = i + bytes;
    return 0;
}

static void put_ascii(pdu_msg *m, const char *s)
{
    size_t l = strlen(s);
    if (l >= sizeof m->text) l = sizeof m->text - 1;
    memcpy(m->text, s, l);
    m->text[l] = 0;
    m->text_len = l;
}

/* TP-UDL + TP-UD at p[i..n). */
static int decode_ud(const uint8_t *p, size_t n, size_t i, int udhi, pdu_msg *m)
{
    if (i >= n) return -1;
    uint8_t udl = p[i++];
    const uint8_t *ud = p + i;
    size_t avail = n - i;
    size_t udbytes = (m->alphabet == PDU_ALPHA_GSM7) ? ((size_t)udl * 7 + 7) / 8 : udl;
    if (udbytes > avail) { m->truncated = 1; udbytes = avail; }

    size_t hdr = 0;
    if (udhi) {
        if (udbytes < 1) return -1;
        hdr = (size_t)ud[0] + 1;
        if (hdr > udbytes) return -1;
        for (size_t j = 1; j + 2 <= hdr;) {
            uint8_t iei = ud[j], iedl = ud[j + 1];
            if (j + 2 + iedl > hdr) break;
            const uint8_t *d = ud + j + 2;
            if (iei == 0x00 && iedl == 3) {
                m->has_concat = 1; m->concat_ref16 = 0;
                m->concat_ref = d[0]; m->concat_total = d[1]; m->concat_seq = d[2];
            } else if (iei == 0x08 && iedl == 4) {
                m->has_concat = 1; m->concat_ref16 = 1;
                m->concat_ref = (uint16_t)((d[0] << 8) | d[1]);
                m->concat_total = d[2]; m->concat_seq = d[3];
            }
            j += 2 + (size_t)iedl;
        }
        /* nonsense or single-part concat headers: treat as a plain message */
        if (m->has_concat && (m->concat_total < 2 || m->concat_seq < 1 ||
                              m->concat_seq > m->concat_total))
            m->has_concat = 0;
    }

    switch (m->alphabet) {
    case PDU_ALPHA_GSM7: {
        size_t hsept = (hdr * 8 + 6) / 7;          /* header incl. fill bits, in septets */
        if (udl < hsept) return -1;
        m->text_len = gsm7_unpack_utf8(ud, udbytes, hsept * 7, (size_t)udl - hsept,
                                       m->text, sizeof m->text);
        break;
    }
    case PDU_ALPHA_UCS2: {
        size_t end = udbytes, pos = 0;
        if (end < hdr) return -1;
        end = hdr + ((end - hdr) & ~(size_t)1);    /* odd byte count: drop the last */
        for (size_t k = hdr; k + 2 <= end; k += 2) {
            uint32_t cu = ((uint32_t)ud[k] << 8) | ud[k + 1];
            if (cu >= 0xD800 && cu <= 0xDBFF) {
                uint32_t lo = (k + 4 <= end) ? (((uint32_t)ud[k + 2] << 8) | ud[k + 3]) : 0;
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    cu = 0x10000 + ((cu - 0xD800) << 10) + (lo - 0xDC00);
                    k += 2;
                } else {
                    cu = 0xFFFD;
                }
            } else if (cu >= 0xDC00 && cu <= 0xDFFF) {
                cu = 0xFFFD;
            }
            pos = utf8_put(m->text, sizeof m->text, pos, cu);
        }
        m->text_len = pos;
        break;
    }
    case PDU_ALPHA_8BIT: {
        if (udbytes < hdr) return -1;
        const uint8_t *d = ud + hdr;
        size_t dl = udbytes - hdr, pos = 0;
        if (utf8_valid_text(d, dl) && dl < sizeof m->text) {
            memcpy(m->text, d, dl);
            m->text[dl] = 0;
            pos = dl;
        } else {
            m->text[0] = 0;
            for (size_t k = 0; k < dl; k++) pos = utf8_put(m->text, sizeof m->text, pos, d[k]);  /* Latin-1 */
        }
        m->text_len = pos;
        break;
    }
    default:
        put_ascii(m, "[\xE5\x8E\x8B\xE7\xBC\xA9\xE7\xBC\x96\xE7\xA0\x81\xE7\x9F\xAD\xE4\xBF\xA1\xEF\xBC\x8C"
                     "\xE6\x97\xA0\xE6\xB3\x95\xE8\xA7\xA3\xE7\xA0\x81]");   /* [压缩编码短信，无法解码] */
        break;
    }
    return 0;
}

int pdu_decode_deliver(const uint8_t *p, size_t n, int has_smsc, pdu_msg *m)
{
    size_t i = 0;
    memset(m, 0, sizeof *m);
    if (has_smsc && decode_smsc(p, n, m, &i)) return -1;
    m->tpdu_off = i;
    if (i + 1 > n) return -1;
    uint8_t fo = p[i++];
    m->first_octet = fo;
    if ((fo & 0x03) != 0x00) return -2;
    if (decode_addr(p, n, &i, m)) return -1;
    if (i + 10 > n) return -1;                     /* PID DCS SCTS(7) UDL */
    m->pid = p[i++];
    m->dcs = p[i++];
    int ok = 1;
    m->year = 2000 + bcd2(p[i], &ok);
    m->mon  = bcd2(p[i + 1], &ok);
    m->day  = bcd2(p[i + 2], &ok);
    m->hour = bcd2(p[i + 3], &ok);
    m->min  = bcd2(p[i + 4], &ok);
    m->sec  = bcd2(p[i + 5], &ok);
    uint8_t tz = p[i + 6];
    if ((tz >> 4) > 9) ok = 0;
    m->tz_quarters = ((tz & 0x07) * 10 + (tz >> 4)) * ((tz & 0x08) ? -1 : 1);
    i += 7;
    if (ok && m->mon >= 1 && m->mon <= 12 && m->day >= 1 && m->day <= 31 && m->hour < 24 &&
        m->min < 60 && m->sec < 60 && m->tz_quarters >= -79 && m->tz_quarters <= 79)
        m->scts_utc = pdu_civil_to_epoch(m->year, m->mon, m->day, m->hour, m->min, m->sec) -
                      (long long)m->tz_quarters * 15 * 60;
    m->alphabet = dcs_alphabet(m->dcs);
    return decode_ud(p, n, i, (fo & 0x40) != 0, m);
}

int pdu_decode_submit(const uint8_t *p, size_t n, int has_smsc, pdu_msg *m)
{
    size_t i = 0;
    memset(m, 0, sizeof *m);
    if (has_smsc && decode_smsc(p, n, m, &i)) return -1;
    m->tpdu_off = i;
    if (i + 2 > n) return -1;
    uint8_t fo = p[i++];
    m->first_octet = fo;
    if ((fo & 0x03) != 0x01) return -2;
    m->mr = p[i++];
    if (decode_addr(p, n, &i, m)) return -1;
    if (i + 2 > n) return -1;
    m->pid = p[i++];
    m->dcs = p[i++];
    switch ((fo >> 3) & 3) {                       /* TP-VPF */
    case 2: i += 1; break;                         /* relative */
    case 1: case 3: i += 7; break;                 /* enhanced / absolute */
    default: break;
    }
    if (i >= n) return -1;
    m->alphabet = dcs_alphabet(m->dcs);
    return decode_ud(p, n, i, (fo & 0x40) != 0, m);
}

/* ------------------------------------------------------------ encoder */

#define SEPT_CAP (PDU_MAX_PARTS * 160)
#define U16_CAP  (PDU_MAX_PARTS * 70)

static void pack7(uint8_t *ud, size_t start_bit, const uint8_t *sept, size_t ns)
{
    for (size_t k = 0; k < ns; k++) {
        size_t bit = start_bit + 7 * k, i = bit >> 3;
        unsigned s = (unsigned)(bit & 7), v = sept[k] & 0x7F;
        ud[i] |= (uint8_t)(v << s);
        if (s > 1) ud[i + 1] |= (uint8_t)(v >> (8 - s));
    }
}

static size_t build_submit(uint8_t *d, const char *digits, size_t nd, int intl, int udh,
                           uint8_t ref, uint8_t total, uint8_t seq, int alpha,
                           const uint8_t *sept, size_t ns, const uint16_t *u, size_t nu)
{
    size_t i = 0;
    d[i++] = 0x00;                                 /* no SMSC: use the SIM default */
    d[i++] = (uint8_t)(0x01 | 0x10 | (udh ? 0x40 : 0));   /* SUBMIT, VPF relative, UDHI */
    d[i++] = 0x00;                                 /* TP-MR: modem assigns */
    d[i++] = (uint8_t)nd;
    d[i++] = intl ? 0x91 : 0x81;
    for (size_t k = 0; k < nd; k += 2) {
        uint8_t lo = (uint8_t)(digits[k] - '0');
        uint8_t hi = (k + 1 < nd) ? (uint8_t)(digits[k + 1] - '0') : 0x0F;
        d[i++] = (uint8_t)(lo | (hi << 4));
    }
    d[i++] = 0x00;                                 /* TP-PID */
    d[i++] = alpha == PDU_ALPHA_GSM7 ? 0x00 : 0x08;
    d[i++] = 0xA7;                                 /* TP-VP: 24 h */
    uint8_t *udl = &d[i++];
    uint8_t *ud = &d[i];
    size_t hl = 0;
    if (udh) {
        static const uint8_t h0[3] = {0x05, 0x00, 0x03};
        memcpy(ud, h0, 3);
        ud[3] = ref; ud[4] = total; ud[5] = seq;
        hl = 6;
    }
    if (alpha == PDU_ALPHA_GSM7) {
        size_t hsept = udh ? 7 : 0;                /* 6 header bytes = 48 bits -> 7 septets */
        size_t total_sept = hsept + ns;
        size_t bytes = (total_sept * 7 + 7) / 8;
        memset(ud + hl, 0, bytes - hl);
        pack7(ud, hsept * 7, sept, ns);
        *udl = (uint8_t)total_sept;
        i += bytes;
    } else {
        for (size_t k = 0; k < nu; k++) {
            ud[hl + 2 * k] = (uint8_t)(u[k] >> 8);
            ud[hl + 2 * k + 1] = (uint8_t)u[k];
        }
        *udl = (uint8_t)(hl + 2 * nu);
        i += hl + 2 * nu;
    }
    return i;
}

int pdu_encode_submit(const char *to, const char *utf8, uint8_t ref,
                      pdu_part *parts, int max_parts, int *alphabet_out)
{
    static uint8_t sept[SEPT_CAP];                 /* main-thread only; keeps the stack small */
    static uint16_t u16[U16_CAP];
    if (!to || !utf8) return -2;
    int intl = 0;
    const char *digits = to;
    if (*digits == '+') { intl = 1; digits++; }
    size_t nd = strlen(digits);
    if (nd < 1 || nd > 20) return -1;
    for (size_t k = 0; k < nd; k++)
        if (digits[k] < '0' || digits[k] > '9') return -1;

    const unsigned char *s = (const unsigned char *)utf8;
    size_t n = strlen(utf8), i = 0, ns = 0, nu = 0, nchars = 0;
    int gsm = 1, overflow = 0;
    while (i < n) {
        long cp = utf8_next(s, n, &i);
        if (cp < 0) return -2;
        nchars++;
        if (gsm) {
            int g = gsm7_base_index((uint32_t)cp);
            if (g >= 0) {
                if (ns + 1 > SEPT_CAP) overflow |= 1; else sept[ns++] = (uint8_t)g;
            } else if ((g = gsm7_ext_index((uint32_t)cp)) >= 0) {
                if (ns + 2 > SEPT_CAP) overflow |= 1; else { sept[ns++] = 0x1B; sept[ns++] = (uint8_t)g; }
            } else {
                gsm = 0;
            }
        }
        if (cp >= 0x10000) {
            if (nu + 2 > U16_CAP) overflow |= 2;
            else {
                uint32_t v = (uint32_t)cp - 0x10000;
                u16[nu++] = (uint16_t)(0xD800 | (v >> 10));
                u16[nu++] = (uint16_t)(0xDC00 | (v & 0x3FF));
            }
        } else {
            if (nu + 1 > U16_CAP) overflow |= 2; else u16[nu++] = (uint16_t)cp;
        }
    }
    if (!nchars) return -2;
    if ((gsm && (overflow & 1)) || (!gsm && (overflow & 2))) return -3;

    int alpha = gsm ? PDU_ALPHA_GSM7 : PDU_ALPHA_UCS2;
    size_t len = gsm ? ns : nu;
    size_t single = gsm ? 160 : 70, chunk = gsm ? 153 : 67;
    /* chunk boundaries: never split ESC+code (GSM7) or a surrogate pair (UCS2) */
    size_t starts[PDU_MAX_PARTS + 1];
    int np = 0;
    if (len <= single) {
        starts[0] = 0; starts[1] = len; np = 1;
    } else {
        size_t pos = 0;
        while (pos < len) {
            if (np >= max_parts || np >= PDU_MAX_PARTS || np >= 255) return -3;
            size_t end = pos + chunk < len ? pos + chunk : len;
            if (end < len) {
                if (gsm && sept[end - 1] == 0x1B) end--;
                if (!gsm && u16[end - 1] >= 0xD800 && u16[end - 1] <= 0xDBFF) end--;
            }
            starts[np++] = pos;
            pos = end;
        }
        starts[np] = len;
    }
    if (np > max_parts) return -3;
    for (int k = 0; k < np; k++) {
        size_t a = starts[k], b = starts[k + 1];
        parts[k].len = build_submit(parts[k].data, digits, nd, intl, np > 1, ref, (uint8_t)np,
                                    (uint8_t)(k + 1), alpha,
                                    gsm ? sept + a : NULL, gsm ? b - a : 0,
                                    gsm ? NULL : u16 + a, gsm ? 0 : b - a);
    }
    if (alphabet_out) *alphabet_out = alpha;
    return np;
}

/* ------------------------------------------------------------ misc */

uint64_t pdu_hash(const uint8_t *p, size_t n)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ULL; }
    return h ? h : 1;
}

void pdu_hex(const uint8_t *p, size_t n, char *out)
{
    static const char hx[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) { out[2 * i] = hx[p[i] >> 4]; out[2 * i + 1] = hx[p[i] & 15]; }
    out[2 * n] = 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int pdu_unhex(const char *hex, uint8_t *out, size_t cap)
{
    size_t n = 0;
    while (*hex) {
        if (*hex == ' ') { hex++; continue; }
        int a = hexval(hex[0]), b = a >= 0 && hex[1] ? hexval(hex[1]) : -1;
        if (a < 0 || b < 0 || n >= cap) return -1;
        out[n++] = (uint8_t)(a << 4 | b);
        hex += 2;
    }
    return (int)n;
}

static int starts_ci(const char *s, const char *pre)
{
    for (; *pre; s++, pre++) {
        char c = *s;
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != *pre) return 0;
    }
    return 1;
}

void pdu_norm_number(const char *in, char *out, size_t cap)
{
    char t[64];
    size_t n = 0;
    if (!cap) return;
    out[0] = 0;
    if (!in) return;
    if (starts_ci(in, "tel:")) in += 4;
    else if (starts_ci(in, "sips:")) in += 5;
    else if (starts_ci(in, "sip:")) in += 4;
    int digits_only = 1;
    for (const char *p = in; *p && *p != '@' && *p != ';' && n + 1 < sizeof t; p++) {
        if (*p == ' ' || *p == '-' || *p == '(' || *p == ')' || *p == '.') continue;
        if (!((*p >= '0' && *p <= '9') || (*p == '+' && n == 0))) digits_only = 0;
        t[n++] = *p;
    }
    t[n] = 0;
    if (!digits_only) {                     /* alphanumeric: keep verbatim */
        snprintf(out, cap, "%s", in);
        return;
    }
    const char *d = t;
    if (d[0] == '0' && d[1] == '0' && d[2]) { snprintf(out, cap, "+%s", d + 2); return; }
    if (d[0] != '+' && n == 13 && d[0] == '8' && d[1] == '6' && d[2] == '1') {
        snprintf(out, cap, "+%s", d);
        return;
    }
    if (d[0] != '+' && n == 11 && d[0] == '1') { snprintf(out, cap, "+86%s", d); return; }
    snprintf(out, cap, "%s", d);
}
