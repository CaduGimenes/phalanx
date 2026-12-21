/* SHA-1, HMAC-SHA1 and SHA-256 (FIPS 180-4, RFC 2104): portable replacements for CommonCrypto. */
#include "sha.h"
#include <string.h>

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

/* ---- SHA-1 ---- */
static void sha1_block(StwSha1 *c, const uint8_t *b) {
    uint32_t w[80], a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4];
    for (int i = 0; i < 16; i++) w[i] = be32(b + 4 * i);
    for (int i = 16; i < 80; i++) w[i] = ROL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (bb & cc) | (~bb & d); k = 0x5A827999u; }
        else if (i < 40) { f = bb ^ cc ^ d; k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (bb & cc) | (bb & d) | (cc & d); k = 0x8F1BBCDCu; }
        else { f = bb ^ cc ^ d; k = 0xCA62C1D6u; }
        uint32_t t = ROL(a, 5) + f + e + k + w[i];
        e = d; d = cc; cc = ROL(bb, 30); bb = a; a = t;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d; c->h[4] += e;
}
void stw_sha1_init(StwSha1 *c) {
    static const uint32_t iv[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
    memcpy(c->h, iv, sizeof iv);
    c->len = 0;
}
void stw_sha1_update(StwSha1 *c, const void *data, size_t n) {
    const uint8_t *p = data;
    size_t fill = (size_t)(c->len & 63);
    c->len += n;
    if (fill) {
        size_t k = 64 - fill < n ? 64 - fill : n;
        memcpy(c->buf + fill, p, k); p += k; n -= k;
        if (fill + k < 64) return;
        sha1_block(c, c->buf);
    }
    for (; n >= 64; p += 64, n -= 64) sha1_block(c, p);
    memcpy(c->buf, p, n);
}
void stw_sha1_final(StwSha1 *c, uint8_t out[20]) {
    uint64_t bits = c->len * 8;
    uint8_t pad[72] = { 0x80 };
    size_t fill = (size_t)(c->len & 63), np = fill < 56 ? 56 - fill : 120 - fill;
    stw_sha1_update(c, pad, np);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
    stw_sha1_update(c, lb, 8);
    for (int i = 0; i < 5; i++) put_be32(out + 4 * i, c->h[i]);
}

/* ---- HMAC-SHA1 ---- */
void stw_hmac_sha1_init(StwHmacSha1 *h, const void *key, size_t keylen) {
    uint8_t k[64] = {0}, ip[64];
    if (keylen > 64) { StwSha1 t; stw_sha1_init(&t); stw_sha1_update(&t, key, keylen); stw_sha1_final(&t, k); }
    else memcpy(k, key, keylen);
    for (int i = 0; i < 64; i++) { ip[i] = k[i] ^ 0x36; h->opad[i] = k[i] ^ 0x5C; }
    stw_sha1_init(&h->inner);
    stw_sha1_update(&h->inner, ip, 64);
}
void stw_hmac_sha1_update(StwHmacSha1 *h, const void *data, size_t n) { stw_sha1_update(&h->inner, data, n); }
void stw_hmac_sha1_final(StwHmacSha1 *h, uint8_t out[20]) {
    uint8_t ih[20];
    stw_sha1_final(&h->inner, ih);
    StwSha1 o;
    stw_sha1_init(&o);
    stw_sha1_update(&o, h->opad, 64);
    stw_sha1_update(&o, ih, 20);
    stw_sha1_final(&o, out);
}

/* ---- SHA-256 (one shot) ---- */
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
static void sha256_block(uint32_t h[8], const uint8_t *b) {
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++) w[i] = be32(b + 4 * i);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    memcpy(s, h, sizeof s);
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(s[4], 6) ^ ROR(s[4], 11) ^ ROR(s[4], 25), ch = (s[4] & s[5]) ^ (~s[4] & s[6]);
        uint32_t t1 = s[7] + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR(s[0], 2) ^ ROR(s[0], 13) ^ ROR(s[0], 22), mj = (s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]);
        uint32_t t2 = S0 + mj;
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1; s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) h[i] += s[i];
}
void stw_sha256(const void *data, size_t n, uint8_t out[32]) {
    uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    const uint8_t *p = data;
    size_t left = n;
    for (; left >= 64; p += 64, left -= 64) sha256_block(h, p);
    uint8_t last[128] = {0};
    memcpy(last, p, left);
    last[left] = 0x80;
    size_t tot = left < 56 ? 64 : 128;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) last[tot - 1 - i] = (uint8_t)(bits >> (8 * i));
    sha256_block(h, last);
    if (tot == 128) sha256_block(h, last + 64);
    for (int i = 0; i < 8; i++) put_be32(out + 4 * i, h[i]);
}
