/* util.h — small helpers used by all three programs. */
#ifndef OSN_UTIL_H
#define OSN_UTIL_H

#include <stdint.h>
#include <stddef.h>

/* Monotonic milliseconds. Use for ALL timers (heartbeats, deadlines, aging);
 * never use wall-clock time for measuring intervals. */
int64_t now_ms(void);

int  parse_u32(const char *s, uint32_t *out);   /* digits only; 0 on success */
int  parse_port(const char *s, uint16_t *out);  /* 1..65535; 0 on success */
void str_copy(char *dst, size_t dstsz, const char *src);
int  mkdir_p(const char *path, unsigned mode);

/* Growable string builder for multi-line replies (nodes, status, crons). */
typedef struct { char *s; size_t len, cap; } sbuf_t;
void sb_init(sbuf_t *b);
void sb_free(sbuf_t *b);
void sb_printf(sbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Line reader on top of read(2). Use this instead of fgets() whenever
 * you also poll() the same fd: stdio buffering hides data from poll(). */
typedef struct { char buf[4096]; size_t len; } linebuf_t;
int linebuf_read(linebuf_t *lb, int fd);                 /* >0 read, 0 EOF, -1 error */
int linebuf_next(linebuf_t *lb, char *out, size_t outsz); /* 1 if a full line was taken */

#endif /* OSN_UTIL_H */
