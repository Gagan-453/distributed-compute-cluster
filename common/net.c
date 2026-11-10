/* net.c — see net.h */
#include "net.h"
#include "protocol.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int set_nonblocking(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0)
        return -1;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

int tcp_listen(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 64) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}

int tcp_connect(const char *host, uint16_t port)
{
    char portstr[8];
    snprintf(portstr, sizeof portstr, "%u", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res)
        return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}

void sockaddr_to_str(const void *sa, char *out, size_t outsz)
{
    const struct sockaddr_in *in = sa;
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &in->sin_addr, ip, sizeof ip);
    snprintf(out, outsz, "%s:%u", ip, ntohs(in->sin_port));
}

/* ------------------------------------------------------------------ */

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int reserve(uint8_t **buf, size_t *cap, size_t need)
{
    if (need <= *cap)
        return 0;
    size_t nc = *cap ? *cap : 4096;
    while (nc < need)
        nc *= 2;
    uint8_t *p = realloc(*buf, nc);
    if (!p)
        return -1;
    *buf = p;
    *cap = nc;
    return 0;
}

conn_t *conn_new(int fd)
{
    conn_t *c = calloc(1, sizeof *c);
    if (c)
        c->fd = fd;
    return c;
}

void conn_free(conn_t *c)
{
    if (!c)
        return;
    if (c->fd >= 0)
        close(c->fd);
    free(c->in);
    free(c->out);
    free(c);
}

int conn_send(conn_t *c, uint32_t type, const void *payload, uint32_t len)
{
    if (!c || c->closed || len > MAX_FRAME_PAYLOAD)
        return -1;
    /* Reclaim already-written space before growing. */
    if (c->out_off > 0) {
        memmove(c->out, c->out + c->out_off, c->out_len - c->out_off);
        c->out_len -= c->out_off;
        c->out_off = 0;
    }
    if (reserve(&c->out, &c->out_cap, c->out_len + FRAME_HDR_LEN + len))
        return -1;
    uint8_t *p = c->out + c->out_len;
    put32(p, PROTO_MAGIC);
    put32(p + 4, type);
    put32(p + 8, len);
    if (len)
        memcpy(p + FRAME_HDR_LEN, payload, len);
    c->out_len += FRAME_HDR_LEN + len;
    return 0;
}

int conn_send_wb(conn_t *c, uint32_t type, const wbuf_t *b)
{
    if (b->err || b->len > MAX_FRAME_PAYLOAD)
        return -1;
    return conn_send(c, type, b->data, (uint32_t)b->len);
}

int conn_send_empty(conn_t *c, uint32_t type) { return conn_send(c, type, NULL, 0); }

int conn_pending(const conn_t *c) { return c && c->out_off < c->out_len; }

int conn_flush(conn_t *c)
{
    while (c->out_off < c->out_len) {
        /* SIGPIPE is ignored in every main(), so a dead peer gives EPIPE. */
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len - c->out_off, 0);
        if (n > 0) {
            c->out_off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        c->closed = 1;
        return -1;
    }
    c->out_off = c->out_len = 0;
    return 0;
}

int conn_flush_blocking(conn_t *c)
{
    while (conn_pending(c)) {
        if (conn_flush(c) < 0)
            return -1;
        if (!conn_pending(c))
            break;
        struct pollfd p = {c->fd, POLLOUT, 0};
        if (poll(&p, 1, -1) < 0 && errno != EINTR)
            return -1;
    }
    return 0;
}

int conn_read(conn_t *c)
{
    if (reserve(&c->in, &c->in_cap, c->in_len + 65536))
        return -1;
    ssize_t n = recv(c->fd, c->in + c->in_len, c->in_cap - c->in_len, 0);
    if (n > 0) {
        c->in_len += (size_t)n;
        return (int)n;
    }
    if (n == 0) {
        c->closed = 1;
        return 0;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return -2;
    c->closed = 1;
    return -1;
}

int conn_next_msg(conn_t *c, msg_t *m)
{
    if (c->in_len < FRAME_HDR_LEN)
        return 0;
    if (get32(c->in) != PROTO_MAGIC)
        return -1;
    uint32_t type = get32(c->in + 4);
    uint32_t len = get32(c->in + 8);
    if (len > MAX_FRAME_PAYLOAD)
        return -1;
    if (c->in_len < FRAME_HDR_LEN + (size_t)len)
        return 0;

    m->type = type;
    m->len = len;
    m->data = malloc((size_t)len + 1);
    if (!m->data)
        return -1;
    memcpy(m->data, c->in + FRAME_HDR_LEN, len);
    m->data[len] = '\0';

    size_t used = FRAME_HDR_LEN + (size_t)len;
    memmove(c->in, c->in + used, c->in_len - used);
    c->in_len -= used;
    return 1;
}

int conn_recv_blocking(conn_t *c, msg_t *m, int timeout_ms)
{
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        int r = conn_next_msg(c, m);
        if (r == 1)
            return 1;
        if (r < 0)
            return -1;
        int left = -1;
        if (timeout_ms >= 0) {
            left = (int)(deadline - now_ms());
            if (left <= 0)
                return 0;
        }
        struct pollfd p = {c->fd, POLLIN, 0};
        int pr = poll(&p, 1, left);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (pr == 0)
            return 0;
        int rr = conn_read(c);
        if (rr == 0 || rr == -1)
            return -1;
    }
}

void msg_free(msg_t *m)
{
    free(m->data);
    m->data = NULL;
    m->len = 0;
}
