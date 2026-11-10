/* Built three times (pad_a, pad_b, pad_c) with a different VARIANT so each
 * has a different hash. The initialised 700 KB array lands in .data, so
 * each binary is ~0.7 MB: use with OSN_CACHE_SIZE_MB=2 (Section 13). */
#include <stdio.h>

#ifndef VARIANT
#define VARIANT 'x'
#endif

static volatile char pad[700 * 1024] = {VARIANT};

int main(void)
{
    printf("pad program variant %c (%zu bytes of padding)\n", pad[0], sizeof pad);
    return 0;
}
