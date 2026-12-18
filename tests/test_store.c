/* test_store.c — macOS unit tests for src/store.c.
 *   cc -std=gnu11 -Wall -Wextra -g -fsanitize=address,undefined -I src \
 *      tests/test_store.c src/store.c src/sbuf.c -o out/test_store && out/test_store */
#include "store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail, g_pass;
#define CHECK(cond, ...) do { \
    if (cond) g_pass++; \
    else { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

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

static int g_cb_n;
static void cb(const st_sms *m, void *ctx) { (void)ctx; (void)m; g_cb_n++; }

int main(int argc, char **argv)
{
    char dir[256];
    int dl = snprintf(dir, sizeof dir, "%s/store-test-%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
    if (dl < 0 || (size_t)dl >= sizeof dir) { printf("test dir path too long\n"); return 2; }
    char cmd[4 * sizeof dir + 128];

    CHECK(store_open(dir) == 0, "open");
    const char *tricky = "quote\" backslash\\ nl\n tab\t ctl\x01 emoji😀 中文";
    uint64_t h1 = 0x1122334455667788ULL;
    const char *p1 = "0891683108200005F0";
    const st_sms *m = store_add_sms("+8613800138000", 0, 1797579045LL, tricky, 1, ST_RECEIVED, &h1, 1, &p1, 1);
    CHECK(m && m->id == 1, "first id");
    m = store_add_sms("+8613800138000", 1, 1797579100LL, "out msg", 1, ST_SENDING, NULL, 0, NULL, 0);
    CHECK(m && m->id == 2, "second id");
    CHECK(store_set_sms_status(2, ST_SENT) == 0, "status update");
    const st_call *c = store_add_call("+8613800138000", 1797579200LL);
    CHECK(c && c->id == 1 && c->end == 0, "call add");
    CHECK(store_update_call(1, NULL, 1797579222LL, 0) == 0, "call end");
    const st_call *c2 = store_add_call(NULL, 1797579300LL);
    CHECK(c2 && c2->id == 2 && !c2->number, "withheld call");
    CHECK(store_seen(h1), "seen after add");

    /* multi-part: 3 parts, out of order, with a duplicate */
    long long now = 1000;
    CHECK(!store_feed_part("10086", 50, "B", 0, 7, 3, 2, 0xB2, "p2", now), "part 2 pending");
    CHECK(!store_feed_part("10086", 40, "A", 0, 7, 3, 1, 0xB1, "p1", now), "part 1 pending");
    CHECK(!store_feed_part("10086", 40, "A", 0, 7, 3, 1, 0xB1, "p1", now), "dup part ignored");
    CHECK(store_pending_groups() == 1, "one group");
    m = store_feed_part("10086", 60, "C", 0, 7, 3, 3, 0xB3, "p3", now);
    CHECK(m && !strcmp(m->body, "ABC") && m->parts == 3 && m->status == ST_RECEIVED && m->ts == 40,
          "assembled: %s parts=%d ts=%lld", m ? m->body : "(null)", m ? m->parts : -1, m ? m->ts : -1);
    CHECK(store_pending_groups() == 0, "group gone");
    /* partial: 2 of 3 parts, flushed after 600 s */
    CHECK(!store_feed_part("10086", 70, "x", 1, 0x1234, 3, 1, 0xC1, NULL, now), "p1");
    CHECK(!store_feed_part("10086", 71, "z", 1, 0x1234, 3, 3, 0xC3, NULL, now), "p3");
    CHECK(store_flush_partials(now + 599, 600, 0, cb, NULL) == 0, "not yet");
    CHECK(store_flush_partials(now + 600, 600, 0, cb, NULL) == 1 && g_cb_n == 1, "flushed partial");
    long pid_partial = store_sms_at(store_sms_count() - 1)->id;
    m = store_sms_find(pid_partial);
    CHECK(m && !strcmp(m->body, "xz") && m->status == ST_PARTIAL && m->parts == 2, "partial body %s", m ? m->body : "");
    store_close();

    /* reopen: everything back, last line per id wins */
    CHECK(store_open(dir) == 0, "reopen");
    CHECK(store_sms_count() == 4, "sms count after reopen %d", store_sms_count());
    m = store_sms_find(1);
    CHECK(m && !strcmp(m->body, tricky) && m->ts == 1797579045LL && !m->out, "tricky body round trip: '%s'", m ? m->body : "");
    m = store_sms_find(2);
    CHECK(m && m->status == ST_SENT && m->out, "status after reopen");
    c = store_call_find(1);
    CHECK(c && c->end == 1797579222LL && c->number && !strcmp(c->number, "+8613800138000"), "call after reopen");
    c = store_call_find(2);
    CHECK(c && !c->number && c->end == 0, "withheld call after reopen");
    CHECK(store_seen(h1) && store_seen(0xB2) && store_seen(0xC3), "hashes rebuilt");
    CHECK(!store_seen(0x9999), "unknown hash");
    sbuf b = SBUF_INIT;
    store_sms_json(&b, store_sms_find(1));
    printf("sms json : %s\n", b.data);
    sbuf_reset(&b);
    store_call_json(&b, store_call_find(1), NULL);
    printf("call json: %s\n", b.data);
    sbuf_reset(&b);
    store_call_json(&b, store_call_find(2), "ringing");
    printf("call evt : %s\n", b.data);
    sbuf_free(&b);

    /* delete: gone after reopen, ids not reused, hash still seen */
    long del[] = {1, 2, 999};
    CHECK(store_delete_sms(del, 3) == 2, "delete count");
    m = store_add_sms("x", 0, 1, "after delete", 1, ST_RECEIVED, NULL, 0, NULL, 0);
    CHECK(m && m->id == 5, "next id after delete %ld", m ? m->id : -1);
    store_close();
    CHECK(store_open(dir) == 0, "reopen 2");
    CHECK(store_sms_count() == 3 && !store_sms_find(1) && !store_sms_find(2), "deleted stay deleted");
    CHECK(store_seen(h1), "deleted hash still seen (state.json)");
    m = store_add_sms("x", 0, 1, "next", 1, ST_RECEIVED, NULL, 0, NULL, 0);
    CHECK(m && m->id == 6, "id monotonic after reopen %ld", m ? m->id : -1);
    uint8_t r1 = store_next_concat_ref(), r2 = store_next_concat_ref();
    CHECK((uint8_t)(r1 + 1) == r2, "concat ref increments");
    store_close();
    CHECK(store_open(dir) == 0, "reopen 3");
    CHECK(store_next_concat_ref() == (uint8_t)(r2 + 1), "concat ref persisted");

    /* memory window: only the newest STORE_MEM_MAX are kept */
    for (int i = 0; i < STORE_MEM_MAX + 50; i++) {
        uint64_t h = 0x5000 + (uint64_t)i;
        store_add_sms("10086", 0, 100 + i, "bulk", 1, ST_RECEIVED, &h, 1, NULL, 0);
    }
    CHECK(store_sms_count() == STORE_MEM_MAX, "window %d", store_sms_count());
    long newest = store_sms_at(STORE_MEM_MAX - 1)->id;
    store_close();
    CHECK(store_open(dir) == 0, "reopen 4");
    CHECK(store_sms_count() == STORE_MEM_MAX && store_sms_at(STORE_MEM_MAX - 1)->id == newest,
          "window after reopen %d", store_sms_count());
    CHECK(store_seen(0x5000), "hash of evicted record still seen");
    long old_ids[] = {3};   /* outside the in-memory window: still deleted from the file */
    CHECK(store_delete_sms(old_ids, 1) == 1, "delete outside window");
    store_close();

    snprintf(cmd, sizeof cmd, "wc -l '%s/sms.jsonl' '%s/calls.jsonl'; cut -c1-200 '%s/state.json'", dir, dir, dir);
    if (system(cmd)) {}
    rm_test_dir(dir);
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
