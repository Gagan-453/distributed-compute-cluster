/* Allocates and touches 4 MB every 250 ms. Watch the RAM figure in
 * status climb (5D) until the -ram limit kills it (5A). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    size_t total = 0;
    for (;;) {
        char *p = malloc(4u << 20);
        if (!p) {
            fprintf(stderr, "malloc failed after %zu MB\n", total >> 20);
            return 3;
        }
        memset(p, 1, 4u << 20);   /* touch it so it becomes resident */
        total += 4u << 20;
        printf("allocated %zu MB\n", total >> 20);
        fflush(stdout);
        usleep(250 * 1000);
    }
}
