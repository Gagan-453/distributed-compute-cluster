/* Prints one line every 500 ms, N lines (default 40). Use with logs -f. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int n = argc > 1 ? atoi(argv[1]) : 40;
    for (int i = 1; i <= n; i++) {
        printf("line %d of %d\n", i, n);
        fflush(stdout);   /* without this, output sits in stdio's buffer */
        usleep(500 * 1000);
    }
    fprintf(stderr, "done (this line went to stderr)\n");
    return 0;
}
