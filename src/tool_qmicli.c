/* tool_qmicli.c — module-side test entry for the QMI backend, no HTTP.
 *
 *   qmicli [-d DIR] [-v] status            status JSON (one NAS/WMS refresh)
 *   qmicli [-d DIR] [-v] routes            WMS Get Routes (read-only)
 *   qmicli [-d DIR] [-v] scan              ME/SIM scan, then the stored list
 *   qmicli [-d DIR] [-v] watch [SECONDS]   poll loop, one line per event (default 60)
 *   qmicli encode NUMBER TEXT              print the SMS-SUBMIT PDUs only
 *   qmicli [-d DIR] send NUMBER TEXT       needs DJAGENT_DRYRUN_SEND=1 (log PDUs only)
 *                                          or DJAGENT_ALLOW_SEND=1 (really sends!)
 * DIR defaults to /tmp/qmicli-data. Backend logs (raw indication hex and
 * decodes) go to stderr, events to stdout. */
#define _GNU_SOURCE
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "backend.h"
#include "backend_qmi.h"
#include "pdu.h"
#include "sbuf.h"

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static long rss_kb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[128];
    long kb = -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "VmRSS:", 6)) { kb = strtol(line + 6, NULL, 10); break; }
    fclose(f);
    return kb;
}

static void print_event(const char *ev, const char *json, void *ctx)
{
    (void)ctx;
    char ts[32];
    time_t t = time(NULL) + 8 * 3600;
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    printf("%s EVENT %s %s\n", ts, ev, json);
    fflush(stdout);
}

static int usage(void)
{
    fprintf(stderr, "usage: qmicli [-d DIR] [-v] status|routes|scan|watch [SECONDS]|encode NUMBER TEXT|send NUMBER TEXT\n");
    return 64;
}

static int cmd_encode(const char *to, const char *text)
{
    pdu_part parts[PDU_MAX_PARTS];
    int alpha = 0;
    int np = pdu_encode_submit(to, text, 1, parts, PDU_MAX_PARTS, &alpha);
    if (np < 0) { printf("encode failed: %d (-1 bad number, -2 bad text, -3 too long)\n", np); return 1; }
    printf("alphabet=%s parts=%d (concat ref 1 when multi-part)\n", alpha == PDU_ALPHA_GSM7 ? "GSM7" : "UCS2", np);
    for (int k = 0; k < np; k++) {
        char hex[2 * PDU_PART_MAX + 1];
        pdu_hex(parts[k].data, parts[k].len, hex);
        pdu_msg m;
        int rc = pdu_decode_submit(parts[k].data, parts[k].len, 1, &m);
        printf("part %d/%d len=%zu raw_send_data=%s\n  check: rc=%d DA=%s dcs=0x%02X text=\"%s\"\n", k + 1, np,
               parts[k].len, hex, rc, m.addr, m.dcs, m.text);
    }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef __GLIBC__
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif
    const char *dir = "/tmp/qmicli-data";
    int verbose = 0, i = 1;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else return usage();
    }
    if (i >= argc) return usage();
    const char *cmd = argv[i++];
    if (!strcmp(cmd, "encode")) return i + 2 == argc ? cmd_encode(argv[i], argv[i + 1]) : usage();

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    int is_send = !strcmp(cmd, "send");
    if (is_send) {
        const char *d = getenv("DJAGENT_DRYRUN_SEND"), *a = getenv("DJAGENT_ALLOW_SEND");
        if (!(d && *d == '1') && !(a && *a == '1')) {
            fprintf(stderr, "send refused: set DJAGENT_DRYRUN_SEND=1 (log only) or DJAGENT_ALLOW_SEND=1 (real SMS)\n");
            return 2;
        }
        if (i + 2 != argc) return usage();
    }
    if (strcmp(cmd, "status") && strcmp(cmd, "routes") && strcmp(cmd, "scan") && strcmp(cmd, "watch") && !is_send)
        return usage();

    bq_set_verbose(verbose || !strcmp(cmd, "status"));
    if (backend_init(dir)) { fprintf(stderr, "backend_init failed\n"); return 1; }
    bq_set_verbose(verbose);
    int rc = 0;
    sbuf b = SBUF_INIT;
    if (!strcmp(cmd, "status")) {
        backend_status_json(&b);
        printf("%s\n", b.data);
    } else if (!strcmp(cmd, "routes")) {
        rc = bq_routes(&b) ? 1 : 0;
        printf("%s", b.data ? b.data : "");
    } else if (!strcmp(cmd, "scan")) {
        int n = bq_scan();
        backend_poll(print_event, NULL);
        printf("scan stored %d new message(s); store now:\n", n);
        backend_sms_list_json(&b, 0, 2000);
        printf("%s\n", b.data);
    } else if (!strcmp(cmd, "watch")) {
        long secs = i < argc ? strtol(argv[i], NULL, 10) : 60;
        if (secs <= 0) secs = 60;
        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);
        printf("watching for %ld s (rss %ld kB)\n", secs, rss_kb());
        fflush(stdout);
        long polls = 0;
        for (;;) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long el = (long)(t1.tv_sec - t0.tv_sec);
            if (g_stop || el >= secs) break;
            struct pollfd p = {backend_event_fd(), POLLIN, 0};
            poll(&p, p.fd >= 0 ? 1 : 0, 1000);
            backend_poll(print_event, NULL);
            polls++;
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        printf("watch done after %ld s, %ld polls, %s, rss %ld kB\n", (long)(t1.tv_sec - t0.tv_sec), polls,
               g_stop ? "stopped by signal" : "deadline reached", rss_kb());
    } else if (is_send) {
        int code = backend_sms_send(argv[i], argv[i + 1], &b);
        backend_poll(print_event, NULL);
        printf("HTTP %d %s\n", code, b.data);
    }
    printf("rss_kb=%ld\n", rss_kb());
    sbuf_free(&b);
    backend_shutdown();
    return rc;
}
