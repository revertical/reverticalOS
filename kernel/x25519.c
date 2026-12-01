/* X25519 (RFC 7748) over GF(2^255-19).
 *
 * Field elements are five 51-bit limbs.  Multiplication uses 128-bit
 * accumulators, which the kernel can do entirely in general purpose
 * registers - no SSE needed.
 */
#include "x25519.h"
#include "string.h"

#define M51 ((1ull << 51) - 1)

typedef u64 fe[5];

static void fe_copy(fe out, const fe in)
{
    for (int i = 0; i < 5; i++)
        out[i] = in[i];
}

static void fe_zero(fe f)
{
    for (int i = 0; i < 5; i++)
        f[i] = 0;
}

static void fe_one(fe f)
{
    f[0] = 1;
    for (int i = 1; i < 5; i++)
        f[i] = 0;
}

/* Carry so every limb is below 2^51 plus a small margin. */
static void fe_carry(fe f)
{
    for (int i = 0; i < 4; i++) {
        f[i + 1] += f[i] >> 51;
        f[i] &= M51;
    }
    f[0] += (f[4] >> 51) * 19ull;
    f[4] &= M51;
    f[1] += f[0] >> 51;
    f[0] &= M51;
}

/* out = a + b.  Callers keep limbs under 2^52 so the sum fits. */
static void fe_add(fe out, const fe a, const fe b)
{
    for (int i = 0; i < 5; i++)
        out[i] = a[i] + b[i];
    fe_carry(out);
}

/* out = a - b, computed as a + 2p - b to stay non-negative. */
static void fe_sub(fe out, const fe a, const fe b)
{
    static const u64 two_p[5] = {
        0xFFFFFFFFFFFDAull, 0xFFFFFFFFFFFFEull, 0xFFFFFFFFFFFFEull,
        0xFFFFFFFFFFFFEull, 0xFFFFFFFFFFFFEull
    };
    for (int i = 0; i < 5; i++)
        out[i] = a[i] + two_p[i] - b[i];
    fe_carry(out);
}

static void fe_mul(fe out, const fe a, const fe b)
{
    u64 a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3], a4 = a[4];
    u64 b0 = b[0], b1 = b[1], b2 = b[2], b3 = b[3], b4 = b[4];
    u64 b1_19 = b1 * 19ull, b2_19 = b2 * 19ull;
    u64 b3_19 = b3 * 19ull, b4_19 = b4 * 19ull;

    __int128 t0 = (__int128)a0 * b0 + (__int128)a1 * b4_19 +
                  (__int128)a2 * b3_19 + (__int128)a3 * b2_19 +
                  (__int128)a4 * b1_19;
    __int128 t1 = (__int128)a0 * b1 + (__int128)a1 * b0 +
                  (__int128)a2 * b4_19 + (__int128)a3 * b3_19 +
                  (__int128)a4 * b2_19;
    __int128 t2 = (__int128)a0 * b2 + (__int128)a1 * b1 +
                  (__int128)a2 * b0 + (__int128)a3 * b4_19 +
                  (__int128)a4 * b3_19;
    __int128 t3 = (__int128)a0 * b3 + (__int128)a1 * b2 +
                  (__int128)a2 * b1 + (__int128)a3 * b0 +
                  (__int128)a4 * b4_19;
    __int128 t4 = (__int128)a0 * b4 + (__int128)a1 * b3 +
                  (__int128)a2 * b2 + (__int128)a3 * b1 +
                  (__int128)a4 * b0;

    u64 r0 = (u64)t0 & M51; t0 >>= 51;
    u64 r1 = (u64)(t1 + t0) & M51; t1 = (t1 + t0) >> 51;
    u64 r2 = (u64)(t2 + t1) & M51; t2 = (t2 + t1) >> 51;
    u64 r3 = (u64)(t3 + t2) & M51; t3 = (t3 + t2) >> 51;
    u64 r4 = (u64)(t4 + t3) & M51; t4 = (t4 + t3) >> 51;

    r0 += (u64)t4 * 19ull;
    r1 += r0 >> 51; r0 &= M51;
    r2 += r1 >> 51; r1 &= M51;
    r3 += r2 >> 51; r2 &= M51;
    r4 += r3 >> 51; r3 &= M51;
    r0 += (r4 >> 51) * 19ull; r4 &= M51;
    r1 += r0 >> 51; r0 &= M51;

    out[0] = r0; out[1] = r1; out[2] = r2; out[3] = r3; out[4] = r4;
}

static void fe_sq(fe out, const fe a)
{
    fe_mul(out, a, a);
}

/* out = in^(2^n) */
static void fe_sqn(fe out, const fe in, int n)
{
    fe_copy(out, in);
    for (int i = 0; i < n; i++)
        fe_sq(out, out);
}

