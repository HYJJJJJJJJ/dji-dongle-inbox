#include "jparse.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const unsigned char *p, *end;
    const char *err;
    int depth;
} jp;

static void ws(jp *j)
{
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r'))
        j->p++;
}

static int fail(jp *j, const char *msg)
{
    if (!j->err) j->err = msg;
    return -1;
}

static int hex4(const unsigned char *p, unsigned *v)
{
    unsigned x = 0;
    for (int i = 0; i < 4; i++) {
        unsigned c = p[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        x = (x << 4) | d;
    }
    *v = x;
    return 0;
}

static unsigned char *put_utf8(unsigned char *o, unsigned cp)
{
    if (cp < 0x80) { *o++ = (unsigned char)cp; }
    else if (cp < 0x800) { *o++ = 0xC0 | (cp >> 6); *o++ = 0x80 | (cp & 0x3F); }
    else if (cp < 0x10000) {
        *o++ = 0xE0 | (cp >> 12); *o++ = 0x80 | ((cp >> 6) & 0x3F); *o++ = 0x80 | (cp & 0x3F);
    } else {
        *o++ = 0xF0 | (cp >> 18); *o++ = 0x80 | ((cp >> 12) & 0x3F);
        *o++ = 0x80 | ((cp >> 6) & 0x3F); *o++ = 0x80 | (cp & 0x3F);
    }
    return o;
}

/* Length of a valid UTF-8 sequence starting at p (strict: no overlong, no
 * surrogates, <= U+10FFFF), or 0 if invalid. */
static int utf8_seq(const unsigned char *p, const unsigned char *end)
{
    unsigned c = p[0];
    int n;
    unsigned cp, min;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) { n = 2; cp = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; min = 0x10000; }
    else return 0;
    if (end - p < n) return 0;
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (p[i] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return n;
}

/* Parse a string at j->p (which points at the opening quote). If out is
 * non-NULL, *out receives a malloc'd decoded copy. */
static int str(jp *j, char **out)
{
    if (j->p >= j->end || *j->p != '"') return fail(j, "JSON 格式错误：缺少字符串");
    j->p++;
    /* decoded output is never longer than the encoded input */
    unsigned char *buf = NULL, *o = NULL;
    if (out) {
        buf = malloc((size_t)(j->end - j->p) + 1);
        if (!buf) return fail(j, "内存不足");
        o = buf;
    }
    for (;;) {
        if (j->p >= j->end) { free(buf); return fail(j, "JSON 格式错误：字符串未结束"); }
        unsigned c = *j->p;
        if (c == '"') { j->p++; break; }
        if (c < 0x20) { free(buf); return fail(j, "JSON 格式错误：字符串里有未转义的控制字符"); }
        if (c != '\\') {
            int n = utf8_seq(j->p, j->end);
            if (!n) { free(buf); return fail(j, "文本不是合法的 UTF-8"); }
            if (o) { memcpy(o, j->p, (size_t)n); o += n; }
            j->p += n;
            continue;
        }
        if (j->end - j->p < 2) { free(buf); return fail(j, "JSON 格式错误：转义不完整"); }
        unsigned e = j->p[1];
        j->p += 2;
        unsigned ch;
        switch (e) {
        case '"': ch = '"'; break;
        case '\\': ch = '\\'; break;
        case '/': ch = '/'; break;
        case 'b': ch = '\b'; break;
        case 'f': ch = '\f'; break;
        case 'n': ch = '\n'; break;
        case 'r': ch = '\r'; break;
        case 't': ch = '\t'; break;
        case 'u': {
            unsigned hi, lo;
            if (j->end - j->p < 4 || hex4(j->p, &hi)) { free(buf); return fail(j, "JSON 格式错误：\\u 转义无效"); }
            j->p += 4;
            if (hi >= 0xDC00 && hi <= 0xDFFF) { free(buf); return fail(j, "JSON 格式错误：孤立的低位代理项"); }
            if (hi >= 0xD800 && hi <= 0xDBFF) {
                if (j->end - j->p < 6 || j->p[0] != '\\' || j->p[1] != 'u' || hex4(j->p + 2, &lo)
                    || lo < 0xDC00 || lo > 0xDFFF) {
                    free(buf);
                    return fail(j, "JSON 格式错误：代理对不完整");
                }
                j->p += 6;
                ch = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
            } else {
                ch = hi;
            }
            if (ch == 0) { free(buf); return fail(j, "文本里不能有 \\u0000"); }
            break;
        }
        default:
            free(buf);
            return fail(j, "JSON 格式错误：未知的转义");
        }
        if (o) o = put_utf8(o, ch);
    }
    if (out) { *o = 0; *out = (char *)buf; }
    return 0;
}

static int number(jp *j, long *v, int *is_int)
{
    int neg = 0, integral = 1, overflow = 0;
    long long acc = 0;
    if (j->p < j->end && *j->p == '-') { neg = 1; j->p++; }
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') return fail(j, "JSON 格式错误：数字无效");
    if (*j->p == '0' && j->end - j->p > 1 && j->p[1] >= '0' && j->p[1] <= '9')
        return fail(j, "JSON 格式错误：数字不能有前导 0");
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        if (acc > (LLONG_MAX - 9) / 10) overflow = 1;
        else acc = acc * 10 + (*j->p - '0');
        j->p++;
    }
    if (j->p < j->end && *j->p == '.') {
        integral = 0; j->p++;
        if (j->p >= j->end || *j->p < '0' || *j->p > '9') return fail(j, "JSON 格式错误：数字无效");
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        integral = 0; j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
        if (j->p >= j->end || *j->p < '0' || *j->p > '9') return fail(j, "JSON 格式错误：数字无效");
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (acc > (long long)LONG_MAX) overflow = 1;
    if (is_int) *is_int = integral && !overflow;
    if (v) *v = neg ? -(long)acc : (long)acc;
    return 0;
}

static int lit(jp *j, const char *w)
{
    size_t n = strlen(w);
    if ((size_t)(j->end - j->p) < n || memcmp(j->p, w, n)) return fail(j, "JSON 格式错误");
    j->p += n;
    return 0;
}

static int skip_value(jp *j);

static int skip_container(jp *j, unsigned char close)
{
    if (++j->depth > 16) return fail(j, "JSON 嵌套太深");
    j->p++;
    ws(j);
    if (j->p < j->end && *j->p == close) { j->p++; j->depth--; return 0; }
    for (;;) {
        ws(j);
        if (close == '}') {
            if (str(j, NULL)) return -1;
            ws(j);
            if (j->p >= j->end || *j->p != ':') return fail(j, "JSON 格式错误：缺少冒号");
            j->p++;
            ws(j);
        }
        if (skip_value(j)) return -1;
        ws(j);
        if (j->p >= j->end) return fail(j, "JSON 格式错误：意外结束");
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == close) { j->p++; j->depth--; return 0; }
        return fail(j, "JSON 格式错误：缺少逗号");
    }
}

