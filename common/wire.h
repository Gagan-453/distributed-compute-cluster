/*
 * wire.h — portable (big-endian) serialisation of message payloads.
 *
 * Never memcpy a C struct onto the wire: padding and endianness differ
 * between compilers/architectures (your team may mix Linux x86 and
 * Apple Silicon). Build payloads field by field with wb_*, read them
 * back with rb_* in the same order.
 *
 *   wbuf_t b; wb_init(&b);
 *   wb_u32(&b, job_id); wb_str(&b, "hello");
 *   conn_send_wb(conn, MSG_X, &b);
 *   wb_free(&b);
 *
 *   rbuf_t r; rb_init(&r, msg.data, msg.len);
 *   uint32_t id = rb_u32(&r); char s[64]; rb_str(&r, s, sizeof s);
 *   if (r.err) { ...malformed message... }
 */
#ifndef OSN_WIRE_H
#define OSN_WIRE_H

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint8_t *data;
    size_t   len, cap;
    int      err;          /* set on allocation failure; sticky */
} wbuf_t;

void wb_init(wbuf_t *b);
void wb_free(wbuf_t *b);
void wb_u8 (wbuf_t *b, uint8_t v);
void wb_u32(wbuf_t *b, uint32_t v);
void wb_i32(wbuf_t *b, int32_t v);
void wb_u64(wbuf_t *b, uint64_t v);
void wb_i64(wbuf_t *b, int64_t v);
void wb_raw(wbuf_t *b, const void *p, size_t n);    /* no length prefix */
void wb_blob(wbuf_t *b, const void *p, uint32_t n); /* u32 length + bytes */
void wb_str(wbuf_t *b, const char *s);              /* blob without the NUL */

typedef struct {
    const uint8_t *p;
    size_t         len, off;
    int            err;    /* set when reading past the end; sticky */
} rbuf_t;

void           rb_init(rbuf_t *r, const void *p, size_t len);
uint8_t        rb_u8 (rbuf_t *r);
uint32_t       rb_u32(rbuf_t *r);
int32_t        rb_i32(rbuf_t *r);
uint64_t       rb_u64(rbuf_t *r);
int64_t        rb_i64(rbuf_t *r);
/* Returns a pointer INTO the message buffer (valid until msg_free). */
const uint8_t *rb_blob(rbuf_t *r, uint32_t *n);
/* Copies a string into out (NUL-terminated). -1 + r->err if it doesn't fit. */
int            rb_str(rbuf_t *r, char *out, size_t outsz);

#endif /* OSN_WIRE_H */
