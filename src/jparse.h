/* jparse.h — tiny JSON reader for djagent:
 *   jreq_parse:    the SMS POST bodies {"to": "...", "body": "..."} and
 *                  {"ids": [1, 2, ...]}
 *   jfields_parse: any flat object whose wanted keys are strings, booleans
 *                  or integers (push config, push.json, SSE event objects)
 * Unknown keys are skipped. Strings are returned as validated UTF-8
 * (\uXXXX escapes incl. surrogate pairs are converted; \u0000 is rejected). */
#ifndef DJAGENT_JPARSE_H
#define DJAGENT_JPARSE_H

#include <stddef.h>

#define JREQ_MAX_IDS 4096

typedef struct {
    char *to;      /* malloc'd, NULL if key absent */
    char *body;    /* malloc'd, NULL if key absent */
    long *ids;     /* malloc'd, NULL if key absent */
    int   n_ids;   /* -1 if key absent */
} jreq;

/* Parse s[0..len). Returns 0 on success; -1 on error with *err set to a
 * static Chinese message. On error everything already allocated is freed. */
int  jreq_parse(const char *s, size_t len, jreq *out, const char **err);
void jreq_free(jreq *r);

enum { JF_STR, JF_BOOL, JF_INT };

typedef struct {
    const char *key;   /* in: key to pick up */
    int   type;        /* in: JF_STR / JF_BOOL / JF_INT */
    int   present;     /* out: 1 if the key appeared (also when its value was null) */
    int   is_null;     /* out: 1 if the value was null (allowed for every type) */
    char *str;         /* out, JF_STR: malloc'd, NULL if absent or null */
    long  num;         /* out, JF_BOOL: 0/1; JF_INT: the value */
} jfield;

/* Parse one JSON object s[0..len) and fill the fields f[0..n) whose keys
 * appear (the last occurrence wins). A wanted key with the wrong value type
 * is an error ("<key> 必须是…"). Returns 0, or -1 with *err set (a static
 * message; for type errors a static buffer overwritten by the next call).
 * On error everything is freed. */
int  jfields_parse(const char *s, size_t len, jfield *f, int n, const char **err);
void jfields_free(jfield *f, int n);

/* Number of Unicode code points in a valid UTF-8 string. */
size_t utf8_count(const char *s);

#endif
