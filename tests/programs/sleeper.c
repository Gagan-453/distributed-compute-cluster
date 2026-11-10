/* Sleeps N seconds (default 30) while using no CPU: RLIMIT_CPU never
 * fires, so only the worker's wall-clock deadline can stop it. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 30;
    printf("sleeping %d s\n", n);
    fflush(stdout);
    sleep((unsigned)n);
    printf("woke up\n");
    return 0;
}