static void fe_invert(fe out, const fe z)
{
    fe t0, t1, t2, t3;

    fe_sq(t0, z);                    /* 2 */
    fe_sq(t1, t0);                   /* 4 */
    fe_sq(t1, t1);                   /* 8 */
    fe_mul(t1, z, t1);               /* 9 */
    fe_mul(t0, t0, t1);              /* 11 */
    fe_sq(t2, t0);                   /* 22 */
    fe_mul(t1, t1, t2);              /* 31 = 2^5 - 1 */

    fe_sqn(t2, t1, 5);               /* 2^10 - 2^5 */
    fe_mul(t1, t2, t1);              /* 2^10 - 1 */
    fe_sqn(t2, t1, 10);
    fe_mul(t2, t2, t1);              /* 2^20 - 1 */
    fe_sqn(t3, t2, 20);
    fe_mul(t2, t3, t2);              /* 2^40 - 1 */
    fe_sqn(t2, t2, 10);
    fe_mul(t1, t2, t1);              /* 2^50 - 1, kept for the last step */
    fe_sqn(t2, t1, 50);
    fe_mul(t2, t2, t1);              /* 2^100 - 1 */
    fe_sqn(t3, t2, 100);
    fe_mul(t2, t3, t2);              /* 2^200 - 1 */
    fe_sqn(t2, t2, 50);              /* 2^250 - 2^50 */
    fe_mul(t1, t2, t1);              /* 2^250 - 1 */
    fe_sqn(t1, t1, 5);               /* 2^255 - 32 */
    fe_mul(out, t1, t0);             /* 2^255 - 21 */
}

static void fe_frombytes(fe out, const u8 in[32])
{
    u64 w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    for (int i = 0; i < 8; i++) w0 |= (u64)in[i] << (8 * i);
    for (int i = 0; i < 8; i++) w1 |= (u64)in[8 + i] << (8 * i);
    for (int i = 0; i < 8; i++) w2 |= (u64)in[16 + i] << (8 * i);
    for (int i = 0; i < 8; i++) w3 |= (u64)in[24 + i] << (8 * i);

    /* Limb i covers the 51 bits starting at bit 51*i. */
    out[0] = w0 & M51;
    out[1] = ((w0 >> 51) | (w1 << 13)) & M51;
    out[2] = ((w1 >> 38) | (w2 << 26)) & M51;
    out[3] = ((w2 >> 25) | (w3 << 39)) & M51;
    out[4] = (w3 >> 12) & M51;
}

static void fe_tobytes(u8 out[32], const fe in)
{
    fe t;
    fe_copy(t, in);
    fe_carry(t);

    /* Final reduction: subtract p when the value is >= p. */
    u64 q = (t[0] + 19) >> 51;
    q = (t[1] + q) >> 51;
    q = (t[2] + q) >> 51;
    q = (t[3] + q) >> 51;
    q = (t[4] + q) >> 51;
    t[0] += 19 * q;
    t[1] += t[0] >> 51; t[0] &= M51;
    t[2] += t[1] >> 51; t[1] &= M51;
    t[3] += t[2] >> 51; t[2] &= M51;
    t[4] += t[3] >> 51; t[3] &= M51;
    t[4] &= M51;

    u64 s0 = t[0] | (t[1] << 51);
    u64 s1 = (t[1] >> 13) | (t[2] << 38);
    u64 s2 = (t[2] >> 26) | (t[3] << 25);
    u64 s3 = (t[3] >> 39) | (t[4] << 12);

    for (int i = 0; i < 8; i++) {
        out[i]      = (u8)(s0 >> (8 * i));
        out[8 + i]  = (u8)(s1 >> (8 * i));
        out[16 + i] = (u8)(s2 >> (8 * i));
        out[24 + i] = (u8)(s3 >> (8 * i));
    }
}

static void fe_cswap(fe a, fe b, u64 swap)
{
    u64 mask = 0 - swap;
    for (int i = 0; i < 5; i++) {
        u64 x = (a[i] ^ b[i]) & mask;
        a[i] ^= x;
        b[i] ^= x;
    }
}

void x25519(u8 out[32], const u8 scalar[32], const u8 point[32])
{
    u8 k[32];
    memcpy(k, scalar, 32);
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;

    static const fe a24 = { 121665, 0, 0, 0, 0 };
    fe x1, x2, z2, x3, z3, a, aa, b, bb, e, c, d, da, cb, t0, t1;

    fe_frombytes(x1, point);
    fe_one(x2);
    fe_zero(z2);
    fe_copy(x3, x1);
    fe_one(z3);

    u64 swap = 0;

    for (int t = 254; t >= 0; t--) {
        u64 kt = (k[t >> 3] >> (t & 7)) & 1;
        swap ^= kt;
        fe_cswap(x2, x3, swap);
        fe_cswap(z2, z3, swap);
        swap = kt;

        fe_add(a, x2, z2);          /* A */
        fe_sq(aa, a);               /* AA */
        fe_sub(b, x2, z2);          /* B */
        fe_sq(bb, b);               /* BB */
        fe_sub(e, aa, bb);          /* E */
        fe_add(c, x3, z3);          /* C */
        fe_sub(d, x3, z3);          /* D */
        fe_mul(da, d, a);           /* DA */
        fe_mul(cb, c, b);           /* CB */

        fe_add(t0, da, cb);
        fe_sq(x3, t0);              /* (DA+CB)^2 */
        fe_sub(t1, da, cb);
        fe_sq(t1, t1);
        fe_mul(z3, x1, t1);         /* x1 * (DA-CB)^2 */

        fe_mul(x2, aa, bb);         /* AA*BB */
        /* z2 = E * (AA + a24 * E), a24 = 121665 */
        fe_mul(t0, e, a24);
        fe_add(t1, aa, t0);
        fe_mul(z2, e, t1);
    }

    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);

    fe_invert(z2, z2);
    fe_mul(x2, x2, z2);
    fe_tobytes(out, x2);
}

void x25519_base(u8 out[32], const u8 scalar[32])
{
    static const u8 base[32] = { 9 };
    x25519(out, scalar, base);
}
