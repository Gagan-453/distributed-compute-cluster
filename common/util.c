/* util.c — see util.h */
#include "util.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int parse_u32(const char *s, uint32_t *out)
{
    if (!s || !*s)
        return -1;
    for (const char *p = s; *p; p++)
        if (*p < '0' || *p > '9')
            return -1;
    errno = 0;
    unsigned long long v = strtoull(s, NULL, 10);
    if (errno || v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

int parse_port(const char *s, uint16_t *out)
{
    uint32_t v;
    if (parse_u32(s, &v) || v == 0 || v > 65535)
        return -1;
    *out = (uint16_t)v;
    return 0;
}

void str_copy(char *dst, size_t dstsz, const char *src)
{
    if (!dstsz)
        return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dstsz)
        n = dstsz - 1;
    if (n)
        memcpy(dst, src, n);
    dst[n] = '\0';
}

int mkdir_p(const char *path, unsigned mode)
{
    char tmp[1024];
    str_copy(tmp, sizeof tmp, path);
    if (!tmp[0])
        return -1;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, (mode_t)mode) < 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, (mode_t)mode) < 0 && errno != EEXIST)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */

void sb_init(sbuf_t *b)
{
    b->s = NULL;
    b->len = b->cap = 0;
}

void sb_free(sbuf_t *b)
{
    free(b->s);
    sb_init(b);
}

void sb_printf(sbuf_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0)
        return;
    if (b->len + (size_t)need + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 256;
        while (nc < b->len + (size_t)need + 1)
            nc *= 2;
        char *p = realloc(b->s, nc);
        if (!p)
            return;
        b->s = p;
        b->cap = nc;
    }
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)need;
}

/* ------------------------------------------------------------------ */

int linebuf_read(linebuf_t *lb, int fd)
{
    if (lb->len >= sizeof lb->buf - 1)
        lb->len = 0; /* absurdly long line: drop it */
    ssize_t n;
    do {
        n = read(fd, lb->buf + lb->len, sizeof lb->buf - 1 - lb->len);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -1;
    lb->len += (size_t)n;
    return (int)n;
}

int linebuf_next(linebuf_t *lb, char *out, size_t outsz)
{
    char *nl = memchr(lb->buf, '\n', lb->len);
    if (!nl)
        return 0;
    size_t linelen = (size_t)(nl - lb->buf);
    size_t copy = linelen < outsz - 1 ? linelen : outsz - 1;
    memcpy(out, lb->buf, copy);
    out[copy] = '\0';
    if (copy && out[copy - 1] == '\r')
        out[copy - 1] = '\0';
    memmove(lb->buf, nl + 1, lb->len - linelen - 1);
    lb->len -= linelen + 1;
    return 1;
}
