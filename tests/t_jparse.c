#include <stdio.h>
#include <string.h>
#include "jparse.h"
static int fails;
static void ok(const char *js, const char *to, const char *body, int nids) {
    jreq r; const char *err = NULL;
    int rc = jreq_parse(js, strlen(js), &r, &err);
    int good = rc == 0 && ((!to && !r.to) || (to && r.to && !strcmp(to, r.to))) &&
               ((!body && !r.body) || (body && r.body && !strcmp(body, r.body))) && r.n_ids == nids;
    printf("%s ok   %-60.60s -> rc=%d to=%s body=%s n_ids=%d %s\n", good ? "PASS" : "FAIL", js, rc, r.to ? r.to : "-", r.body ? r.body : "-", rc ? -9 : r.n_ids, err ? err : "");
    if (!good) fails++;
    if (!rc) jreq_free(&r);
}
static void bad(const char *js, size_t len) {
    jreq r; const char *err = NULL;
    int rc = jreq_parse(js, len, &r, &err);
    printf("%s bad  %-60.60s -> rc=%d err=%s\n", rc ? "PASS" : "FAIL", js, rc, err ? err : "");
    if (!rc) { fails++; jreq_free(&r); }
}
#define BAD(s) bad(s, strlen(s))
int main(void) {
    ok("{\"to\":\"+8613800138000\",\"body\":\"你好\"}", "+8613800138000", "你好", -1);
    ok(" { \"body\" : \"a\\nb\\t\\\"q\\\"\\\\ \\/\" , \"to\":\"123\" } ", "123", "a\nb\t\"q\"\\ /", -1);
    ok("{\"to\":\"1\",\"body\":\"\\u4f60\\u597D\"}", "1", "你好", -1);
    ok("{\"to\":\"1\",\"body\":\"\\ud83d\\ude00!\"}", "1", "\xF0\x9F\x98\x80!", -1);
    ok("{\"to\":\"1\",\"body\":\"\xF0\x9F\x91\x8D raw\"}", "1", "\xF0\x9F\x91\x8D raw", -1);
    ok("{\"ids\":[1, 2,3]}", NULL, NULL, 3);
    ok("{\"ids\":[]}", NULL, NULL, 0);
    ok("{\"x\":{\"y\":[1,2,{\"z\":null}],\"w\":true},\"to\":\"9\",\"n\":-1.5e3,\"ids\":[7]}", "9", NULL, 1);
    ok("{}", NULL, NULL, -1);
    ok("{\"to\":\"a\",\"to\":\"b\"}", "b", NULL, -1);
    BAD("");
    BAD("[]");
    BAD("{\"to\":1}");
    BAD("{\"to\":\"x\"");
    BAD("{\"to\":\"x\"} trailing");
    BAD("{\"to\":\"x\",}");
    BAD("{\"body\":\"\\ud83d\"}");
    BAD("{\"body\":\"\\ude00\"}");
    BAD("{\"body\":\"\\ud83d\\u0041\"}");
    BAD("{\"body\":\"\\u0000\"}");
    BAD("{\"body\":\"\\x41\"}");
    BAD("{\"body\":\"a\nb\"}");
    BAD("{\"body\":\"\xC0\xAF\"}");
    BAD("{\"body\":\"\xED\xA0\x80\"}");
    BAD("{\"body\":\"\xE4\xBD\"}");
    BAD("{\"ids\":[1.5]}");
    BAD("{\"ids\":[0]}");
    BAD("{\"ids\":[-3]}");
    BAD("{\"ids\":[\"1\"]}");
    BAD("{\"ids\":[99999999999999999999]}");
    BAD("{\"ids\":[01]}");
    BAD("{\"a\":[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]}");
    bad("{\"to\":\"a\0b\"}", 11);
    /* jfields_parse (push config, push.json, SSE event objects) */
    {
        jfield f[4] = {{"enabled", JF_BOOL, 0, 0, NULL, 0}, {"key", JF_STR, 0, 0, NULL, 0},
                       {"server", JF_STR, 0, 0, NULL, 0}, {"id", JF_INT, 0, 0, NULL, 0}};
        const char *err = NULL;
        const char *js = "{\"x\":[1,{\"a\":\"}\"}],\"enabled\":true,\"key\":\"k\\u4f60\",\"server\":null,\"id\":42,\"enabled\":false}";
        int rc = jfields_parse(js, strlen(js), f, 4, &err);
        int good = rc == 0 && f[0].present && f[0].num == 0 && f[1].str && !strcmp(f[1].str, "k你") &&
                   f[2].present && f[2].is_null && !f[2].str && f[3].num == 42;
        printf("%s jfields mixed -> rc=%d enabled=%ld key=%s server_null=%d id=%ld\n", good ? "PASS" : "FAIL", rc,
               f[0].num, f[1].str ? f[1].str : "-", f[2].is_null, f[3].num);
        if (!good) fails++;
        jfields_free(f, 4);
        rc = jfields_parse("{}", 2, f, 4, &err);
        good = rc == 0 && !f[0].present && !f[1].present && !f[1].str;
        printf("%s jfields empty\n", good ? "PASS" : "FAIL");
        if (!good) fails++;
        static const char *const badj[] = {"{\"enabled\":\"yes\"}", "{\"key\":1}", "{\"id\":1.5}", "{\"id\":\"1\"}",
                                           "{\"enabled\":tru}", "[]", "{\"key\":\"a\"", ""};
        for (size_t i = 0; i < sizeof badj / sizeof badj[0]; i++) {
            err = NULL;
            rc = jfields_parse(badj[i], strlen(badj[i]), f, 4, &err);
            good = rc == -1 && err && !f[1].str;
            printf("%s jfields bad %-24s -> rc=%d err=%s\n", good ? "PASS" : "FAIL", badj[i], rc, err ? err : "");
            if (!good) fails++;
        }
    }
    printf("fails=%d\n", fails);
    return fails != 0;
}
