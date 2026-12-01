#ifndef RVOS_AES_H
#define RVOS_AES_H

#include "types.h"

/* AES-128 with GCM.  Only the encrypt direction is needed: GCM is CTR based,
   and TLS never asks this code to decrypt a block on its own. */
typedef struct {
    u32 rk[44];
} Aes128;

void aes128_init(Aes128 *ctx, const u8 key[16]);
void aes128_encrypt_block(const Aes128 *ctx, const u8 in[16], u8 out[16]);

/* One-shot AEAD.  Nonce is 12 bytes (the TLS 1.2 layout: 4-byte fixed IV
   plus an 8-byte explicit nonce).  Output is the same length as the input. */
void aes128_gcm_encrypt(const u8 key[16], const u8 nonce[12],
                        const u8 *aad, u32 aad_len,
                        const u8 *in, u32 len, u8 *out, u8 tag[16]);

/* Returns 0 when the tag verifies, -1 otherwise.  On failure the plaintext
   buffer is left untouched (the caller discards the record anyway). */
int aes128_gcm_decrypt(const u8 key[16], const u8 nonce[12],
                       const u8 *aad, u32 aad_len,
                       const u8 *in, u32 len, u8 *out, const u8 tag[16]);

#endif
