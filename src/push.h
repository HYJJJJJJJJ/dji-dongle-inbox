/* push.h — Bark push notifications for incoming SMS and calls.
 *
 * Bark (https://github.com/Finb/Bark) is a free iOS app: a POST to
 * <server>/push with {"device_key": ..., "title": ..., "body": ...} shows a
 * system notification on the device that owns the key, even when the web
 * page is closed. The module sends the request itself over 4G by running
 * /usr/bin/curl (override with $DJAGENT_CURL); the JSON body goes through
 * curl's stdin, never the command line.
 *
 * Config lives in <store_dir>/push.json:
 *   {"enabled":false,"server":"https://api.day.app","key":"","sms":true,
 *    "call":true,"body":true}
 * Main thread only. Nothing here blocks: one curl child at a time, reaped by
 * push_poll(); failed pushes wait in a small in-memory queue (exponential
 * backoff). See ../docs/API.md for the HTTP side. */
#ifndef DJAGENT_PUSH_H
#define DJAGENT_PUSH_H

#include <stddef.h>

#include "sbuf.h"

#define PUSH_DEFAULT_SERVER "https://api.day.app"
#define PUSH_QMAX           50          /* queued pushes kept in memory */
#define PUSH_TTL_S          (24 * 3600) /* queued pushes older than this are dropped */
#define PUSH_BACKOFF_MIN_S  10
#define PUSH_BACKOFF_MAX_S  600
#define PUSH_CURL_TIMEOUT_S 20          /* curl -m */
#define PUSH_KILL_S         25          /* SIGKILL a curl that ignores -m */
#define PUSH_BODY_MAX       1200        /* bytes of SMS text per push (APNs payload is 4 KB) */

/* Load <store_dir>/push.json (missing or broken = defaults: disabled, no
 * key). web_url becomes every push's "url" (tapping the notification opens
 * the web UI). Returns 0. */
int  push_init(const char *store_dir, const char *web_url);
void push_shutdown(void);

/* Feed one backend event (the same event/json pair SSE clients get).
 * "sms" with dir "in" and "call" ringing / ended are queued when enabled;
 * anything else is ignored. */
void push_on_event(const char *event, const char *json);

/* Reap a finished curl and start the next request when allowed. Call on every
 * main-loop tick and whenever push_fd() is readable. Never blocks. */
void push_poll(void);
/* curl's stdout pipe while a request runs (until EOF), else -1. */
int  push_fd(void);
/* After that EOF curl is usually a few ms from exiting: the main loop should
 * sleep at most this long before calling push_poll() again; -1 = no need. */
int  push_wait_ms(void);

/* ---- HTTP API (JSON shapes in docs/API.md); each returns the HTTP status ---- */
int  push_get_json(sbuf *out);                    /* GET  /api/push */
/* POST /api/push. Booleans: -1 = unchanged. Strings: NULL = unchanged;
 * key may be a bare key or a whole Bark address (server is taken from it). */
int  push_set(int enabled, const char *server, const char *key, int sms, int call, int body, sbuf *out);
int  push_test(sbuf *out);                        /* POST /api/push/test, asynchronous */
void push_status_json(sbuf *out);                 /* appends ,"push":{...} to status.agent */

/* ---- pure helpers, exported for tests ---- */
/* Verification code in an SMS (C port of findCode() in web/app.js). Returns 1
 * and copies the code into out, or 0. */
int  push_find_code(const char *text, char *out, size_t cap);
/* Sender signature 【xxx】 at the start or end of the text (app.js sign()). */
int  push_sign(const char *text, char *out, size_t cap);
/* Display form of a number (app.js fmtNum()); NULL/"" -> 未知号码. */
void push_fmt_num(const char *num, char *out, size_t cap);
/* What the user pasted -> server + key. Returns 2 for a full address (both
 * filled), 1 for a bare key (only key filled), -1 if not recognised. */
int  push_parse_addr(const char *in, char *server, size_t scap, char *key, size_t kcap);
/* ISO 8601 "YYYY-MM-DDTHH:MM:SS(+HH:MM|Z)" -> UTC epoch, 0 if invalid. */
long long push_iso_epoch(const char *s);

/* ---- test hooks ---- */
typedef long long (*push_clock_fn)(void);
/* Replace the monotonic (ms) and wall (epoch s) clocks; NULL = real ones. */
void push_set_clocks(push_clock_fn mono_ms, push_clock_fn wall_s);
int  push_queued(void);
int  push_busy(void);                             /* a curl is running */
long long push_retry_at_ms(void);                 /* mono ms of the next queue attempt, 0 = now */

#endif
