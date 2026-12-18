/* blog.h — one-line, timestamped stderr logging for the djagent backend
 * (backend_qmi.c, qmi_link.c, store.c). Header-only so each layer can log
 * without another .c file in the build line. Every line goes out in a single
 * write(2), so the QCCI callback threads may use it too. */
#ifndef DJAGENT_BLOG_H
#define DJAGENT_BLOG_H

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void blog(const char *fmt, ...) __attribute__((format(printf, 1, 2), unused));
static void blog(const char *fmt, ...)
{
    char line[1536];
    time_t t = time(NULL) + 8 * 3600;   /* module clock is UTC; logs in Beijing time */
    struct tm tm;
    gmtime_r(&t, &tm);
    int n = (int)strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S+08 qmi: ", &tm);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    ssize_t w = write(2, line, len);
    (void)w;
}

#endif
