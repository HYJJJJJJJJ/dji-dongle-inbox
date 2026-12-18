/* store.h — djagent's own SMS / call storage (see ../docs/API.md).
 *
 * Files under store_dir:
 *   sms.jsonl    one JSON object per line, append-only. A status change
 *                (sending -> sent/failed) appends the record again with the
 *                same id; the last line for an id wins on load.
 *   calls.jsonl  same scheme (ringing record, then the record with end set).
 *   state.json   {"next_sms_id","next_call_id","ref","seen":[hashes of
 *                deleted messages]}; rewritten (tmp + rename) only on delete,
 *                after a send consumed a concat reference, and on close.
 * Every write is fsync'ed. Deleting rewrites sms.jsonl via tmp + rename.
 * Incoming lines carry "h" (PDU hashes) and "pdu" (raw hex); the set of
 * seen hashes is rebuilt from all lines + state.json at open.
 * Only the newest STORE_MEM_MAX records of each kind are kept in memory.
 * Not thread-safe: main thread only. */
#ifndef DJAGENT_STORE_H
#define DJAGENT_STORE_H

#include <stdint.h>

#include "sbuf.h"

#define STORE_MEM_MAX 2000

enum { ST_RECEIVED, ST_SENDING, ST_SENT, ST_FAILED, ST_PARTIAL };

typedef struct {
    long      id;
    char     *peer;     /* NULL when unknown */
    char     *body;
    long long ts;       /* UTC epoch seconds */
    int       parts;
    int       out;      /* 0 = in, 1 = out */
    int       status;   /* ST_* */
} st_sms;

typedef struct {
    long      id;
    char     *number;   /* NULL when withheld / unknown */
    long long start, end;   /* end 0 while ringing */
    int       answered;
} st_call;

int  store_open(const char *dir);
void store_close(void);
const char *store_dir(void);

int  store_seen(uint64_t h);

/* Persist a new message (h/pdu_hex may be NULL). Returns the in-memory
 * record (valid until the next store call that adds/deletes) or NULL. */
const st_sms *store_add_sms(const char *peer, int out, long long ts, const char *body, int parts,
                            int status, const uint64_t *h, int nh, const char *const *pdu_hex, int npdu);
int  store_set_sms_status(long id, int status);
int  store_delete_sms(const long *ids, int n);        /* returns how many existed */
int  store_sms_count(void);
const st_sms *store_sms_at(int i);                    /* ascending id */
const st_sms *store_sms_find(long id);

const st_call *store_add_call(const char *number, long long start);
int  store_update_call(long id, const char *number, long long end, int answered);
int  store_call_count(void);
const st_call *store_call_at(int i);
const st_call *store_call_find(long id);

/* 8-bit concatenation reference for outgoing multi-part SMS; persisted. */
uint8_t store_next_concat_ref(void);

/* JSON shapes from API.md. state != NULL gives the SSE "call" event form. */
void store_sms_json(sbuf *b, const st_sms *m);
void store_call_json(sbuf *b, const st_call *c, const char *state);

/* ---- multi-part assembly (in memory only) ----
 * Feed one incoming segment that carries a concat UDH. Returns the stored
 * message when this segment completed it, else NULL (waiting, or duplicate
 * segment). The segment hash is added to the seen set immediately. */
const st_sms *store_feed_part(const char *peer, long long ts, const char *text, int ref16,
                              unsigned ref, int total, int seq, uint64_t h, const char *pdu_hex,
                              long long now_mono);
/* Store groups older than max_age_s (or all when force) as status partial.
 * cb is called for each stored message. Returns how many were stored. */
typedef void (*store_sms_cb)(const st_sms *m, void *ctx);
int  store_flush_partials(long long now_mono, long long max_age_s, int force, store_sms_cb cb, void *ctx);
int  store_pending_groups(void);

#endif