static int skip_value(jp *j)
{
    ws(j);
    if (j->p >= j->end) return fail(j, "JSON 格式错误：意外结束");
    switch (*j->p) {
    case '"': return str(j, NULL);
    case '{': return skip_container(j, '}');
    case '[': return skip_container(j, ']');
    case 't': return lit(j, "true");
    case 'f': return lit(j, "false");
    case 'n': return lit(j, "null");
    default:  return number(j, NULL, NULL);
    }
}

static int ids_array(jp *j, jreq *r)
{
    if (j->p >= j->end || *j->p != '[') return fail(j, "ids 必须是数组");
    j->p++;
    free(r->ids);
    r->ids = NULL;
    r->n_ids = 0;
    int cap = 0;
    ws(j);
    if (j->p < j->end && *j->p == ']') { j->p++; return 0; }
    for (;;) {
        ws(j);
        long v;
        int is_int;
        if (j->p >= j->end || !((*j->p >= '0' && *j->p <= '9') || *j->p == '-'))
            return fail(j, "ids 里只能是整数");
        if (number(j, &v, &is_int)) return -1;
        if (!is_int || v <= 0) return fail(j, "ids 里只能是正整数");
        if (r->n_ids >= JREQ_MAX_IDS) return fail(j, "ids 太多");
        if (r->n_ids == cap) {
            cap = cap ? cap * 2 : 16;
            long *p = realloc(r->ids, (size_t)cap * sizeof *p);
            if (!p) return fail(j, "内存不足");
            r->ids = p;
        }
        r->ids[r->n_ids++] = v;
        ws(j);
        if (j->p >= j->end) return fail(j, "JSON 格式错误：意外结束");
        if (*j->p == ',') { j->p++; continue; }
        if (*j->p == ']') { j->p++; return 0; }
        return fail(j, "JSON 格式错误：缺少逗号");
    }
}

