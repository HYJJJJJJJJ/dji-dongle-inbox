/* backend.h — HTTP layer <-> modem layer interface for djagent.
 * See ../docs/API.md for the JSON shapes. Implementations: backend_qmi.c (real),
 * backend_mock.c (fake data for UI development).
 * Every function here is called from the single main thread only. */
#ifndef DJAGENT_BACKEND_H
#define DJAGENT_BACKEND_H

#include "sbuf.h"

/* Open the data store under store_dir (create it if missing) and connect to the
 * modem. Returns 0 on success, -1 on fatal error (caller exits). Must not block
 * for more than ~10 s. */
int backend_init(const char *store_dir);

/* An fd that becomes readable when the backend has pending work (e.g. a QMI
 * indication arrived). The main loop adds it to poll(). -1 if none. */
int backend_event_fd(void);

/* Called by the main loop whenever backend_event_fd() is readable, and at
 * least once per second as a tick. The backend drains its pending work and
 * calls emit() once per event to broadcast to SSE clients:
 *   event = "sms" | "call" | "status", json = one complete JSON object. */
typedef void (*backend_emit_fn)(const char *event, const char *json, void *ctx);
void backend_poll(backend_emit_fn emit, void *ctx);

/* Append exactly one JSON object (the full response body) to out. */
void backend_status_json(sbuf *out);

/* Optional hook for other layers (the Bark push layer): when set,
 * backend_status_json() calls fn(out) right before it closes the "agent"
 * object; fn appends members, each starting with ','. NULL removes it. */
typedef void (*backend_status_extra_fn)(sbuf *out);
void backend_set_status_extra(backend_status_extra_fn fn);
void backend_sms_list_json(sbuf *out, long since_id, int limit);
void backend_calls_json(sbuf *out, long since_id, int limit);

/* Blocking (up to 60 s). Appends the JSON response body to out and returns
 * the HTTP status code to send (200 on success, 4xx/5xx on error). When a
 * message is stored, the backend also emits an "sms" event on the next
 * backend_poll(). */
int backend_sms_send(const char *to, const char *body_utf8, sbuf *out);
int backend_sms_delete(const long *ids, int n, sbuf *out);

void backend_shutdown(void);

#endif
