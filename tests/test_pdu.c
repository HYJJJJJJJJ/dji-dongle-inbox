/* test_pdu.c — macOS unit tests for src/pdu.c.
 *   cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I src \
 *      tests/test_pdu.c src/pdu.c -o out/test_pdu && out/test_pdu */
#include "pdu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail, g_pass;

#define CHECK(cond, ...) do { \
    if (cond) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static int unhex(const char *h, uint8_t *b, size_t cap)
{
    int n = pdu_unhex(h, b, cap);
    if (n < 0) { printf("bad hex in test: %s\n", h); exit(2); }
    return n;
}

static void t_deliver(const char *name, const char *hex, int has_smsc, int want_rc,
                      const char *smsc, const char *addr, const char *text, long long scts_utc)
{
    uint8_t b[400];
    pdu_msg m;
    int n = unhex(hex, b, sizeof b);
    int rc = pdu_decode_deliver(b, (size_t)n, has_smsc, &m);
    CHECK(rc == want_rc, "%s: rc=%d want %d", name, rc, want_rc);
    if (rc || want_rc) return;
    if (smsc) CHECK(!strcmp(m.smsc, smsc), "%s: smsc '%s' want '%s'", name, m.smsc, smsc);
    if (addr) CHECK(!strcmp(m.addr, addr), "%s: addr '%s' want '%s'", name, m.addr, addr);
    if (text) CHECK(!strcmp(m.text, text), "%s: text '%s' want '%s'", name, m.text, text);
    if (scts_utc >= 0) CHECK(m.scts_utc == scts_utc, "%s: scts_utc %lld want %lld", name, m.scts_utc, scts_utc);
    printf("ok   %-28s addr=%s text=%s scts_utc=%lld tz=%d concat=%d/%u/%u/%u\n", name, m.addr, m.text,
           m.scts_utc, m.tz_quarters, m.has_concat, m.concat_ref, m.concat_total, m.concat_seq);
}