int jreq_parse(const char *s, size_t len, jreq *r, const char **err)
{
    jp j = { (const unsigned char *)s, (const unsigned char *)s + len, NULL, 0 };
    r->to = r->body = NULL;
    r->ids = NULL;
    r->n_ids = -1;
    ws(&j);
    if (j.p >= j.end || *j.p != '{') { fail(&j, "请求体必须是 JSON 对象"); goto bad; }
    j.p++;
    ws(&j);
    if (j.p < j.end && *j.p == '}') { j.p++; goto done; }
    for (;;) {
        char *key = NULL;
        ws(&j);
        if (str(&j, &key)) goto bad;
        ws(&j);
        if (j.p >= j.end || *j.p != ':') { free(key); fail(&j, "JSON 格式错误：缺少冒号"); goto bad; }
        j.p++;
        ws(&j);
        int rc;
        if (!strcmp(key, "to") || !strcmp(key, "body")) {
            char **dst = key[0] == 't' ? &r->to : &r->body;
            if (j.p >= j.end || *j.p != '"') {
                rc = fail(&j, key[0] == 't' ? "to 必须是字符串" : "body 必须是字符串");
            } else {
                free(*dst);
                *dst = NULL;
                rc = str(&j, dst);
            }
        } else if (!strcmp(key, "ids")) {
            rc = ids_array(&j, r);
        } else {
            rc = skip_value(&j);
        }
        free(key);
        if (rc) goto bad;
        ws(&j);
        if (j.p >= j.end) { fail(&j, "JSON 格式错误：意外结束"); goto bad; }
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') { j.p++; break; }
        fail(&j, "JSON 格式错误：缺少逗号");
        goto bad;
    }
done:
    ws(&j);
    if (j.p != j.end) { fail(&j, "JSON 格式错误：对象后面有多余内容"); goto bad; }
    return 0;
bad:
    *err = j.err ? j.err : "JSON 格式错误";
    jreq_free(r);
    return -1;
}

void jreq_free(jreq *r)
{
    free(r->to);
    free(r->body);
    free(r->ids);
    r->to = r->body = NULL;
    r->ids = NULL;
    r->n_ids = -1;
}

void jfields_free(jfield *f, int n)
{
    for (int i = 0; i < n; i++) {
        free(f[i].str);
        f[i].str = NULL;
        f[i].present = f[i].is_null = 0;
        f[i].num = 0;
    }
}

static int field_value(jp *j, jfield *fd)
{
    static char msg[96];
    static const char *tname[] = {"字符串", " true 或 false", "整数"};
    free(fd->str);
    fd->str = NULL;
    fd->present = 1;
    fd->is_null = 0;
    fd->num = 0;
    if (j->p < j->end && *j->p == 'n') {
        fd->is_null = 1;
        return lit(j, "null");
    }
    int ok;
    switch (fd->type) {
    case JF_STR:
        ok = j->p < j->end && *j->p == '"';
        if (ok) return str(j, &fd->str);
        break;
    case JF_BOOL:
        ok = j->p < j->end && (*j->p == 't' || *j->p == 'f');
        if (ok) {
            fd->num = *j->p == 't';
            return lit(j, fd->num ? "true" : "false");
        }
        break;
    default: {
        ok = j->p < j->end && ((*j->p >= '0' && *j->p <= '9') || *j->p == '-');
        int is_int = 0;
        if (ok && number(j, &fd->num, &is_int)) return -1;
        if (ok && is_int) return 0;
        ok = 0;
        break;
    }
    }
    snprintf(msg, sizeof msg, "%.40s 必须是%s", fd->key, tname[fd->type < 3 ? fd->type : 0]);
    return fail(j, msg);
}

int jfields_parse(const char *s, size_t len, jfield *f, int n, const char **err)
{
    jp j = { (const unsigned char *)s, (const unsigned char *)s + len, NULL, 0 };
    for (int i = 0; i < n; i++) { f[i].str = NULL; f[i].present = f[i].is_null = 0; f[i].num = 0; }
    ws(&j);
    if (j.p >= j.end || *j.p != '{') { fail(&j, "请求体必须是 JSON 对象"); goto bad; }
    j.p++;
    ws(&j);
    if (j.p < j.end && *j.p == '}') { j.p++; goto done; }
    for (;;) {
        char *key = NULL;
        ws(&j);
        if (str(&j, &key)) goto bad;
        ws(&j);
        if (j.p >= j.end || *j.p != ':') { free(key); fail(&j, "JSON 格式错误：缺少冒号"); goto bad; }
        j.p++;
        ws(&j);
        int rc, k;
        for (k = 0; k < n && strcmp(key, f[k].key); k++) {}
        rc = k < n ? field_value(&j, &f[k]) : skip_value(&j);
        free(key);
        if (rc) goto bad;
        ws(&j);
        if (j.p >= j.end) { fail(&j, "JSON 格式错误：意外结束"); goto bad; }
        if (*j.p == ',') { j.p++; continue; }
        if (*j.p == '}') { j.p++; break; }
        fail(&j, "JSON 格式错误：缺少逗号");
        goto bad;
    }
done:
    ws(&j);
    if (j.p != j.end) { fail(&j, "JSON 格式错误：对象后面有多余内容"); goto bad; }
    return 0;
bad:
    *err = j.err ? j.err : "JSON 格式错误";
    jfields_free(f, n);
    return -1;
}

size_t utf8_count(const char *s)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if ((*p & 0xC0) != 0x80) n++;
    return n;
}
