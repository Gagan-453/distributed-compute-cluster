/* Dies with SIGFPE (5E).
 * Note: on ARM (Apple Silicon) integer division by zero does NOT trap, it
 * just returns 0 — so we fall back to raising the signal explicitly. */
#include <signal.h>
#include <stdio.h>

int main(void)
{
    printf("about to divide by zero\n");
    fflush(stdout);
    volatile int zero = 0;
    volatile int x = 10 / zero;
    (void)x;
    raise(SIGFPE);
    return 0;
}
