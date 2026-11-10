/*
 * cache.c — executable cache (Section 13).
 * Folder: $OSN_CACHE_DIR or ./cache. Limit: $OSN_CACHE_SIZE_MB or 512 MB.
 * Suggested file name: <basename>.<sha1>  (e.g. hello.8628ab...)
 */
#include "worker.h"
#include "util.h"

#include <stdlib.h>

const char *cache_dir(void)
{
    const char *d = getenv("OSN_CACHE_DIR");
    return (d && *d) ? d : "cache";
}

uint64_t cache_limit_bytes(void)
{
    const char *s = getenv("OSN_CACHE_SIZE_MB");
    uint32_t mb;
    if (!s || parse_u32(s, &mb) != 0 || mb == 0)
        mb = DEFAULT_CACHE_MB;
    return (uint64_t)mb * 1024 * 1024;
}

int cache_init(void)
{
    return mkdir_p(cache_dir(), 0755);
}

int cache_list(char (*out)[SHA1_HEX_LEN + 1], int max)
{
    (void)out; (void)max;
    /* TODO(S13): opendir(cache_dir()), take the sha1 out of each file name
     *   (ignore *.part leftovers), fill out[], return the count. Called at
     *   registration so a restarted worker reports what it still has. */
    return 0;
}

int cache_lookup(const char *sha1, char *path_out, size_t n)
{
    (void)sha1; (void)path_out; (void)n;
    /* TODO(S13): find the cached file for sha1; 0 + path if present, -1 if
     *   not (-> MSG_W_CACHE_MISS). Mark it "used now" for LRU. */
    return -1;
}

/*
 * TODO(S13, size limit): after storing a new file, while the folder is over
 * cache_limit_bytes(): evict the least recently used file, except
 *   - the file just stored, and
 *   - any file a running job is using.
 * Track "last used" yourself (in memory + maybe touch/utimes() so it
 * survives restarts). Then send MSG_W_CACHE_INV with what's left.
 * Test: OSN_CACHE_SIZE_MB=2 with pad_a/pad_b/pad_c; submit A, B, A, C ->
 * B is evicted.
 */
