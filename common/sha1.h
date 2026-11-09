/*
 * sha1.h — small self-contained SHA-1 (no OpenSSL dependency, works on
 * Linux and macOS). Used to identify programs by content (Section 13).
 */
#ifndef OSN_SHA1_H
#define OSN_SHA1_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[5];
    uint64_t total;
    uint8_t  buf[64];
    size_t   blen;
} sha1_ctx_t;

void sha1_init(sha1_ctx_t *c);
void sha1_update(sha1_ctx_t *c, const void *data, size_t n);
void sha1_final(sha1_ctx_t *c, uint8_t out[20]);
void sha1_hex(const uint8_t digest[20], char out[41]);

/* Hash a regular file. Returns 0 and fills hex (41 bytes) on success,
 * -1 if the path can't be opened or isn't a regular file. */
int  sha1_file_hex(const char *path, char hex[41], uint64_t *size_out);

#endif /* OSN_SHA1_H */
