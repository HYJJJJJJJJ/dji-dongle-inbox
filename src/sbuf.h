/* sbuf.h — growable byte buffer + JSON helpers shared by all djagent layers. */
#ifndef DJAGENT_SBUF_H
#define DJAGENT_SBUF_H

#include <stddef.h>

typedef struct {
    char  *data;   /* always NUL-terminated when len > 0 or after any append */
    size_t len;
    size_t cap;
    int    oom;    /* set once an allocation fails; further appends are no-ops */
} sbuf;

#define SBUF_INIT {0, 0, 0, 0}

void sbuf_free(sbuf *b);
void sbuf_reset(sbuf *b);                         /* len = 0, keep memory */
void sbuf_add(sbuf *b, const void *p, size_t n);
void sbuf_adds(sbuf *b, const char *s);
void sbuf_printf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Append s as a JSON string literal (with quotes); NULL appends null.
 * Escapes ", \, control chars; passes UTF-8 through unchanged. */
void sbuf_json_str(sbuf *b, const char *s);
/* Append an ISO 8601 local time "YYYY-MM-DDTHH:MM:SS+08:00" for a UTC epoch;
 * t <= 0 appends null. */
void sbuf_json_time(sbuf *b, long long t_utc);

#endif
