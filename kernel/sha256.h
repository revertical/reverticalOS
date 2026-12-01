#ifndef RVOS_SHA256_H
#define RVOS_SHA256_H

#include "types.h"

typedef struct {
    u32 h[8];
    u64 bytes;
    u8 block[64];
    u32 used;
} Sha256;

void sha256_init(Sha256 *ctx);
void sha256_update(Sha256 *ctx, const void *data, u32 len);
void sha256_final(Sha256 *ctx, u8 out[32]);
void sha256(const void *data, u32 len, u8 out[32]);

/* HMAC-SHA-256 (RFC 2104). */
typedef struct {
    Sha256 inner;
    Sha256 outer;
} HmacSha256;

void hmac_sha256_init(HmacSha256 *h, const u8 *key, u32 keylen);
void hmac_sha256_update(HmacSha256 *h, const void *data, u32 len);
void hmac_sha256_final(HmacSha256 *h, u8 out[32]);
void hmac_sha256(const u8 *key, u32 keylen, const void *data, u32 len,
                 u8 out[32]);

/* HKDF-SHA-256 (RFC 5869), used for the TLS 1.2 PRF and 1.3 key schedule. */
void hkdf_sha256(const u8 *salt, u32 salt_len, const u8 *ikm, u32 ikm_len,
                 const u8 *info, u32 info_len, u8 *out, u32 out_len);

/* TLS 1.2 P_SHA256 PRF: out = P_hash(secret, label || seed). */
void tls_prf_sha256(const u8 *secret, u32 secret_len, const char *label,
                    const u8 *seed, u32 seed_len, u8 *out, u32 out_len);

#endif