static void test_vectors(void)
{
    /* QMI_SPEC.md 4.8 #1: UCS2 + SMSC; 2026-12-18 15:30:45 +08 = 07:30:45Z */
    t_deliver("ucs2+smsc", "0891683108200005F0 04 0581 0180F6 00 08 62218151035423 04 4F60597D",
              1, 0, "+8613800200500", "10086", "你好", 1797579045LL);
    /* #2: GSM7, no SMSC (transfer-route), international sender */
    t_deliver("gsm7 no-smsc intl", "04 0D91 683108200005F0 00 00 62218151035423 0A E8329BFD4697D9EC37",
              0, 0, NULL, "+8613800200500", "hellohello", 1797579045LL);
    /* classic public example (SMSC +31624000000), "How are you?", tz byte 0x08 = -0 */
    t_deliver("gsm7 classic", "07911326040000F0040B911346610089F60000208062917314080CC8F71D14969741F977FD07",
              1, 0, "+31624000000", "+31641600986", "How are you?", 1030390661LL);
    /* #3: GSM7 + UDH IEI 00 ref A7 2/1, text at bit 49 (independently packed in Python) */
    {
        uint8_t b[200]; pdu_msg m;
        int n = unhex("004405810180F60000622181510354230C050003A70201D06536FB0D", b, sizeof b);
        int rc = pdu_decode_deliver(b, (size_t)n, 1, &m);
        CHECK(rc == 0 && !strcmp(m.text, "hello") && m.has_concat && !m.concat_ref16 &&
              m.concat_ref == 0xA7 && m.concat_total == 2 && m.concat_seq == 1,
              "gsm7 udh: rc=%d text=%s concat=%d ref=%u %u/%u", rc, m.text, m.has_concat,
              m.concat_ref, m.concat_seq, m.concat_total);
        printf("ok   gsm7+udh00                text=%s ref=0x%02X %u/%u\n", m.text, m.concat_ref,
               m.concat_seq, m.concat_total);
    }
    /* #4: UCS2 + UDH IEI 08 + alphanumeric sender "Google" */
    {
        uint8_t b[200]; pdu_msg m;
        int n = unhex("00 44 0BD0 C7F7FBCC2E03 00 08 62218151035423 09 06080412340302 4F60", b, sizeof b);
        int rc = pdu_decode_deliver(b, (size_t)n, 1, &m);
        CHECK(rc == 0 && !strcmp(m.addr, "Google") && !strcmp(m.text, "你") && m.has_concat &&
              m.concat_ref16 && m.concat_ref == 0x1234 && m.concat_total == 3 && m.concat_seq == 2,
              "ucs2 udh08 alnum: rc=%d addr=%s text=%s ref=%u", rc, m.addr, m.text, m.concat_ref);
        printf("ok   ucs2+udh08+alnum          addr=%s text=%s ref=0x%04X %u/%u\n", m.addr, m.text,
               m.concat_ref, m.concat_seq, m.concat_total);
    }
    /* #5: GSM7 extension table: septets 61 1B 65 -> "a€" */
    t_deliver("gsm7 ext", "00 04 0581 0180F6 00 00 62218151035423 03 E14D19", 1, 0, "", "10086", "a€", -1);
    /* #6: negative time zone 0x8A = -28 quarters (UTC-7): 15:30:45-07 = 22:30:45Z */
    t_deliver("tz -7", "00 04 0581 0180F6 00 08 6221815103548A 02 4F60", 1, 0, NULL, "10086", "你", 1797633045LL);
    /* #7: UTF-16 surrogate pair -> U+1F600 */
    t_deliver("surrogate", "00 04 0581 0180F6 00 08 62218151035423 04 D83DDE00", 1, 0, NULL, NULL, "😀", -1);
    /* lone surrogates -> U+FFFD */
    t_deliver("lone surrogate", "00 04 0581 0180F6 00 08 62218151035423 04 D83D0041", 1, 0, NULL, NULL,
              "\xEF\xBF\xBD" "A", -1);
    /* national sender (TON 010) + 8-bit UTF-8 payload */
    t_deliver("8bit utf8", "00 04 0B A1 3108108300F0 00 04 62218151035423 03 E4BDA0", 1, 0, NULL,
              "13800138000", "你", -1);
    /* 8-bit non-UTF-8 payload -> Latin-1 */
    t_deliver("8bit latin1", "00 04 0581 0180F6 00 F4 62218151035423 02 E9FF", 1, 0, NULL, NULL, "éÿ", -1);
    /* invalid SCTS digit -> scts_utc 0, message still decodes */
    t_deliver("bad scts", "00 04 0581 0180F6 00 08 6F218151035423 02 4F60", 1, 0, NULL, NULL, "你", 0);
    /* UD shorter than UDL: decode what is there */
    t_deliver("short UD", "00 04 0581 0180F6 00 08 62218151035423 06 4F60597D", 1, 0, NULL, NULL, "你好", -1);
    /* malformed / not DELIVER */
    t_deliver("truncated header", "0891683108200005F0 04 0581 0180", 1, -1, NULL, NULL, NULL, -1);
    t_deliver("smsc too long", "09 91 6831", 1, -1, NULL, NULL, NULL, -1);
    t_deliver("empty", "", 1, -1, NULL, NULL, NULL, -1);
    t_deliver("SUBMIT is -2", "00 11 00 0B81 9109557582F2 00 00 A7 05 E8329BFD06", 1, -2, NULL, NULL, NULL, -1);
    t_deliver("STATUS-REPORT is -2", "00 06 00", 1, -2, NULL, NULL, NULL, -1);
    /* bad concat header (seq > total) is ignored */
    {
        uint8_t b[200]; pdu_msg m;
        int n = unhex("00 44 0581 0180F6 00 08 62218151035423 08 050003 01 02 03 4F60", b, sizeof b);
        int rc = pdu_decode_deliver(b, (size_t)n, 1, &m);
        CHECK(rc == 0 && !m.has_concat && !strcmp(m.text, "你"), "bad concat: rc=%d concat=%d", rc, m.has_concat);
    }
}

