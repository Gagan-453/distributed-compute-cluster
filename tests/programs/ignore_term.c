/* Ignores SIGTERM: tests that migrate falls back to SIGKILL after 2 s */
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    signal(SIGTERM, SIG_IGN);
    for (int i = 0; i < 60; i++) {
        printf("still here (%d s), ignoring SIGTERM\n", i);
        fflush(stdout);
        sleep(1);
    }
    return 0;
}