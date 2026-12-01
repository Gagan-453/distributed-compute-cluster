/*
 * client main —
 *   ./client [<scheduler_ip> <scheduler_port>] [-user <username>] [-discovery-port <port>]
 *
 * One thread, poll() over stdin and the scheduler socket, so [Event]s show
 * up even while the user sits idle at the prompt (Section 3).
 */
#include "client.h"
#include "discovery.h"
#include "spec.h"
#include "util.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

cstate_t C;
volatile sig_atomic_t g_sigint = 0;
static linebuf_t g_in;

static void on_sigint(int s)
{
    (void)s;
    g_sigint = 1;
}

static void usage(const char *a0)
{
    fprintf(stderr, "usage: %s [<scheduler_ip> <scheduler_port>] [-user <username>] "
                    "[-discovery-port <port>]\n", a0);
    exit(2);
}

static void parse_args(int argc, char **argv)
{
    int i = 1;
    if (argc >= 3 && argv[1][0] != '-') {
        str_copy(C.fb_ip, sizeof C.fb_ip, argv[1]);
        if (parse_port(argv[2], &C.fb_port) != 0)
            usage(argv[0]);
        C.have_fb = 1;
        i = 3;
    }
    for (; i < argc; i++) {
        if (i + 1 >= argc)
            usage(argv[0]);
        if (!strcmp(argv[i], "-user")) {
            const char *u = argv[++i];
            if (!username_valid(u)) {
                fprintf(stderr, "invalid username '%s' (1-31 chars of A-Z a-z 0-9 _ - .)\n", u);
                exit(2);
            }
            str_copy(C.user, sizeof C.user, u);
        } else if (!strcmp(argv[i], "-discovery-port")) {
            if (parse_port(argv[++i], &C.disc_port) != 0)
                usage(argv[0]);
        } else {
            usage(argv[0]);
        }
    }
}

static int connect_scheduler(void)
{
    char ip[64];
    uint16_t port;
    if (discovery_find(C.disc_port, ip, sizeof ip, &port) == 0) {
        /* found over UDP */
    } else if (C.have_fb) {
        printf("[Client] No discovery reply, using fallback %s:%u.\n", C.fb_ip, C.fb_port);
        str_copy(ip, sizeof ip, C.fb_ip);
        port = C.fb_port;
    } else {
        fprintf(stderr, "[Client] No discovery reply and no fallback address given.\n");
        return -1;
    }
    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        fprintf(stderr, "[Client] Cannot connect to %s:%u: %s\n", ip, port, strerror(errno));
        return -1;
    }
    set_nonblocking(fd);
    C.conn = conn_new(fd);
    printf("[Client] Connected to Scheduler.\n");
    return 0;
}

/* Blocking line read on stdin through the same linebuf the loop uses. */
static int read_line_stdin(char *out, size_t n)
{
    for (;;) {
        if (linebuf_next(&g_in, out, n))
            return 0;
        int r = linebuf_read(&g_in, STDIN_FILENO);
        if (r <= 0)
            return -1;
    }
}

/* Sends C.user; returns 0 when the scheduler accepts it. */
static int send_login(void)
{
    wbuf_t b;
    wb_init(&b);
    wb_str(&b, C.user);
    conn_send_wb(C.conn, MSG_C_HELLO, &b);
    wb_free(&b);
    if (conn_flush_blocking(C.conn) < 0)
        return -1;

    msg_t m;
    if (conn_recv_blocking(C.conn, &m, 5000) != 1) {
        fprintf(stderr, "[Client] No login reply from scheduler.\n");
        return -1;
    }
    int ok = (m.type == MSG_S_LOGIN_OK);
    if (!ok)
        printf("[Client] Login rejected: %.*s\n", (int)(m.len > 4 ? m.len - 4 : 0), (char *)m.data + 4);
    msg_free(&m);
    return ok ? 0 : -1;
}

static int login(void)
{
    while (!C.user[0]) {
        printf("Username: ");
        fflush(stdout);
        char line[128];
        if (read_line_stdin(line, sizeof line) < 0)
            return -1;
        if (username_valid(line))
            str_copy(C.user, sizeof C.user, line);
        else
            printf("Invalid username: use 1-31 characters from letters, digits, _ - .\n");
    }
    if (send_login() < 0)
        return -1;
    printf("Logged in as %s.\n", C.user);
    return 0;
}

static void show_prompt(void)
{
    if (!C.awaiting && !C.following) {
        printf("client> ");
        fflush(stdout);
    }
}

static void print_blob(rbuf_t *r, const char *prefix, int clear_line)
{
    uint32_t n;
    const uint8_t *d = rb_blob(r, &n);
    if (!d)
        return;
    if (clear_line)
        printf("\r\033[K");   /* wipe a half-printed "client> " */
    if (prefix)
        fputs(prefix, stdout);
    fwrite(d, 1, n, stdout);
    if (n == 0 || d[n - 1] != '\n')
        putchar('\n');
}