/* encode -> decode_submit -> compare, also check part sizes/flags */
static void roundtrip(const char *name, const char *to, const char *text, int want_parts, int want_alpha)
{
    pdu_part parts[PDU_MAX_PARTS];
    int alpha = -9;
    int np = pdu_encode_submit(to, text, 0xA5, parts, PDU_MAX_PARTS, &alpha);
    CHECK(np == want_parts, "%s: parts %d want %d", name, np, want_parts);
    if (np <= 0) return;
    CHECK(alpha == want_alpha, "%s: alphabet %d want %d", name, alpha, want_alpha);
    char *joined = calloc(1, (size_t)np * PDU_TEXT_MAX + 1);
    size_t jl = 0;
    for (int k = 0; k < np; k++) {
        pdu_msg m;
        CHECK(parts[k].len <= PDU_PART_MAX && parts[k].len >= 12, "%s: part len %zu", name, parts[k].len);
        CHECK(parts[k].len - 1 <= 164, "%s: TPDU too long %zu", name, parts[k].len - 1);
        int rc = pdu_decode_submit(parts[k].data, parts[k].len, 1, &m);
        CHECK(rc == 0, "%s: decode part %d rc=%d", name, k + 1, rc);
        if (rc) { free(joined); return; }
        CHECK(!m.truncated, "%s: part %d truncated", name, k + 1);
        CHECK(!strcmp(m.addr, to), "%s: DA '%s' want '%s'", name, m.addr, to);
        if (np > 1)
            CHECK(m.has_concat && m.concat_ref == 0xA5 && m.concat_total == np && m.concat_seq == k + 1,
                  "%s: part %d concat %d ref %u %u/%u", name, k + 1, m.has_concat, m.concat_ref,
                  m.concat_seq, m.concat_total);
        else
            CHECK(!m.has_concat && !(m.first_octet & 0x40), "%s: single part has UDH", name);
        memcpy(joined + jl, m.text, m.text_len);
        jl += m.text_len;
    }
    joined[jl] = 0;
    CHECK(!strcmp(joined, text), "%s: round trip mismatch\n  got  '%s'\n  want '%s'", name, joined, text);
    printf("ok   %-28s parts=%d alphabet=%s bytes=%zu\n", name, np, alpha == PDU_ALPHA_GSM7 ? "GSM7" : "UCS2",
           strlen(text));
    free(joined);
}

static char *rep(const char *unit, int n, const char *tail)
{
    size_t ul = strlen(unit), tl = tail ? strlen(tail) : 0;
    char *s = malloc(ul * (size_t)n + tl + 1);
    for (int i = 0; i < n; i++) memcpy(s + ul * (size_t)i, unit, ul);
    if (tl) memcpy(s + ul * (size_t)n, tail, tl);
    s[ul * (size_t)n + tl] = 0;
    return s;
}

