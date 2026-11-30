/*
 * cache.c — executable cache (Section 13).
 * Folder: $OSN_CACHE_DIR or ./cache. Limit: $OSN_CACHE_SIZE_MB or 512 MB.
 * Suggested file name: <basename>.<sha1>  (e.g. hello.8628ab...)
 */
#include "worker.h"
#include "util.h"
#include "log.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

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


/* A file's mtime in nanoseconds */
#ifdef __APPLE__
#define ST_MTIME_NS(st) ((int64_t)(st).st_mtimespec.tv_sec * 1000000000LL + (st).st_mtimespec.tv_nsec)
#else
#define ST_MTIME_NS(st) ((int64_t)(st).st_mtim.tv_sec * 1000000000LL + (st).st_mtim.tv_nsec)
#endif

#define MAX_CACHE_FILES 1024

/* Is any job on this worker using the program with this hash? */
static int sha_in_use(const char *sha1)
{
    for (int i = 0; i < MAX_LOCAL_JOBS; i++)
        if (W.jobs[i].used && strcasecmp(W.jobs[i].sha1, sha1) == 0)
            return 1;
    return 0;
}

/* While the cache folder is over cache_limit_bytes(), delete the least recently used program. Never delete keep_sha1 (the file just stored)
 or a program a job is using.
 */
int cache_evict(const char *keep_sha1) {
    // reutrns how many files have been deleted
    static struct {
        char     name[256];
        char     sha1[SHA1_HEX_LEN + 1];
        uint64_t size;
        int64_t  used_ns;
        int      gone;
    } f[MAX_CACHE_FILES];
    int nf = 0;
    uint64_t total = 0, limit = cache_limit_bytes();

    //list the cached programs with size and last-used time 
    DIR *dir = opendir(cache_dir());
    if (!dir)
        return 0;
    struct dirent *dp;
    while ((dp = readdir(dir)) != NULL && nf < MAX_CACHE_FILES) {
        size_t len = strlen(dp->d_name);
        if (dp->d_name[0] == '.' || len < SHA1_HEX_LEN + 2 ||
            dp->d_name[len - SHA1_HEX_LEN - 1] != '.')
            continue;
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", cache_dir(), dp->d_name);
        struct stat st;
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        str_copy(f[nf].name, sizeof f[nf].name, dp->d_name);
        str_copy(f[nf].sha1, sizeof f[nf].sha1, dp->d_name + len - SHA1_HEX_LEN);
        f[nf].size = (uint64_t)st.st_size;
        f[nf].used_ns = ST_MTIME_NS(st);
        f[nf].gone = 0;
        total += f[nf].size;
        nf++;
    }
    closedir(dir);

    // evict oldest-used first until it fits 
    int evicted = 0;
    while (total > limit) {
        int victim = -1;
        for (int i = 0; i < nf; i++) {
            if (f[i].gone)
                continue;
            if (keep_sha1 && strcasecmp(f[i].sha1, keep_sha1) == 0)
                continue;// just stored 
            if (sha_in_use(f[i].sha1))
                continue; //a job is using it
            if (victim < 0 || f[i].used_ns < f[victim].used_ns)
                victim = i;
        }
        if (victim < 0) {
            log_line("WARNING: cache is over its limit but every file is protected");
            break;
        }
        char path[PATH_MAX_LEN];
        snprintf(path, sizeof path, "%s/%s", cache_dir(), f[victim].name);
        f[victim].gone = 1;
        if (unlink(path) < 0) {
            log_line("WARNING: cannot evict %s", path);
            continue; //try the next oldest
        }
        total -= f[victim].size;
        evicted++;
        log_line("Cache: evicted %s (%llu B, least recently used)",
                 f[victim].name, (unsigned long long)f[victim].size);
    }
    return evicted;
}