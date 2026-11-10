/* notify.c — sending text, errors and [Event]s to clients. */
#include "sched.h"
#include "util.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void send_blob(conn_t *c, uint32_t type, const char *text, size_t len)
{
    wbuf_t b;
    wb_init(&b);
    wb_blob(&b, text, (uint32_t)len);
    conn_send_wb(c, type, &b);
    wb_free(&b);
}

void reply_textbuf(conn_t *c, const char *text, size_t len)
{
    send_blob(c, MSG_S_TEXT, text, len);
}

void reply_text(conn_t *c, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    send_blob(c, MSG_S_TEXT, buf, strlen(buf));
}

void reply_error(conn_t *c, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    send_blob(c, MSG_S_ERROR, buf, strlen(buf));
}

/* Only the job's owner gets its events (Section 3). Several connections may
 * share a username (KG and Legz both log in as "kg"): all of them get it. */
void notify_user(const char *user, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    for (int i = 0; i < g.npeers; i++) {
        peer_t *p = g.peers[i];
        if (p->kind == PEER_CLIENT && p->client && !p->conn->closed &&
            !strcmp(p->client->user, user))
            send_blob(p->conn, MSG_S_EVENT, buf, strlen(buf));
    }
}
