/*
 * A cooperative long job for Section 14. Counts 0..N-1 (default 30), one
 * step per second, saving progress to $OSN_CHECKPOINT_DIR/state with the
 * write-temp-then-rename() pattern. On start it resumes from that file.
 * On SIGTERM (migrate) it saves one last checkpoint and exits.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t g_term = 0;
static char g_state[1024], g_tmp[1024];

static void on_term(int s)
{
    (void)s;
    g_term = 1;
}

static void save(int next)
{
    if (!g_state[0])
        return;
    FILE *f = fopen(g_tmp, "w");
    if (!f)
        return;
    fprintf(f, "%d\n", next);
    fclose(f);
    rename(g_tmp, g_state);   /* atomic: readers never see half a file */
}

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 30;
    int i = 0;
    const char *dir = getenv("OSN_CHECKPOINT_DIR");
    signal(SIGTERM, on_term);

    if (dir) {
        snprintf(g_state, sizeof g_state, "%s/state", dir);
        snprintf(g_tmp, sizeof g_tmp, "%s/state.tmp", dir);
        FILE *f = fopen(g_state, "r");
        if (f) {
            if (fscanf(f, "%d", &i) != 1)
                i = 0;
            fclose(f);
            printf("resuming from step %d\n", i);
        } else {
            printf("no checkpoint, starting from 0\n");
        }
    } else {
        printf("OSN_CHECKPOINT_DIR not set, cannot checkpoint\n");
    }
    fflush(stdout);

    for (; i < n; i++) {
        if (g_term) {
            save(i);
            printf("SIGTERM: saved checkpoint at step %d, exiting\n", i);
            return 0;
        }
        printf("step %d/%d\n", i, n);
        fflush(stdout);
        sleep(1);
        save(i + 1);
    }
    printf("finished all %d steps\n", n);
    return 0;
}