static void handle_server_msg(msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    int idle_before = !C.awaiting && !C.following;

    switch (m->type) {
    case MSG_S_EVENT:
        print_blob(&r, NULL, idle_before);
        break;
    case MSG_S_TEXT:
        print_blob(&r, NULL, 0);
        C.awaiting = 0;
        break;
    case MSG_S_ERROR:
        print_blob(&r, "[Client] Error: ", 0);
        C.awaiting = 0;
        C.following = 0;
        break;
    case MSG_S_SUBMIT_RESP: {
        uint8_t code = rb_u8(&r);
        uint32_t id = rb_u32(&r);
        char msg[512];
        rb_str(&r, msg, sizeof msg);
        switch (code) {
        case SUBMIT_OK:
            printf("[Client] Job submitted%s%s.\n", msg[0] ? " " : "", msg);
            printf("[Client] Job ID assigned: %u\n", id);
            break;
        case SUBMIT_CRON_OK:
            printf("[Client] Recurring job registered. Template ID: %u\n", id);
            break;
        case SUBMIT_QUEUE_FULL:
            printf("[Client] The job queue is full (%d jobs). Try again later.\n", JOB_QUEUE_CAPACITY);
            break;
        default:
            printf("[Client] Submit rejected: %s\n", msg[0] ? msg : "invalid request");
            break;
        }
        C.awaiting = 0;
        break;
    }
    case MSG_S_LOG_DATA: {
        rb_u32(&r);                     /* job id */
        uint32_t n;
        const uint8_t *d = rb_blob(&r, &n);
        if (d)
            fwrite(d, 1, n, stdout);
        fflush(stdout);
        break;
    }
    case MSG_S_LOG_END: {
        rb_u32(&r);
        char footer[256];
        rb_str(&r, footer, sizeof footer);
        if (footer[0])
            printf("%s\n", footer);
        C.awaiting = 0;
        C.following = 0;
        break;
    }
    default:
        printf("[Client] (unexpected message %u from scheduler)\n", m->type);
        break;
    }
    show_prompt();
}

static void handle_sigint(void)
{
    g_sigint = 0;
    if (C.following) {
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, C.follow_job);
        conn_send_wb(C.conn, MSG_C_LOGS_STOP, &b);
        wb_free(&b);
        C.following = 0;
        C.awaiting = 0;
        printf("\n");
    } else {
        printf("\n(use 'quit' to exit)\n");
        C.awaiting = 0;
    }
    show_prompt();
}

static int client_reconnect(void)
{
    printf("\n[Client] Lost connection to scheduler. Reconnecting...\n");
    if (C.conn) {
        conn_free(C.conn);
        C.conn = NULL;
    }
    C.awaiting = 0;
    C.following = 0;

    /* The scheduler may just be restarting: retry (rediscovery each time) before giving up. */
    int connected = 0;
    for (int attempt = 0; attempt < 5 && !connected; attempt++) {
        if (attempt > 0)
            sleep(2);
        connected = (connect_scheduler() == 0);
    }
    if (!connected) {
        fprintf(stderr, "[Client] Reconnect failed: scheduler unreachable.\n");
        return -1;
    }
    if (send_login() < 0) {
        fprintf(stderr, "[Client] Reconnect failed: login rejected.\n");
        return -1;
    }
    printf("Logged in as %s.\n", C.user);
    show_prompt();
    return 0;
}

int main(int argc, char **argv)
{
    memset(&C, 0, sizeof C);
    C.disc_port = DEFAULT_DISCOVERY_PORT;
    parse_args(argc, argv);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;      /* no SA_RESTART so poll() wakes up */
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (connect_scheduler() < 0 || login() < 0)
        return 1;

    int stdin_open = 1;
    show_prompt();
    for (;;) {
        if (g_sigint)
            handle_sigint();
        if (!stdin_open && !C.awaiting && !C.following)
            break;   /* input ended (piped commands) and nothing pending */

        struct pollfd p[2];
        p[0] = (struct pollfd){stdin_open ? STDIN_FILENO : -1, POLLIN, 0};
        p[1] = (struct pollfd){C.conn->fd, (short)(POLLIN | (conn_pending(C.conn) ? POLLOUT : 0)), 0};
        int pr = poll(p, 2, 250);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            perror("poll");
            break;
        }

        if (p[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            int rr = conn_read(C.conn);
            msg_t m;
            while (conn_next_msg(C.conn, &m) == 1) {
                handle_server_msg(&m);
                msg_free(&m);
            }
            if (rr == 0 || rr == -1) {
                if (client_reconnect() < 0)
                    break;
                continue;
            }
        }

        if (p[0].revents & (POLLIN | POLLHUP)) {
            int rr = linebuf_read(&g_in, STDIN_FILENO);
            char line[2048];
            while (linebuf_next(&g_in, line, sizeof line)) {
                if (C.following)
                    continue;   /* typing is ignored while following logs */
                if (run_command(line) == CMD_QUIT)
                    goto out;
                show_prompt();
            }
            if (rr <= 0)
                stdin_open = 0;
        }

        if (conn_flush(C.conn) < 0) {
            if (client_reconnect() < 0)
                break;
            continue;
        }
    }
out:
    conn_flush_blocking(C.conn);
    conn_free(C.conn);
    return 0;
}
