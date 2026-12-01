#include "sha256.h"
#include "string.h"

static const u32 K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static u32 ror(u32 x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(Sha256 *ctx, const u8 *p)
{
    u32 w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((u32)p[i * 4] << 24) | ((u32)p[i * 4 + 1] << 16) |
               ((u32)p[i * 4 + 2] << 8) | (u32)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        u32 s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        u32 s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    u32 a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3];
    u32 e = ctx->h[4], f = ctx->h[5], g = ctx->h[6], hh = ctx->h[7];

    for (int i = 0; i < 64; i++) {
        u32 S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        u32 ch = (e & f) ^ (~e & g);
        u32 t1 = hh + S1 + ch + K[i] + w[i];
        u32 S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        u32 maj = (a & b) ^ (a & c) ^ (b & c);
        u32 t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->h[0] += a; ctx->h[1] += b; ctx->h[2] += c; ctx->h[3] += d;
    ctx->h[4] += e; ctx->h[5] += f; ctx->h[6] += g; ctx->h[7] += hh;
}

void sha256_init(Sha256 *ctx)
{
    ctx->h[0] = 0x6a09e667u; ctx->h[1] = 0xbb67ae85u;
    ctx->h[2] = 0x3c6ef372u; ctx->h[3] = 0xa54ff53au;
    ctx->h[4] = 0x510e527fu; ctx->h[5] = 0x9b05688cu;
    ctx->h[6] = 0x1f83d9abu; ctx->h[7] = 0x5be0cd19u;
    ctx->bytes = 0;
    ctx->used = 0;
}

void sha256_update(Sha256 *ctx, const void *data, u32 len)
{
    const u8 *p = (const u8 *)data;
    ctx->bytes += len;
    while (len) {
        u32 take = 64 - ctx->used;
        if (take > len)
            take = len;
        memcpy(ctx->block + ctx->used, p, take);
        ctx->used += take;
        p += take;
        len -= take;
        if (ctx->used == 64) {
            sha256_block(ctx, ctx->block);
            ctx->used = 0;
        }
    }
}

void sha256_final(Sha256 *ctx, u8 out[32])
{
    u64 bits = ctx->bytes * 8ull;
    u8 pad[72];
    u32 padlen = (ctx->used < 56) ? (56 - ctx->used) : (120 - ctx->used);

    pad[0] = 0x80;
    memset(pad + 1, 0, padlen - 1);
    for (int i = 0; i < 8; i++)
        pad[padlen + i] = (u8)(bits >> (56 - i * 8));
    sha256_update(ctx, pad, padlen + 8);

    for (int i = 0; i < 8; i++) {
        out[i * 4]     = (u8)(ctx->h[i] >> 24);
        out[i * 4 + 1] = (u8)(ctx->h[i] >> 16);
        out[i * 4 + 2] = (u8)(ctx->h[i] >> 8);
        out[i * 4 + 3] = (u8)(ctx->h[i]);
    }
}

void sha256(const void *data, u32 len, u8 out[32])
{
    Sha256 ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

void hmac_sha256_init(HmacSha256 *h, const u8 *key, u32 keylen)
{
    u8 k[64];
    u8 pad[64];

    memset(k, 0, sizeof(k));
    if (keylen > 64) {
        sha256(key, keylen, k);
    } else {
        memcpy(k, key, keylen);
    }

    for (int i = 0; i < 64; i++) pad[i] = (u8)(k[i] ^ 0x36);
    sha256_init(&h->inner);
    sha256_update(&h->inner, pad, 64);

    for (int i = 0; i < 64; i++) pad[i] = (u8)(k[i] ^ 0x5c);
    sha256_init(&h->outer);
    sha256_update(&h->outer, pad, 64);
}

void hmac_sha256_update(HmacSha256 *h, const void *data, u32 len)
{
    sha256_update(&h->inner, data, len);
}

void hmac_sha256_final(HmacSha256 *h, u8 out[32])
{
    u8 inner[32];
    sha256_final(&h->inner, inner);
    sha256_update(&h->outer, inner, 32);
    sha256_final(&h->outer, out);
}

void hmac_sha256(const u8 *key, u32 keylen, const void *data, u32 len,
                 u8 out[32])
{
    HmacSha256 h;
    hmac_sha256_init(&h, key, keylen);
    hmac_sha256_update(&h, data, len);
    hmac_sha256_final(&h, out);
}

void hkdf_sha256(const u8 *salt, u32 salt_len, const u8 *ikm, u32 ikm_len,
                 const u8 *info, u32 info_len, u8 *out, u32 out_len)
{
    u8 prk[32];
    u8 t[32];
    u32 done = 0;
    u8 counter = 1;
    HmacSha256 h;

    hmac_sha256(salt, salt_len, ikm, ikm_len, prk);

    while (done < out_len) {
        hmac_sha256_init(&h, prk, 32);
        if (counter > 1)
            hmac_sha256_update(&h, t, 32);
        if (info_len)
            hmac_sha256_update(&h, info, info_len);
        hmac_sha256_update(&h, &counter, 1);
        hmac_sha256_final(&h, t);

        u32 take = out_len - done;
        if (take > 32)
            take = 32;
        memcpy(out + done, t, take);
        done += take;
        counter++;
    }
}

void tls_prf_sha256(const u8 *secret, u32 secret_len, const char *label,
                    const u8 *seed, u32 seed_len, u8 *out, u32 out_len)
{
    u8 seedbuf[160];
    u32 slen = 0;
    while (label[slen] && slen < 96)
        slen++;
    if (slen + seed_len > sizeof(seedbuf))
        seed_len = (u32)sizeof(seedbuf) - slen;
    memcpy(seedbuf, label, slen);
    if (seed_len)
        memcpy(seedbuf + slen, seed, seed_len);
    u32 total = slen + seed_len;

    u8 a[32];
    u8 chunk[32];
    u32 done = 0;

    /* A(1) = HMAC(secret, label||seed) */
    hmac_sha256(secret, secret_len, seedbuf, total, a);

    while (done < out_len) {
        HmacSha256 h;
        hmac_sha256_init(&h, secret, secret_len);
        hmac_sha256_update(&h, a, 32);
        hmac_sha256_update(&h, seedbuf, total);
        hmac_sha256_final(&h, chunk);

        u32 take = out_len - done;
        if (take > 32)
            take = 32;
        memcpy(out + done, chunk, take);
        done += take;

        hmac_sha256(secret, secret_len, a, 32, a);
    }
}
