/* Tries to write outside its job directory, KG-style. Under sudo (job
 * runs as nobody) this must fail with "Permission denied" (5A). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : "/root/osn_was_here.txt";
    FILE *f = fopen(path, "w");
    if (!f) {
        printf("could not write %s: %s (good!)\n", path, strerror(errno));
        return 0;
    }
    fprintf(f, "oops\n");
    fclose(f);
    printf("WROTE %s — isolation is broken!\n", path);
    return 1;
}
