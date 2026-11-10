/* Prints a greeting and exits 0. The simplest possible job. */
#include <stdio.h>
#include <unistd.h>

int main(void)
{
    printf("Hello from job! pid=%d uid=%d\n", (int)getpid(), (int)getuid());
    return 0;
}
