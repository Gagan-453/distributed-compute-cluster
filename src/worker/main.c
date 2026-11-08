/*
 * worker main —
 *   ./worker [<scheduler_ip> <scheduler_port>] -cores <n> -ram <MB> [-gpu <n>] [-discovery-port <p>]
 *
 * Lifecycle: discover (or fall back) -> connect -> register -> session.
 * If the session ends because the connection dropped: kill running jobs,
 * forget the old ID, rediscover and register again as a new worker.
 */
#include "worker.h"
#include "discovery.h"
#include "log.h"
#include "util.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

wstate_t W;
volatile sig_atomic_t g_sigint = 0;

static void on_sigint(int sig)
{
    (void)sig;
    g_sigint = 1;   /* handled like "drain" in the loop (Section 9) */
}

static void usage(const char *a0)
{
    fprintf(stderr, "usage: %s [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> "
                    "[-gpu <num>] [-discovery-port <port>]\n", a0);
    exit(2);
}

static void parse_args(int argc, char **argv)
{
    int i = 1;
    if (argc >= 3 && argv[1][0] != '-') {
        str_copy(W.fb_ip, sizeof W.fb_ip, argv[1]);
        if (parse_port(argv[2], &W.fb_port) != 0)
            usage(argv[0]);
        W.have_fb = 1;
        i = 3;
    }
    int have_cores = 0, have_ram = 0;
    for (; i < argc; i++) {
        if (i + 1 >= argc)
            usage(argv[0]);
        const char *f = argv[i], *v = argv[++i];
        uint32_t n;
        if (!strcmp(f, "-cores") && parse_u32(v, &n) == 0 && n > 0) {
            W.cores = n; have_cores = 1;
        } else if (!strcmp(f, "-ram") && parse_u32(v, &n) == 0 && n > 0) {
            W.ram_mb = n; have_ram = 1;
        } else if (!strcmp(f, "-gpu") && parse_u32(v, &n) == 0) {
            W.gpu = n;
        } else if (!strcmp(f, "-discovery-port") && parse_port(v, &W.disc_port) == 0) {
            /* ok */
        } else {
            usage(argv[0]);
        }
    }
    if (!have_cores || !have_ram)
        usage(argv[0]);
}

/* Section 2B: never advertise more than the machine has. GPU isn't clamped. */
static void clamp_capacity(void)
{
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
    if (ncpu > 0 && W.cores > (uint32_t)ncpu) {
        log_line("WARNING: -cores %u exceeds the %ld online cores; clamping to %ld", W.cores, ncpu, ncpu);
        W.cores = (uint32_t)ncpu;
    }
    if (pages > 0 && psz > 0) {
        uint64_t mb = (uint64_t)pages * (uint64_t)psz / (1024 * 1024);
        if (W.ram_mb > mb) {
            log_line("WARNING: -ram %u MB exceeds physical RAM (%llu MB); clamping",
                     W.ram_mb, (unsigned long long)mb);
            W.ram_mb = (uint32_t)mb;
        }
    }
}

static int find_scheduler(char *ip, size_t ipsz, uint16_t *port)
{
    log_line("Looking for scheduler via UDP discovery (port %u)...", W.disc_port);
    if (discovery_find(W.disc_port, ip, ipsz, port) == 0) {
        log_line("Scheduler found at %s:%u.", ip, *port);
        return 0;
    }
    if (W.have_fb) {
        log_line("No discovery reply, using fallback %s:%u.", W.fb_ip, W.fb_port);
        str_copy(ip, ipsz, W.fb_ip);
        *port = W.fb_port;
        return 0;
    }
    log_line("ERROR: no discovery reply and no fallback address given.");
    return -1;
}

int main(int argc, char **argv)
{
    memset(&W, 0, sizeof W);
    W.id = -1;
    W.disc_port = DEFAULT_DISCOVERY_PORT;
    W.stdin_open = 1;
    log_init("WORKER");
    parse_args(argc, argv);
    clamp_capacity();

    W.is_root = (geteuid() == 0);
    if (!W.is_root)
        log_line("WARNING: not running as root. Jobs will run WITHOUT privilege dropping "
                 "(chown and setuid are skipped). Use sudo for real runs.");

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;          /* no SA_RESTART: poll() returns EINTR */
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (cache_init() < 0)
        log_line("WARNING: cannot create cache dir %s: %s", cache_dir(), strerror(errno));

    for (;;) {
        char ip[64];
        uint16_t port;
        if (find_scheduler(ip, sizeof ip, &port) < 0)
            return 1;

        log_line("Connecting to scheduler at %s:%u...", ip, port);
        int fd = tcp_connect(ip, port);
        if (fd < 0) {
            log_line("Connect failed: %s", strerror(errno));
            if (W.draining)
                return 0;
            sleep(2);
            continue;
        }
        set_nonblocking(fd);
        W.conn = conn_new(fd);

        int rc = SESSION_LOST;
        if (worker_register() == 0)
            rc = worker_session();

        conn_free(W.conn);
        W.conn = NULL;
        W.id = -1;
        log_set_id(-1);
        if (rc == SESSION_DRAINED)
            return 0;

        log_line("Lost connection to scheduler. Killing running jobs; will register again.");
        runner_kill_all();
        if (W.draining)
            return 0;
        sleep(1);
    }
}
