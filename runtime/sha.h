/* SHA-1, HMAC-SHA1 and SHA-256 without platform libraries (the Xbox XcSHA / XcHMAC kernel calls, the build-id check). */
#ifndef STW_SHA_H
#define STW_SHA_H
#include <stddef.h>
#include <stdint.h>

typedef struct { uint32_t h[5]; uint64_t len; uint8_t buf[64]; } StwSha1;     /* 92 bytes: fits the XDK's 116-byte SHA context in guest memory */
typedef struct { StwSha1 inner; uint8_t opad[64]; } StwHmacSha1;

void stw_sha1_init(StwSha1 *c);
void stw_sha1_update(StwSha1 *c, const void *data, size_t n);
void stw_sha1_final(StwSha1 *c, uint8_t out[20]);
void stw_hmac_sha1_init(StwHmacSha1 *h, const void *key, size_t keylen);
void stw_hmac_sha1_update(StwHmacSha1 *h, const void *data, size_t n);
void stw_hmac_sha1_final(StwHmacSha1 *h, uint8_t out[20]);
void stw_sha256(const void *data, size_t n, uint8_t out[32]);
#endif
