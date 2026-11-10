/*
 * server.c — the scheduler's event loop: accept, read, dispatch, flush,
 * and run the periodic timers (heartbeat check, cron, scheduling pass).
 */
#include "sched.h"
#include "discovery.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define LOOP_TIMEOUT_MS   100
#define HB_CHECK_EVERY_MS 500

static void peer_add(int fd, const char *addr)
{
    peer_t *p = calloc(1, sizeof *p);
    if (!p || !(p->conn = conn_new(fd))) {
        free(p);
        close(fd);
        return;
    }
    str_copy(p->addr, sizeof p->addr, addr);
    if (g.npeers == g.cap_peers) {
        int nc = g.cap_peers ? g.cap_peers * 2 : 16;
        peer_t **np = realloc(g.peers, (size_t)nc * sizeof *np);
        if (!np) {
            conn_free(p->conn);
            free(p);
            return;
        }
        g.peers = np;
        g.cap_peers = nc;
    }
    g.peers[g.npeers++] = p;
}

static void peer_close(peer_t *p)
{
    if (p->kind == PEER_WORKER && p->worker) {
        worker_connection_lost(p->worker);
        p->worker->conn = NULL;
    } else if (p->kind == PEER_CLIENT && p->client) {
        log_line("Client '%s' disconnected (%s)", p->client->user, p->addr);
        free(p->client);
    }
    conn_free(p->conn);
    free(p);
}

static void accept_all(void)
{
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int fd = accept(g.listen_fd, (struct sockaddr *)&a, &al);
        if (fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                log_line("accept failed: %s", strerror(errno));
            return;
        }
        set_nonblocking(fd);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        char addr[64];
        sockaddr_to_str(&a, addr, sizeof addr);
        peer_add(fd, addr);
    }
}

static void dispatch(peer_t *p, msg_t *m)
{
    switch (p->kind) {
    case PEER_UNKNOWN:
        if (m->type == MSG_C_HELLO)
            on_client_hello(p, m);
        else if (m->type == MSG_W_REGISTER)
            on_worker_register(p, m);
        else {
            log_line("Unexpected first message %s from %s; dropping connection",
                     msg_type_str(m->type), p->addr);
            p->conn->closed = 1;
        }
        break;
    case PEER_CLIENT:
        handle_client_msg(p, m);
        break;
    case PEER_WORKER:
        handle_worker_msg(p, m);
        break;
    }
}

static void read_peer(peer_t *p)
{
    int r = conn_read(p->conn);
    if (r == 0 || r == -1) {
        p->conn->closed = 1;
        /* fall through: there may still be complete frames buffered */
    }
    msg_t m;
    int rc;
    while ((rc = conn_next_msg(p->conn, &m)) == 1) {
        dispatch(p, &m);
        msg_free(&m);
    }
    if (rc < 0) {
        log_line("Protocol error from %s; dropping connection", p->addr);
        p->conn->closed = 1;
    }
}

static void run_timers(void)
{
    int64_t now = now_ms();
    if (now - g.last_hb_check_ms >= HB_CHECK_EVERY_MS) {
        g.last_hb_check_ms = now;
        workers_check_heartbeats(now);
    }
    if (now - g.last_cron_ms >= 1000) {
        g.last_cron_ms = now;
        cron_tick(now);
    }
    /* 4A: schedule on every relevant event, and at least once per second. */
    if (g.pass_requested || now - g.last_pass_ms >= SCHED_TICK_MS) {
        g.pass_requested = 0;
        g.last_pass_ms = now;
        schedule_pass();
    }
}

void server_run(void)
{
    struct pollfd *pfds = NULL;
    int cap = 0;

    for (;;) {
        int need = g.npeers + 2;
        if (need > cap) {
            cap = need * 2;
            struct pollfd *np = realloc(pfds, (size_t)cap * sizeof *np);
            if (!np)
                abort();
            pfds = np;
        }
        int n = 0;
        pfds[n++] = (struct pollfd){g.listen_fd, POLLIN, 0};
        pfds[n++] = (struct pollfd){g.udp_fd, POLLIN, 0};   /* fd -1 is ignored by poll */
        int npeers_polled = g.npeers;
        for (int i = 0; i < npeers_polled; i++) {
            conn_t *c = g.peers[i]->conn;
            pfds[n++] = (struct pollfd){c->fd, (short)(POLLIN | (conn_pending(c) ? POLLOUT : 0)), 0};
        }

        int pr = poll(pfds, (nfds_t)n, LOOP_TIMEOUT_MS);
        if (pr < 0 && errno != EINTR) {
            log_line("poll failed: %s", strerror(errno));
            abort();
        }

        if (pr > 0) {
            if (pfds[0].revents & POLLIN)
                accept_all();
            if (g.udp_fd >= 0 && (pfds[1].revents & POLLIN)) {
                char who[64];
                if (discovery_responder_handle(g.udp_fd, g.port, who, sizeof who))
                    log_line("Discovery request from %s answered (TCP port %u)", who, g.port);
            }
            for (int i = 0; i < npeers_polled; i++) {
                short re = pfds[2 + i].revents;
                peer_t *p = g.peers[i];
                if (re & (POLLIN | POLLHUP | POLLERR))
                    read_peer(p);
                if ((re & POLLOUT) && !p->conn->closed)
                    conn_flush(p->conn);
            }
        }

        run_timers();

        /* Push out whatever handlers/timers queued, then reap dead peers. */
        for (int i = 0; i < g.npeers; i++)
            if (!g.peers[i]->conn->closed && conn_pending(g.peers[i]->conn))
                conn_flush(g.peers[i]->conn);
        for (int i = 0; i < g.npeers;) {
            if (g.peers[i]->conn->closed) {
                peer_close(g.peers[i]);
                g.peers[i] = g.peers[--g.npeers];
            } else {
                i++;
            }
        }
    }
}
