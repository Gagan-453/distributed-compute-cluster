/* wire.c — see wire.h */
#include "wire.h"

#include <stdlib.h>
#include <string.h>

void wb_init(wbuf_t *b)
{
    b->data = NULL;
    b->len = b->cap = 0;
    b->err = 0;
}

void wb_free(wbuf_t *b)
{
    free(b->data);
    wb_init(b);
}

static int wb_reserve(wbuf_t *b, size_t extra)
{
    if (b->err)
        return -1;
    if (b->len + extra <= b->cap)
        return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + extra)
        nc *= 2;
    uint8_t *p = realloc(b->data, nc);
    if (!p) {
        b->err = 1;
        return -1;
    }
    b->data = p;
    b->cap = nc;
    return 0;
}

void wb_u8(wbuf_t *b, uint8_t v)
{
    if (wb_reserve(b, 1))
        return;
    b->data[b->len++] = v;
}

void wb_u32(wbuf_t *b, uint32_t v)
{
    if (wb_reserve(b, 4))
        return;
    uint8_t *p = b->data + b->len;
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
    b->len += 4;
}

void wb_i32(wbuf_t *b, int32_t v) { wb_u32(b, (uint32_t)v); }

void wb_u64(wbuf_t *b, uint64_t v)
{
    wb_u32(b, (uint32_t)(v >> 32));
    wb_u32(b, (uint32_t)v);
}

void wb_i64(wbuf_t *b, int64_t v) { wb_u64(b, (uint64_t)v); }

void wb_raw(wbuf_t *b, const void *p, size_t n)
{
    if (n == 0 || wb_reserve(b, n))
        return;
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void wb_blob(wbuf_t *b, const void *p, uint32_t n)
{
    wb_u32(b, n);
    wb_raw(b, p, n);
}

void wb_str(wbuf_t *b, const char *s)
{
    size_t n = s ? strlen(s) : 0;
    wb_blob(b, s, (uint32_t)n);
}

/* ------------------------------------------------------------------ */

void rb_init(rbuf_t *r, const void *p, size_t len)
{
    r->p = p;
    r->len = len;
    r->off = 0;
    r->err = 0;
}

static int need(rbuf_t *r, size_t n)
{
    if (r->err || r->len - r->off < n) {
        r->err = 1;
        return -1;
    }
    return 0;
}

uint8_t rb_u8(rbuf_t *r)
{
    if (need(r, 1))
        return 0;
    return r->p[r->off++];
}

uint32_t rb_u32(rbuf_t *r)
{
    if (need(r, 4))
        return 0;
    const uint8_t *p = r->p + r->off;
    r->off += 4;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int32_t rb_i32(rbuf_t *r) { return (int32_t)rb_u32(r); }

uint64_t rb_u64(rbuf_t *r)
{
    uint64_t hi = rb_u32(r);
    uint64_t lo = rb_u32(r);
    return (hi << 32) | lo;
}

int64_t rb_i64(rbuf_t *r) { return (int64_t)rb_u64(r); }

const uint8_t *rb_blob(rbuf_t *r, uint32_t *n)
{
    uint32_t len = rb_u32(r);
    if (need(r, len)) {
        *n = 0;
        return NULL;
    }
    const uint8_t *p = r->p ? r->p + r->off : (const uint8_t *)"";
    r->off += len;
    *n = len;
    return p;
}

int rb_str(rbuf_t *r, char *out, size_t outsz)
{
    uint32_t n;
    const uint8_t *p = rb_blob(r, &n);
    if (outsz)
        out[0] = '\0';
    if (!p)
        return -1;
    if (n >= outsz) {
        r->err = 1;
        return -1;
    }
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}
