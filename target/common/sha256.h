/*
 * Minimal SHA-256 (FIPS 180-4), self-contained: used to verify model files
 * against the digest pinned in the manifest before a model may be loaded.
 */
#ifndef SENTINEL_SHA256_H
#define SENTINEL_SHA256_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t h[8];
    uint64_t len;          /* bytes processed */
    uint8_t  buf[64];
    size_t   nbuf;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, size_t n);
void sha256_final(sha256_ctx *c, uint8_t out[32]);

/* Hash a file; writes 64 lowercase hex chars + NUL. Returns 0 or -1 (errno). */
int sha256_file_hex(const char *path, char hex[65]);

#endif /* SENTINEL_SHA256_H */