static void test_encode(void)
{
    /* exact bytes for a known short message */
    {
        pdu_part p[2]; char hex[400]; int alpha;
        int np = pdu_encode_submit("+8613800138000", "hello", 0, p, 2, &alpha);
        pdu_hex(p[0].data, p[0].len, hex);
        CHECK(np == 1 && !strcmp(hex, "0011000D91683108108300F00000A705E8329BFD06"),
              "hello exact: np=%d hex=%s", np, hex);
        printf("ok   exact 'hello'             %s\n", hex);
        np = pdu_encode_submit("13800138000", "你好", 0, p, 2, &alpha);
        pdu_hex(p[0].data, p[0].len, hex);
        CHECK(np == 1 && !strcmp(hex, "0011000B813108108300F00008A7044F60597D"),
              "nihao exact: np=%d hex=%s", np, hex);
        printf("ok   exact '你好'              %s\n", hex);
    }
    roundtrip("ascii", "+8613800138000", "hello world", 1, PDU_ALPHA_GSM7);
    roundtrip("gsm7 ext chars", "10086", "[{€}]^~|\\ @£$¥ èéù ΔΦΓ ç", 1, PDU_ALPHA_GSM7);
    char *s;
    s = rep("a", 160, NULL); roundtrip("gsm7 160 = 1 part", "10086", s, 1, PDU_ALPHA_GSM7); free(s);
    s = rep("a", 161, NULL); roundtrip("gsm7 161 = 2 parts", "10086", s, 2, PDU_ALPHA_GSM7); free(s);
    s = rep("a", 306, NULL); roundtrip("gsm7 306 = 2 parts", "10086", s, 2, PDU_ALPHA_GSM7); free(s);
    s = rep("a", 307, NULL); roundtrip("gsm7 307 = 3 parts", "10086", s, 3, PDU_ALPHA_GSM7); free(s);
    s = rep("a", 152, "€bbbbbbbbbb"); roundtrip("gsm7 ESC at boundary", "10086", s, 2, PDU_ALPHA_GSM7);
    {   /* the ESC pair must not be split: part 1 has 152 septets */
        pdu_part p[4]; pdu_msg m;
        pdu_encode_submit("10086", s, 1, p, 4, NULL);
        pdu_decode_submit(p[0].data, p[0].len, 1, &m);
        CHECK(m.text_len == 152, "ESC boundary: part1 text_len=%zu want 152", m.text_len);
        pdu_decode_submit(p[1].data, p[1].len, 1, &m);
        CHECK(!strncmp(m.text, "€", 3), "ESC boundary: part2 starts '%s'", m.text);
    }
    free(s);
    s = rep("a", 1000, NULL); roundtrip("gsm7 1000 chars", "10086", s, 7, PDU_ALPHA_GSM7); free(s);
    roundtrip("ucs2 short", "+8613800138000", "你好，test 2", 1, PDU_ALPHA_UCS2);
    s = rep("中", 70, NULL); roundtrip("ucs2 70 = 1 part", "10086", s, 1, PDU_ALPHA_UCS2); free(s);
    s = rep("中", 71, NULL); roundtrip("ucs2 71 = 2 parts", "10086", s, 2, PDU_ALPHA_UCS2); free(s);
    s = rep("中", 66, "😀abcde"); roundtrip("ucs2 surrogate at boundary", "10086", s, 2, PDU_ALPHA_UCS2);
    {
        pdu_part p[4]; pdu_msg m;
        pdu_encode_submit("10086", s, 1, p, 4, NULL);
        pdu_decode_submit(p[0].data, p[0].len, 1, &m);
        CHECK(m.text_len == 66 * 3, "surrogate boundary: part1 bytes=%zu want 198", m.text_len);
    }
    free(s);
    s = rep("中", 1000, NULL); roundtrip("ucs2 1000 chars", "10086", s, 15, PDU_ALPHA_UCS2); free(s);
    s = rep("😀", 1000, NULL); roundtrip("1000 emoji (66 units/part)", "10086", s, 31, PDU_ALPHA_UCS2); free(s);
    roundtrip("mixed latin+cjk", "10086", "café 咖啡 €5", 1, PDU_ALPHA_UCS2);

    pdu_part p[PDU_MAX_PARTS];
    CHECK(pdu_encode_submit("abc", "x", 0, p, 4, NULL) == -1, "bad number accepted");
    CHECK(pdu_encode_submit("+", "x", 0, p, 4, NULL) == -1, "empty number accepted");
    CHECK(pdu_encode_submit("123456789012345678901", "x", 0, p, 4, NULL) == -1, "21-digit number accepted");
    CHECK(pdu_encode_submit("10086", "", 0, p, 4, NULL) == -2, "empty body accepted");
    CHECK(pdu_encode_submit("10086", "\xC3\x28", 0, p, 4, NULL) == -2, "invalid UTF-8 accepted");
    CHECK(pdu_encode_submit("10086", "\xED\xA0\x80", 0, p, 4, NULL) == -2, "UTF-8 surrogate accepted");
    CHECK(pdu_encode_submit("10086", "\xC0\x80", 0, p, 4, NULL) == -2, "overlong UTF-8 accepted");
    s = rep("中", 300, NULL);
    CHECK(pdu_encode_submit("10086", s, 0, p, 4, NULL) == -3, "too many parts not reported");
    free(s);
    s = rep("中", 5000, NULL);
    CHECK(pdu_encode_submit("10086", s, 0, p, PDU_MAX_PARTS, NULL) == -3, "huge body not rejected");
    free(s);
}

