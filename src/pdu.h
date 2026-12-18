/* pdu.h — 3GPP TS 23.040 SMS PDU coding for djagent.
 *   - decode SMS-DELIVER (what the modem stores / forwards for incoming SMS)
 *   - encode SMS-SUBMIT (what Raw Send takes), split into concatenated parts
 *   - decode SMS-SUBMIT (round-trip tests, dry-run display)
 * Pure C, no allocation, no I/O; unit-tested on macOS (tests/test_pdu.c). */
#ifndef DJAGENT_PDU_H
#define DJAGENT_PDU_H

#include <stddef.h>
#include <stdint.h>

#define PDU_TEXT_MAX  640   /* >= 160 septets x 3 UTF-8 bytes (worst case) + NUL */
#define PDU_PART_MAX  176   /* SMSC byte + largest SUBMIT TPDU (159) with margin */
#define PDU_MAX_PARTS 40    /* 1000 chars of UCS2 incl. surrogates needs <= 30 */

enum {
    PDU_ALPHA_COMPRESSED = -1,
    PDU_ALPHA_GSM7 = 0,
    PDU_ALPHA_8BIT = 1,
    PDU_ALPHA_UCS2 = 2,
};

typedef struct {
    char     smsc[24];          /* "" when absent; '+' prefix for international */
    char     addr[48];          /* TP-OA (DELIVER) / TP-DA (SUBMIT), UTF-8 */
    uint8_t  addr_toa;
    uint8_t  first_octet, mr, pid, dcs;
    int      alphabet;          /* PDU_ALPHA_* */
    /* DELIVER only: TP-SCTS as sent (local time of the SC) */
    int      year, mon, day, hour, min, sec, tz_quarters;
    long long scts_utc;         /* UTC epoch seconds; 0 when SCTS is invalid */
    /* concatenation (UDH IEI 0x00 / 0x08) */
    int      has_concat;
    int      concat_ref16;      /* 1 when IEI 0x08 (16-bit reference) */
    uint16_t concat_ref;
    uint8_t  concat_total, concat_seq;
    int      truncated;         /* UD shorter than TP-UDL claims; decoded what was there */
    size_t   tpdu_off;          /* offset of the TPDU in the input (after SMSC) */
    char     text[PDU_TEXT_MAX];/* UTF-8, NUL-terminated */
    size_t   text_len;
} pdu_msg;

/* Decode an SMS-DELIVER. has_smsc: 1 for Raw Read data (SMSC address first),
 * 0 for transfer-route data. Returns 0 ok, -1 malformed, -2 not a DELIVER
 * (TP-MTI != 00; e.g. a stored MO SUBMIT or a STATUS-REPORT). */
int pdu_decode_deliver(const uint8_t *p, size_t n, int has_smsc, pdu_msg *m);

/* Decode an SMS-SUBMIT (same conventions; -2 when TP-MTI != 01). */
int pdu_decode_submit(const uint8_t *p, size_t n, int has_smsc, pdu_msg *m);

typedef struct {
    uint8_t data[PDU_PART_MAX]; /* 0x00 (use default SMSC) + SUBMIT TPDU */
    size_t  len;
} pdu_part;

/* Encode utf8 to `to` as one or more SMS-SUBMIT PDUs. GSM 7-bit when every
 * character is in the default alphabet or its extension table, else UCS2.
 * Multi-part messages carry UDH IEI 0x00 with reference `ref`.
 * Returns the number of parts (>= 1), -1 bad number, -2 empty or invalid
 * UTF-8, -3 more than max_parts parts needed. */
int pdu_encode_submit(const char *to, const char *utf8, uint8_t ref,
                      pdu_part *parts, int max_parts, int *alphabet_out);

/* FNV-1a 64-bit (never returns 0 so it can key an open-addressing set). */
uint64_t pdu_hash(const uint8_t *p, size_t n);

/* hex helpers: out needs 2n+1 bytes; unhex returns byte count or -1. */
void pdu_hex(const uint8_t *p, size_t n, char *out);
int  pdu_unhex(const char *hex, uint8_t *out, size_t cap);

/* Normalise a phone number for display/grouping: strips tel:/sip: and
 * separators, "00" -> "+", 11-digit CN mobile -> "+86...", "86"+mobile ->
 * "+86...". Anything else (short codes, landlines, alphanumerics) is kept. */
void pdu_norm_number(const char *in, char *out, size_t cap);

/* UTC epoch for a civil date/time (proleptic Gregorian, no TZ). */
long long pdu_civil_to_epoch(int y, int mon, int d, int h, int mi, int s);

#endif
