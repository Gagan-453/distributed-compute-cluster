/*
 * net.h — TCP helpers and a framed, buffered connection (conn_t).
 *
 * TCP is a byte stream: one send() can arrive as several recv()s and two
 * sends can arrive in one recv(). conn_t hides that. You queue whole
 * messages with conn_send*() and pull whole messages out with
 * conn_next_msg(); partial data waits in the buffers.
 *
 * Typical event-loop use (sockets are non-blocking):
 *
 *   poll: events = POLLIN | (conn_pending(c) ? POLLOUT : 0)
 *   on POLLIN:  r = conn_read(c); if (r == 0 || r == -1) -> peer gone
 *               while (conn_next_msg(c, &m) == 1) { handle(&m); msg_free(&m); }
 *   on POLLOUT: conn_flush(c);
 *
 * conn_send() never blocks: it only appends to the out-buffer. That is what
 * keeps a slow worker (or a 30 MB file transfer) from freezing the scheduler.
 */
#ifndef OSN_NET_H
#define OSN_NET_H

#include <stdint.h>
#include <stddef.h>
#include "wire.h"

typedef struct {
    uint32_t type;
    uint32_t len;
    uint8_t *data;   /* malloc'd, len+1 bytes, NUL-terminated for convenience */
} msg_t;

typedef struct conn {
    int      fd;
    uint8_t *in;  size_t in_len,  in_cap;
    uint8_t *out; size_t out_len, out_off, out_cap;
    int      closed;          /* set once a read/write fails or EOF is seen */
} conn_t;

int  set_nonblocking(int fd);
int  tcp_listen(uint16_t port);                       /* -1 on error (errno set) */
int  tcp_connect(const char *host, uint16_t port);    /* blocking connect; -1 on error */
void sockaddr_to_str(const void *sa, char *out, size_t outsz); /* "ip:port" */

conn_t *conn_new(int fd);
void    conn_free(conn_t *c);                         /* closes fd */

int  conn_send(conn_t *c, uint32_t type, const void *payload, uint32_t len);
int  conn_send_wb(conn_t *c, uint32_t type, const wbuf_t *b);
int  conn_send_empty(conn_t *c, uint32_t type);
int  conn_pending(const conn_t *c);                   /* bytes waiting to be written? */
int  conn_flush(conn_t *c);                           /* non-blocking; -1 if peer gone */
int  conn_flush_blocking(conn_t *c);                  /* waits until all sent */

int  conn_read(conn_t *c);          /* >0 bytes, 0 EOF, -1 error, -2 nothing right now */
int  conn_next_msg(conn_t *c, msg_t *m);   /* 1 got one, 0 need more data, -1 bad frame */
/* Wait (up to timeout_ms, -1 = forever) for one full message.
 * 1 = got one, 0 = timeout, -1 = connection closed/error. */
int  conn_recv_blocking(conn_t *c, msg_t *m, int timeout_ms);
void msg_free(msg_t *m);

#endif /* OSN_NET_H */
