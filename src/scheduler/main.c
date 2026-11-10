/*
 * scheduler main — ./scheduler <port> <FIFO|PRIORITY> [-discovery-port <port>]
 */
#include "sched.h"
#include "discovery.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

sched_t g;

static void usage(const char *argv0)
{
    fprintf(stderr, "usage: %s <port> <FIFO|PRIORITY> [-discovery-port <port>]\n", argv0);
    exit(2);
}

int main(int argc, char **argv)
{
    memset(&g, 0, sizeof g);
    g.disc_port = DEFAULT_DISCOVERY_PORT;
    g.next_worker_id = FIRST_WORKER_ID;
    g.listen_fd = g.udp_fd = -1;

    if (argc < 3 || parse_port(argv[1], &g.port) != 0)
        usage(argv[0]);
    if (!strcmp(argv[2], "FIFO"))
        g.algo = ALGO_FIFO;
    else if (!strcmp(argv[2], "PRIORITY"))
        g.algo = ALGO_PRIORITY;
    else
        usage(argv[0]);
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "-discovery-port") && i + 1 < argc) {
            if (parse_port(argv[++i], &g.disc_port) != 0)
                usage(argv[0]);
        } else {
            usage(argv[0]);
        }
    }

    signal(SIGPIPE, SIG_IGN);   /* a dead peer must give EPIPE, not kill us */
    log_init("SCHEDULER");

    g.listen_fd = tcp_listen(g.port);
    if (g.listen_fd < 0) {
        log_line("ERROR: cannot listen on TCP port %u: %s", g.port, strerror(errno));
        return 1;
    }
    set_nonblocking(g.listen_fd);
    log_line("Started on port %u. Algorithm: %s", g.port, algo_str(g.algo));

    g.udp_fd = discovery_responder_open(g.disc_port);
    if (g.udp_fd < 0)
        log_line("WARNING: discovery disabled, cannot bind UDP port %u: %s",
                 g.disc_port, strerror(errno));
    else
        log_line("Discovery responder listening on UDP port %u.", g.disc_port);

    log_line("Listening for incoming connections...");
    server_run();
    return 0;
}
