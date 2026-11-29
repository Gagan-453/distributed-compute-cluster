/*
 * cache.c — executable cache (Section 13).
 * Folder: $OSN_CACHE_DIR or ./cache. Limit: $OSN_CACHE_SIZE_MB or 512 MB.
 * Suggested file name: <basename>.<sha1>  (e.g. hello.8628ab...)
 */
#include "worker.h"
#include "util.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>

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
    if (!out || max <= 0)
        return 0;
    DIR *dir = opendir(cache_dir());
    if (!dir)
        return 0;

    int count = 0;
    struct dirent *dp;
    while ((dp = readdir(dir)) != NULL && count < max) {
        if (dp->d_name[0] == '.')
            continue;
        size_t len = strlen(dp->d_name);
        /* Ignore .part files */
        if (len > 5 && strcmp(dp->d_name + len - 5, ".part") == 0)
            continue;
        /* Look for .<40-hex-sha1> at the end */
        if (len >= SHA1_HEX_LEN + 1 && dp->d_name[len - SHA1_HEX_LEN - 1] == '.') {
            const char *hex = dp->d_name + len - SHA1_HEX_LEN;
            int is_hex = 1;
            for (int i = 0; i < SHA1_HEX_LEN; i++) {
                char c = hex[i];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
                    is_hex = 0;
                    break;
                }
            }
            if (is_hex) {
                str_copy(out[count], SHA1_HEX_LEN + 1, hex);
                count++;
            }
        }
    }
    closedir(dir);
    return count;
}

int cache_lookup(const char *sha1, char *path_out, size_t n)
{
    if (!sha1 || !*sha1)
        return -1;
    DIR *dir = opendir(cache_dir());
    if (!dir)
        return -1;

    struct dirent *dp;
    int found = 0;
    while ((dp = readdir(dir)) != NULL) {
        if (dp->d_name[0] == '.')
            continue;
        size_t len = strlen(dp->d_name);
        if (len > 5 && strcmp(dp->d_name + len - 5, ".part") == 0)
            continue;
        if (len >= SHA1_HEX_LEN + 1 && dp->d_name[len - SHA1_HEX_LEN - 1] == '.') {
            if (strcasecmp(dp->d_name + len - SHA1_HEX_LEN, sha1) == 0) {
                if (path_out && n > 0)
                    snprintf(path_out, n, "%s/%s", cache_dir(), dp->d_name);
                found = 1;
                break;
            }
        }
    }
    closedir(dir);
    return found ? 0 : -1;
}

/* LRU: a file's mtime is its "last used" time. */
//Storing sets it; starting a job from it refreshes it. 
void cache_touch(const char *path) {
    if (utimes(path, NULL) < 0)  //set atime and mtime to now (NULL)
        log_line("WARNING: cannot update last-used time of %s", path);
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
