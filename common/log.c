/* log.c — see log.h. Thread-safe, in case you add threads later. */
#include "log.h"
#include "util.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>

static char            g_component[32] = "?";
static int             g_id = -1;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

void log_init(const char *component)
{
    str_copy(g_component, sizeof g_component, component);
    setvbuf(stdout, NULL, _IOLBF, 0);
}

void log_set_id(int id) { g_id = id; }

void log_line(const char *fmt, ...)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char ts[16];
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);

    pthread_mutex_lock(&g_mu);
    if (g_id >= 0)
        printf("[%s] [%s %d] ", ts, g_component, g_id);
    else
        printf("[%s] [%s] ", ts, g_component);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
    pthread_mutex_unlock(&g_mu);
}