static void test_norm(void)
{
    static const char *cases[][2] = {
        {"13800138000", "+8613800138000"},
        {"8613800138000", "+8613800138000"},
        {"+8613800138000", "+8613800138000"},
        {"008613800138000", "+8613800138000"},
        {"tel:+86-138-0013-8000", "+8613800138000"},
        {"sip:+8613800138000@ims.mnc011.mcc460.3gppnetwork.org;user=phone", "+8613800138000"},
        {"10086", "10086"},
        {"1069055533", "1069055533"},
        {"059187654321", "059187654321"},
        {"Google", "Google"},
        {"", ""},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char out[64];
        pdu_norm_number(cases[i][0], out, sizeof out);
        CHECK(!strcmp(out, cases[i][1]), "norm '%s' -> '%s' want '%s'", cases[i][0], out, cases[i][1]);
    }
    printf("ok   pdu_norm_number           %zu cases\n", sizeof cases / sizeof cases[0]);
}

static void test_misc(void)
{
    CHECK(pdu_civil_to_epoch(1970, 1, 1, 0, 0, 0) == 0, "epoch 0");
    CHECK(pdu_civil_to_epoch(2000, 2, 29, 12, 0, 0) == 951825600LL, "leap day");
    uint8_t b[4] = {1, 2, 3, 4};
    CHECK(pdu_hash(b, 4) != pdu_hash(b, 3), "hash collision on prefix");
    CHECK(pdu_hash(NULL, 0) == 0xcbf29ce484222325ULL, "fnv offset basis");
    char hex[16];
    pdu_hex(b, 4, hex);
    CHECK(!strcmp(hex, "01020304"), "hex");
    uint8_t r[4];
    CHECK(pdu_unhex("0a0B", r, 4) == 2 && r[0] == 0x0A && r[1] == 0x0B, "unhex");
    CHECK(pdu_unhex("0", r, 4) == -1 && pdu_unhex("zz", r, 4) == -1, "unhex rejects garbage");
}

/* every prefix and a set of single-byte corruptions of real PDUs must not crash */
static void test_fuzz(void)
{
    const char *seeds[] = {
        "0891683108200005F0040581 0180F6000862218151035423044F60597D",
        "004405810180F60000622181510354230C050003A70201D06536FB0D",
        "00440BD0C7F7FBCC2E030008622181510354230906080412340302 4F60",
    };
    unsigned long runs = 0;
    for (size_t s = 0; s < sizeof seeds / sizeof seeds[0]; s++) {
        uint8_t b[256], c[256];
        int n = unhex(seeds[s], b, sizeof b);
        for (int len = 0; len <= n; len++) {
            pdu_msg m;
            memcpy(c, b, (size_t)len);
            pdu_decode_deliver(c, (size_t)len, 1, &m);
            pdu_decode_submit(c, (size_t)len, 1, &m);
            runs += 2;
            for (int pos = 0; pos < len; pos++) {
                for (int v = 0; v < 256; v += 17) {
                    uint8_t *d = malloc((size_t)len);   /* exact-size heap copy so ASan sees overreads */
                    memcpy(d, b, (size_t)len);
                    d[pos] = (uint8_t)v;
                    pdu_decode_deliver(d, (size_t)len, 1, &m);
                    pdu_decode_deliver(d, (size_t)len, 0, &m);
                    pdu_decode_submit(d, (size_t)len, 1, &m);
                    free(d);
                    runs += 3;
                }
            }
        }
    }
    printf("ok   fuzz (prefixes + byte flips) %lu decodes, no crash\n", runs);
}

int main(void)
{
    test_vectors();
    test_encode();
    test_norm();
    test_misc();
    test_fuzz();
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
