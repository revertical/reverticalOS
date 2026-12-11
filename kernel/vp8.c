/* VP8 key frame decoder for WebP lossy images.

   WebP still images are always VP8 key frames, so only the intra subset of
   RFC 6386 is needed: boolean entropy decoding, per-macroblock prediction
   modes, DCT/WHT coefficient reconstruction and the normal/simple loop
   filters.

   Integer arithmetic only (no FPU, no libc).  The frame planes live in
   static buffers, each with a one pixel border on the left and on top: the
   border holds the samples a decoder must pretend to see outside the frame
   (129 on the left, 127 above), which keeps every predictor branch-free.
   Filtering is deferred until the whole frame is reconstructed because
   prediction must always see unfiltered samples. */

#include "img.h"
#include "string.h"
#include "vp8tables.h"
#include "webp.h"

#define VP8_MAX_PX    (400 * 1024)
#define VP8_MAX_MB    256
#define VP8_MAX_MBS   4096
#define VP8_MAX_PARTS 8
#define VP8_Y_BUF     (5u << 20)
#define VP8_UV_BUF    (1280u << 10)

typedef struct {
    const u8 *d;
    int len, pos, count, err;
    u32 range, value;
} BDec;

typedef struct {
    u8 limit, ilevel, hev;
} FStr;

typedef struct {
    int seg_on, seg_abs, seg_map;
    int seg_q[4], seg_lf[4];
    int seg_p[3];

    int simple, level, sharp, lf_delta;
    int ref_delta[4], mode_delta[4];

    int nparts;
    BDec tp[VP8_MAX_PARTS];

    int q_index;
    int y1dc, y2dc, y2ac, uvdc, uvac;

    int skip_on, skip_prob;

    int w, h;
    u8 coef[4][8][3][11];
} Vp8;

static u8 ybuf[VP8_Y_BUF];
static u8 ubuf[VP8_UV_BUF];
static u8 vbuf[VP8_UV_BUF];
static u8 abuf[VP8_MAX_PX];

static u8 *yp, *up, *vp;
static int y_bps, uv_bps;
static int mb_cols, mb_rows;

static u8 mb_above_modes[VP8_MAX_MB * 4];
static u8 mb_fstr[VP8_MAX_MBS];
static u8 mb_inner[VP8_MAX_MBS];

static FStr fstr[8];

static int clip8(int v)
{
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

static int clip_s1(int v)
{
    return v < -128 ? -128 : v > 127 ? 127 : v;
}

static int clip_s2(int v)
{
    return v < -16 ? -16 : v > 15 ? 15 : v;
}

/* Boolean decoder --------------------------------------------------------- */

static void bd_init(BDec *b, const u8 *d, int len)
{
    b->d = d;
    b->len = len;
    b->pos = 0;
    b->count = 0;
    b->err = 0;
    b->range = 255;
    b->value = 0;
    for (int i = 0; i < 2; i++)
        b->value = (b->value << 8) | (b->pos < len ? d[b->pos++] : 0);
}

static int bd_bool(BDec *b, int prob)
{
    u32 split = 1 + (((b->range - 1) * (u32)prob) >> 8);
    u32 big = split << 8;
    int bit;

    if (b->value >= big) {
        bit = 1;
        b->range -= split;
        b->value -= big;
    } else {
        bit = 0;
        b->range = split;
    }
    while (b->range < 128) {
        b->value <<= 1;
        b->range <<= 1;
        if (++b->count == 8) {
            b->count = 0;
            if (b->pos < b->len)
                b->value |= b->d[b->pos++];
            else
                b->err = 1;
        }
    }
    return bit;
}

static u32 bd_bits(BDec *b, int n)
{
    u32 v = 0;
    while (n-- > 0)
        v = (v << 1) | (u32)bd_bool(b, 128);
    return v;
}

static int bd_signed(BDec *b, int n)
{
    int v = (int)bd_bits(b, n);
    return bd_bool(b, 128) ? -v : v;
}

/* Extra magnitude bits ------------------------------------------------ */

static const u8 cat3[] = { 173, 148, 140, 0 };
static const u8 cat4[] = { 176, 155, 140, 135, 0 };
static const u8 cat5[] = { 180, 157, 141, 134, 130, 0 };
static const u8 cat6[] = { 254, 254, 243, 230, 196, 177, 153, 140, 133, 130,
                           129, 0 };
static const u8 *const cat_tab[4] = { cat3, cat4, cat5, cat6 };

/* Beyond the seven values the token tree can code directly, magnitudes come
   from a variable length code whose bit probabilities are fixed. */
static int large_value(BDec *b, const u8 *p)
{
    int v;

    if (!bd_bool(b, p[3])) {
        if (!bd_bool(b, p[4]))
            return 2;
        return 3 + bd_bool(b, p[5]);
    }
    if (!bd_bool(b, p[6])) {
        if (!bd_bool(b, p[7]))
            return 5 + bd_bool(b, 159);
        return 7 + 2 * bd_bool(b, 165) + bd_bool(b, 145);
    } else {
        int hi = bd_bool(b, p[8]);
        int lo = bd_bool(b, p[9 + hi]);
        int cat = 2 * hi + lo;
        const u8 *t = cat_tab[cat];

        v = 0;
        while (*t)
            v += v + bd_bool(b, *t++);
        return v + 3 + (8 << cat);
    }
}

/* Coefficient token decoding ---------------------------------------------- */

/* One 4x4 block of quantised coefficients.  Returns the scan position at
   which decoding stopped, which doubles as the "block has coefficients"
   context for the neighbouring blocks. */
static int get_coeffs(Vp8 *v, BDec *b, int type, int ctx, const int *dq,
                      int n, int *out)
{
    const u8 *p = v->coef[type][vp8_band[n]][ctx];

    for (; n < 16; n++) {
        int val;

        if (!bd_bool(b, p[0]))
            return n;
        while (!bd_bool(b, p[1])) {
            if (++n == 16)
                return 16;
            p = v->coef[type][vp8_band[n]][0];
        }
        if (!bd_bool(b, p[2]))
            val = 1;
        else
            val = large_value(b, p);
        if (bd_bool(b, 128))
            val = -val;
        out[vp8_zigzag[n]] = val * dq[n > 0 ? 1 : 0];
        p = v->coef[type][vp8_band[n + 1]][(val == 1 || val == -1) ? 1 : 2];
    }
    return 16;
}

/* Quantisers -------------------------------------------------------------- */

static int qslice(int q)
{
    return q < 0 ? 0 : q > 127 ? 127 : q;
}

static void quant_set(Vp8 *v, int seg, int *y1, int *y2, int *uv)
{
    int q = v->q_index;
    int ac;

    if (v->seg_on)
        q = v->seg_abs ? v->seg_q[seg] : q + v->seg_q[seg];
    q = qslice(q);
    y1[0] = vp8_dc_quant[qslice(q + v->y1dc)];
    y1[1] = vp8_ac_quant[q];
    y2[0] = vp8_dc_quant[qslice(q + v->y2dc)] * 2;
    ac = vp8_ac_quant[qslice(q + v->y2ac)];
    ac = (ac * 101581) >> 16;
    y2[1] = ac < 8 ? 8 : ac;
    int duv = qslice(q + v->uvdc);
    uv[0] = vp8_dc_quant[duv > 117 ? 117 : duv];
    uv[1] = vp8_ac_quant[qslice(q + v->uvac)];
}

/* Transforms -------------------------------------------------------------- */

/* The 20091 and 35468 multiplies are the sqrt(2) and 0.5412 factors of the
   VP8 inverse transform.  A coefficient can be large enough that the 32-bit
   product overflows, so the arithmetic is done in 64 bits. */
static int mul1(int a)
{
    return (int)(((i64)a * 20091) >> 16) + a;
}

static int mul2(int a)
{
    return (int)(((i64)a * 35468) >> 16);
}

#define BPS y_bps

static void store_add(u8 *d, int v)
{
    *d = (u8)clip8(*d + (v >> 3));
}

/* Full 4x4 inverse DCT, adding the residual to the prediction. */
static void idct4x4(const int *in, u8 *d, int bps)
{
    int c[16], *t = c;

    for (int i = 0; i < 4; i++) {
        int a = in[0] + in[8];
        int b = in[0] - in[8];
        int ac = mul2(in[4]) - mul1(in[12]);
        int bd = mul1(in[4]) + mul2(in[12]);

        t[0] = a + bd;
        t[1] = b + ac;
        t[2] = b - ac;
        t[3] = a - bd;
        t += 4;
        in++;
    }
    t = c;
    for (int i = 0; i < 4; i++) {
        int dc = t[0] + 4;
        int a = dc + t[8];
        int b = dc - t[8];
        int ac = mul2(t[4]) - mul1(t[12]);
        int bd = mul1(t[4]) + mul2(t[12]);

        store_add(d + 0, a + bd);
        store_add(d + 1, b + ac);
        store_add(d + 2, b - ac);
        store_add(d + 3, a - bd);
        t++;
        d += bps;
    }
}

/* DC only: the whole block is a constant. */
static void idct_dc(const int *in, u8 *d, int bps)
{
    int v = in[0] + 4;

    for (int r = 0; r < 4; r++) {
        for (int i = 0; i < 4; i++)
            store_add(d + i, v);
        d += bps;
    }
}

/* Only the DC and the first AC coefficient are non-zero. */
static void idct_ac3(const int *in, u8 *d, int bps)
{
    int a = in[0] + 4;
    int c4 = mul2(in[4]), d4 = mul1(in[4]);
    int c1 = mul2(in[1]), d1 = mul1(in[1]);

    for (int r = 0; r < 4; r++) {
        int dc = r == 0 ? a + d4 : r == 1 ? a + c4 : r == 2 ? a - c4 : a - d4;

        store_add(d + 0, dc + d1);
        store_add(d + 1, dc + c1);
        store_add(d + 2, dc - c1);
        store_add(d + 3, dc - d1);
        d += bps;
    }
}

/* Walsh-Hadamard transform of the 16 luma DC coefficients. */
static void wht(const int *in, int *out)
{
    int t[16];

    for (int i = 0; i < 4; i++) {
        int a0 = in[0 + i] + in[12 + i];
        int a1 = in[4 + i] + in[8 + i];
        int a2 = in[4 + i] - in[8 + i];
        int a3 = in[0 + i] - in[12 + i];

        t[0 + i] = a0 + a1;
        t[8 + i] = a0 - a1;
        t[4 + i] = a3 + a2;
        t[12 + i] = a3 - a2;
    }
    for (int i = 0; i < 4; i++) {
        int dc = t[0 + i * 4] + 3;
        int a0 = dc + t[3 + i * 4];
        int a1 = t[1 + i * 4] + t[2 + i * 4];
        int a2 = t[1 + i * 4] - t[2 + i * 4];
        int a3 = dc - t[3 + i * 4];

        out[i * 4 + 0] = (a0 + a1) >> 3;
        out[i * 4 + 1] = (a3 + a2) >> 3;
        out[i * 4 + 2] = (a0 - a1) >> 3;
        out[i * 4 + 3] = (a3 - a2) >> 3;
    }
}

/* Intra prediction -------------------------------------------------------- */

static int avg3(int a, int b, int c)
{
    return (a + 2 * b + c + 2) >> 2;
}

static int avg2(int a, int b)
{
    return (a + b + 1) >> 1;
}

#define TOP(i)  d[(i) - BPS]
#define LEFT(i) d[-1 + (i) * BPS]
#define P(x, y) d[(y) * BPS + (x)]

/* The ten 4x4 modes, numbered as in the bitstream.  A, B, C, D are the four
   samples above the block and X the one to their left; I..L are the left
   column, top to bottom. */
static void pred4(int mode, u8 *d)
{
    int i, j;

    switch (mode) {
    case 0: {                           /* DC */
        int dc = 4;
        for (i = 0; i < 4; i++)
            dc += TOP(i) + LEFT(i);
        dc >>= 3;
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++)
                d[i + j * BPS] = (u8)dc;
        break;
    }
    case 1:                             /* TrueMotion */
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++)
                d[i + j * BPS] = (u8)clip8(LEFT(j) + TOP(i) - TOP(-1));
        break;
    case 2: {                           /* vertical */
        u8 v[4];
        for (i = 0; i < 4; i++)
            v[i] = (u8)avg3(TOP(i - 1), TOP(i), TOP(i + 1));
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++)
                d[i + j * BPS] = v[i];
        break;
    }
    case 3: {                           /* horizontal */
        u8 v[4];
        v[0] = (u8)avg3(TOP(-1), LEFT(0), LEFT(1));
        v[1] = (u8)avg3(LEFT(0), LEFT(1), LEFT(2));
        v[2] = (u8)avg3(LEFT(1), LEFT(2), LEFT(3));
        v[3] = (u8)avg3(LEFT(2), LEFT(3), LEFT(3));
        for (j = 0; j < 4; j++)
            for (i = 0; i < 4; i++)
                d[i + j * BPS] = v[j];
        break;
    }
    case 4:                             /* down-right */
        P(0, 3) = (u8)avg3(LEFT(1), LEFT(2), LEFT(3));
        P(1, 3) = P(0, 2) = (u8)avg3(LEFT(0), LEFT(1), LEFT(2));
        P(2, 3) = P(1, 2) = P(0, 1) = (u8)avg3(TOP(-1), LEFT(0), LEFT(1));
        P(3, 3) = P(2, 2) = P(1, 1) = P(0, 0) =
            (u8)avg3(TOP(0), TOP(-1), LEFT(0));
        P(3, 2) = P(2, 1) = P(1, 0) = (u8)avg3(TOP(1), TOP(0), TOP(-1));
        P(3, 1) = P(2, 0) = (u8)avg3(TOP(2), TOP(1), TOP(0));
        P(3, 0) = (u8)avg3(TOP(3), TOP(2), TOP(1));
        break;
    case 5:                             /* vertical-right */
        P(0, 0) = P(1, 2) = (u8)avg2(TOP(-1), TOP(0));
        P(1, 0) = P(2, 2) = (u8)avg2(TOP(0), TOP(1));
        P(2, 0) = P(3, 2) = (u8)avg2(TOP(1), TOP(2));
        P(3, 0) = (u8)avg2(TOP(2), TOP(3));
        P(0, 3) = (u8)avg3(LEFT(2), LEFT(1), LEFT(0));
        P(0, 2) = (u8)avg3(LEFT(1), LEFT(0), TOP(-1));
        P(0, 1) = P(1, 3) = (u8)avg3(LEFT(0), TOP(-1), TOP(0));
        P(1, 1) = P(2, 3) = (u8)avg3(TOP(-1), TOP(0), TOP(1));
        P(2, 1) = P(3, 3) = (u8)avg3(TOP(0), TOP(1), TOP(2));
        P(3, 1) = (u8)avg3(TOP(1), TOP(2), TOP(3));
        break;
    case 6:                             /* down-left */
        P(0, 0) = (u8)avg3(TOP(0), TOP(1), TOP(2));
        P(1, 0) = P(0, 1) = (u8)avg3(TOP(1), TOP(2), TOP(3));
        P(2, 0) = P(1, 1) = P(0, 2) = (u8)avg3(TOP(2), TOP(3), TOP(4));
        P(3, 0) = P(2, 1) = P(1, 2) = P(0, 3) =
            (u8)avg3(TOP(3), TOP(4), TOP(5));
        P(3, 1) = P(2, 2) = P(1, 3) = (u8)avg3(TOP(4), TOP(5), TOP(6));
        P(3, 2) = P(2, 3) = (u8)avg3(TOP(5), TOP(6), TOP(7));
        P(3, 3) = (u8)avg3(TOP(6), TOP(7), TOP(7));
        break;
    case 7:                             /* vertical-left */
        P(0, 0) = (u8)avg2(TOP(0), TOP(1));
        P(1, 0) = P(0, 2) = (u8)avg2(TOP(1), TOP(2));
        P(2, 0) = P(1, 2) = (u8)avg2(TOP(2), TOP(3));
        P(3, 0) = P(2, 2) = (u8)avg2(TOP(3), TOP(4));
        P(0, 1) = (u8)avg3(TOP(0), TOP(1), TOP(2));
        P(1, 1) = P(0, 3) = (u8)avg3(TOP(1), TOP(2), TOP(3));
        P(2, 1) = P(1, 3) = (u8)avg3(TOP(2), TOP(3), TOP(4));
        P(3, 1) = P(2, 3) = (u8)avg3(TOP(3), TOP(4), TOP(5));
        P(3, 2) = (u8)avg3(TOP(4), TOP(5), TOP(6));
        P(3, 3) = (u8)avg3(TOP(5), TOP(6), TOP(7));
        break;
    case 8:                             /* horizontal-down */
        P(0, 0) = P(2, 1) = (u8)avg2(LEFT(0), TOP(-1));
        P(0, 1) = P(2, 2) = (u8)avg2(LEFT(1), LEFT(0));
        P(0, 2) = P(2, 3) = (u8)avg2(LEFT(2), LEFT(1));
        P(0, 3) = (u8)avg2(LEFT(3), LEFT(2));
        P(3, 0) = (u8)avg3(TOP(0), TOP(1), TOP(2));
        P(2, 0) = (u8)avg3(TOP(-1), TOP(0), TOP(1));
        P(1, 0) = P(3, 1) = (u8)avg3(LEFT(0), TOP(-1), TOP(0));
        P(1, 1) = P(3, 2) = (u8)avg3(LEFT(1), LEFT(0), TOP(-1));
        P(1, 2) = P(3, 3) = (u8)avg3(LEFT(2), LEFT(1), LEFT(0));
        P(1, 3) = (u8)avg3(LEFT(3), LEFT(2), LEFT(1));
        break;
    default:                            /* horizontal-up */
        P(0, 0) = (u8)avg2(LEFT(0), LEFT(1));
        P(2, 0) = P(0, 1) = (u8)avg2(LEFT(1), LEFT(2));
        P(2, 1) = P(0, 2) = (u8)avg2(LEFT(2), LEFT(3));
        P(1, 0) = (u8)avg3(LEFT(0), LEFT(1), LEFT(2));
        P(3, 0) = P(1, 1) = (u8)avg3(LEFT(1), LEFT(2), LEFT(3));
        P(3, 1) = P(1, 2) = (u8)avg3(LEFT(2), LEFT(3), LEFT(3));
        P(3, 2) = P(2, 2) = P(0, 3) = P(1, 3) = P(2, 3) = P(3, 3) =
            (u8)LEFT(3);
        break;
    }
}


#undef TOP
#undef LEFT
#undef P

/* 16x16 luma prediction.  Modes 4..6 are the DC variants a macroblock on the
   top or left frame edge has to use. */
static void pred16(int mode, u8 *d)
{
    int i, j, dc;

    switch (mode) {
    case 0:
        dc = 16;
        for (i = 0; i < 16; i++)
            dc += d[i - BPS] + d[-1 + i * BPS];
        dc >>= 5;
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++)
                d[i + j * BPS] = (u8)dc;
        break;
    case 1:
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++)
                d[i + j * BPS] = (u8)clip8(d[-1 + j * BPS] + d[i - BPS] -
                                           d[-1 - BPS]);
        break;
    case 2:
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++)
                d[i + j * BPS] = d[i - BPS];
        break;
    case 3:
        for (j = 0; j < 16; j++)
            memset(d + j * BPS, d[-1 + j * BPS], 16);
        break;
    case 4:
        dc = 8;
        for (i = 0; i < 16; i++)
            dc += d[-1 + i * BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++)
                d[i + j * BPS] = (u8)dc;
        break;
    case 5:
        dc = 8;
        for (i = 0; i < 16; i++)
            dc += d[i - BPS];
        dc >>= 4;
        for (j = 0; j < 16; j++)
            for (i = 0; i < 16; i++)
                d[i + j * BPS] = (u8)dc;
        break;
    default:
        for (j = 0; j < 16; j++)
            memset(d + j * BPS, 128, 16);
        break;
    }
}

/* 8x8 chroma prediction. */
static void pred8(int mode, u8 *d, int bps)
{
    int i, j, dc;

    switch (mode) {
    case 0:
        dc = 8;
        for (i = 0; i < 8; i++)
            dc += d[i - bps] + d[-1 + i * bps];
        dc >>= 4;
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                d[i + j * bps] = (u8)dc;
        break;
    case 1:
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                d[i + j * bps] = (u8)clip8(d[-1 + j * bps] + d[i - bps] -
                                           d[-1 - bps]);
        break;
    case 2:
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                d[i + j * bps] = d[i - bps];
        break;
    case 3:
        for (j = 0; j < 8; j++)
            memset(d + j * bps, d[-1 + j * bps], 8);
        break;
    case 4:
        dc = 4;
        for (i = 0; i < 8; i++)
            dc += d[-1 + i * bps];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                d[i + j * bps] = (u8)dc;
        break;
    case 5:
        dc = 4;
        for (i = 0; i < 8; i++)
            dc += d[i - bps];
        dc >>= 3;
        for (j = 0; j < 8; j++)
            for (i = 0; i < 8; i++)
                d[i + j * bps] = (u8)dc;
        break;
    default:
        for (j = 0; j < 8; j++)
            memset(d + j * bps, 128, 8);
        break;
    }
}

/* Residuals --------------------------------------------------------------- */

static int left_nz, left_dc;
static u8 above_nz[VP8_MAX_MB];
static u8 above_dc[VP8_MAX_MB];

/* How a 4x4 block's coefficients have to be transformed: 0 none, 1 DC only,
   2 DC plus the first AC, 3 the full transform.  `nz` is the scan position at
   which the token decoder stopped, so it is one past the last coded
   coefficient (and equals `first` when the block has none). */
static int nz_code(int nz)
{
    if (nz <= 1)
        return nz;                 /* 0 none, 1 DC */
    return nz == 2 ? 2 : 3;
}

/* Parses one macroblock's coefficients into coef[384] (16 luma blocks, then
   four U and four V blocks) and returns non-zero when the macroblock has no
   coefficients at all. */
static int parse_residuals(Vp8 *v, BDec *b, int seg, int i4x4, int *coef,
                           u32 *nzy, u32 *nzuv, int mbx)
{
    int y1[2], y2[2], uv[2];
    int *dst = coef;
    int type, first, tnz, lnz, y, x, ch;
    int ab = above_nz[mbx], lf = left_nz;
    u32 ny = 0;

    quant_set(v, seg, y1, y2, uv);
    memset(coef, 0, 384 * sizeof(int));

    if (!i4x4) {
        int dc[16], wdc[16];
        int ctx = above_dc[mbx] + left_dc;

        memset(dc, 0, sizeof(dc));
        int nz = get_coeffs(v, b, 1, ctx, y2, 0, dc);

        above_dc[mbx] = left_dc = nz > 0;
        if (nz > 1) {
            wht(dc, wdc);
            for (y = 0; y < 16; y++)
                coef[y * 16] = wdc[y];
        } else {
            int dc0 = (dc[0] + 3) >> 3;
            for (y = 0; y < 16; y++)
                coef[y * 16] = dc0;
        }
        type = 0;
        first = 1;
    } else {
        type = 3;
        first = 0;
    }

    tnz = ab & 0x0f;
    lnz = lf & 0x0f;
    for (y = 0; y < 4; y++) {
        int l = lnz & 1;
        for (x = 0; x < 4; x++) {
            int nz = get_coeffs(v, b, type, l + (tnz & 1), y1, first, dst);

            l = nz > first;
            tnz = (tnz >> 1) | (l << 7);
            ny = (ny << 2) | (u32)nz_code(nz);
            dst += 16;
        }
        tnz >>= 4;
        lnz = (lnz >> 1) | (l << 7);
    }
    ab = (ab & 0xf0) | (tnz & 0x0f);
    lf = (lf & 0xf0) | (lnz >> 4);
    *nzy = ny;

    ny = 0;
    for (ch = 0; ch < 2; ch++) {
        int sh = 4 + 2 * ch;
        u32 nc = 0;

        tnz = (ab >> sh) & 0x03;
        lnz = (lf >> sh) & 0x03;
        for (y = 0; y < 2; y++) {
            int l = lnz & 1;
            for (x = 0; x < 2; x++) {
                int nz = get_coeffs(v, b, 2, l + (tnz & 1), uv, 0, dst);

                l = nz > 0;
                tnz = (tnz >> 1) | (l << 3);
                nc = (nc << 2) | (u32)nz_code(nz);
                dst += 16;
            }
            tnz >>= 2;
            lnz = (lnz >> 1) | (l << 5);
        }
        ab = (ab & ~(3 << sh)) | ((tnz & 3) << sh);
        lf = (lf & ~(3 << sh)) | (((lnz >> 4) & 3) << sh);
        ny |= nc << (8 * ch);
    }
    above_nz[mbx] = (u8)ab;
    left_nz = lf;
    *nzuv = ny;
    return !(*nzy | *nzuv);
}

/* Macroblock reconstruction ------------------------------------------------ */

/* Above-right samples for 4x4 prediction: the four pixels after the block's
   top row, which lie in the next macroblock (or are replicated at the right
   frame edge).  Rows 3, 7 and 11 use the same four samples. */
static void set_top_right(u8 *yd, int mbx, int row)
{
    u8 *tr = yd - BPS + 16;
    int i;

    if (row == 0) {
        for (i = 0; i < 4; i++)
            tr[i] = 127;
    } else if (mbx == mb_cols - 1) {
        for (i = 0; i < 4; i++)
            tr[i] = tr[-1];
    }
    for (i = 0; i < 4; i++) {
        tr[4 * BPS + i] = tr[i];
        tr[8 * BPS + i] = tr[i];
        tr[12 * BPS + i] = tr[i];
    }
}

/* `ac3` marks the two-coefficient shortcut as usable.  Luma takes it; chroma
   does not, because libwebp reconstructs U/V with the full transform as soon
   as a block carries any AC coefficient at all. */
static void do_block(int code, const int *c, u8 *d, int bps, int ac3)
{
    if (code == 3)
        idct4x4(c, d, bps);
    else if (code == 2)
        ac3 ? idct_ac3(c, d, bps) : idct4x4(c, d, bps);
    else if (code == 1)
        idct_dc(c, d, bps);
}

/* DC prediction of a 16x16 or 8x8 block is replaced by a variant when the
   macroblock sits on the top or left frame edge. */
static int edge_mode(int mode, int mbx, int row)
{
    if (mode != 0)
        return mode;
    if (mbx == 0)
        return row == 0 ? 6 : 5;
    return row == 0 ? 4 : 0;
}

static void decode_mb(Vp8 *v, BDec *tb, int mbx, int row, int seg, int skip,
                      int y_mode, int uv_mode, const u8 *bmodes)
{
    int coef[384];
    u32 nzy = 0, nzuv = 0;
    int i4x4 = y_mode == 4;
    int no_coef = 1;
    u8 *yd = yp + (row * 16) * y_bps + mbx * 16;
    u8 *ud = up + (row * 8) * uv_bps + mbx * 8;
    u8 *vd = vp + (row * 8) * uv_bps + mbx * 8;
    int n;

    if (!skip) {
        no_coef = parse_residuals(v, tb, seg, i4x4, coef, &nzy, &nzuv, mbx);
    } else {
        above_nz[mbx] = 0;
        left_nz = 0;
        if (!i4x4) {
            above_dc[mbx] = 0;
            left_dc = 0;
        }
    }

    if (i4x4) {
        set_top_right(yd, mbx, row);
        for (n = 0; n < 16; n++) {
            u8 *d = yd + (n / 4) * 4 * BPS + (n % 4) * 4;

            pred4(bmodes[n], d);
            do_block((int)((nzy >> (2 * (15 - n))) & 3), coef + n * 16, d, BPS,
                     1);
        }
    } else {
        pred16(edge_mode(y_mode, mbx, row), yd);
        for (n = 0; n < 16; n++)
            do_block((int)((nzy >> (2 * (15 - n))) & 3), coef + n * 16,
                     yd + (n / 4) * 4 * BPS + (n % 4) * 4, BPS, 1);
    }

    {
        int m = edge_mode(uv_mode, mbx, row);

        pred8(m, ud, uv_bps);
        pred8(m, vd, uv_bps);
    }
    for (n = 0; n < 8; n++) {
        u8 *d = (n < 4 ? ud : vd) + ((n & 3) / 2) * 4 * uv_bps +
                ((n & 3) % 2) * 4;
        int code = (int)((nzuv >> (2 * (3 - (n & 3)) + 8 * (n >> 2))) & 3);

        do_block(code, coef + (16 + n) * 16, d, uv_bps, 0);
    }

    mb_fstr[row * mb_cols + mbx] = (u8)(seg * 2 + i4x4);
    mb_inner[row * mb_cols + mbx] = (u8)(i4x4 || !no_coef);
}

/* Loop filter ------------------------------------------------------------- */

static void do_filter2(u8 *p, int step)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0) + clip_s1(p1 - q1);
    int a1 = clip_s2((a + 4) >> 3);
    int a2 = clip_s2((a + 3) >> 3);

    p[-step] = (u8)clip8(p0 + a2);
    p[0] = (u8)clip8(q0 - a1);
}

static void do_filter4(u8 *p, int step)
{
    int p1 = p[-2 * step], p0 = p[-step], q0 = p[0], q1 = p[step];
    int a = 3 * (q0 - p0);
    int a1 = clip_s2((a + 4) >> 3);
    int a2 = clip_s2((a + 3) >> 3);
    int a3 = (a1 + 1) >> 1;

    p[-2 * step] = (u8)clip8(p1 + a3);
    p[-step] = (u8)clip8(p0 + a2);
    p[0] = (u8)clip8(q0 - a1);
    p[step] = (u8)clip8(q1 - a3);
}

static void do_filter6(u8 *p, int step)
{
    int p2 = p[-3 * step], p1 = p[-2 * step], p0 = p[-step];
    int q0 = p[0], q1 = p[step], q2 = p[2 * step];
    int a = clip_s1(3 * (q0 - p0) + clip_s1(p1 - q1));
    int a1 = (27 * a + 63) >> 7;
    int a2 = (18 * a + 63) >> 7;
    int a3 = (9 * a + 63) >> 7;

    p[-3 * step] = (u8)clip8(p2 + a3);
    p[-2 * step] = (u8)clip8(p1 + a2);
    p[-step] = (u8)clip8(p0 + a1);
    p[0] = (u8)clip8(q0 - a1);
    p[step] = (u8)clip8(q1 - a2);
    p[2 * step] = (u8)clip8(q2 - a3);
}

static int iabs(int v)
{
    return v < 0 ? -v : v;
}

static int hev_test(u8 *p, int step, int thresh)
{
    return iabs(p[-2 * step] - p[-step]) > thresh ||
           iabs(p[step] - p[0]) > thresh;
}

static int needs_filter(u8 *p, int step, int t)
{
    return 4 * iabs(p[-step] - p[0]) + iabs(p[-2 * step] - p[step]) <= t;
}

static int needs_filter2(u8 *p, int step, int t, int it)
{
    if (4 * iabs(p[-step] - p[0]) + iabs(p[-2 * step] - p[step]) > t)
        return 0;
    return iabs(p[-4 * step] - p[-3 * step]) <= it &&
           iabs(p[-3 * step] - p[-2 * step]) <= it &&
           iabs(p[-2 * step] - p[-step]) <= it &&
           iabs(p[3 * step] - p[2 * step]) <= it &&
           iabs(p[2 * step] - p[step]) <= it &&
           iabs(p[step] - p[0]) <= it;
}

static void filter_loop(u8 *p, int hs, int vs, int size, int lim, int ilim,
                        int hev_t, int six)
{
    int t2 = 2 * lim + 1;

    while (size-- > 0) {
        if (needs_filter2(p, hs, t2, ilim)) {
            if (hev_test(p, hs, hev_t))
                do_filter2(p, hs);
            else if (six)
                do_filter6(p, hs);
            else
                do_filter4(p, hs);
        }
        p += vs;
    }
}

static void simple_loop(u8 *p, int hs, int vs, int size, int lim)
{
    int t2 = 2 * lim + 1;

    while (size-- > 0) {
        if (needs_filter(p, hs, t2))
            do_filter2(p, hs);
        p += vs;
    }
}

/* An edge is filtered across it and walked along it: a vertical edge (the
   left side of a macroblock, and the inner edges inside it) is crossed one
   sample to the right and walked down one row at a time, a horizontal edge
   (the top side) is crossed one row down and walked along the row.  The
   trailing "i" picks the inner edges, four samples in. */

static void ve16(u8 *p, int lim, int ilim, int hv)
{
    filter_loop(p, 1, BPS, 16, lim, ilim, hv, 1);
}

static void ve16i(u8 *p, int lim, int ilim, int hv)
{
    for (int k = 4; k <= 12; k += 4)
        filter_loop(p + k, 1, BPS, 16, lim, ilim, hv, 0);
}

static void he16(u8 *p, int lim, int ilim, int hv)
{
    filter_loop(p, BPS, 1, 16, lim, ilim, hv, 1);
}

static void he16i(u8 *p, int lim, int ilim, int hv)
{
    for (int k = 4; k <= 12; k += 4)
        filter_loop(p + k * BPS, BPS, 1, 16, lim, ilim, hv, 0);
}

static void ve8(u8 *u, u8 *v, int lim, int ilim, int hv)
{
    filter_loop(u, 1, uv_bps, 8, lim, ilim, hv, 1);
    filter_loop(v, 1, uv_bps, 8, lim, ilim, hv, 1);
}

static void ve8i(u8 *u, u8 *v, int lim, int ilim, int hv)
{
    filter_loop(u + 4, 1, uv_bps, 8, lim, ilim, hv, 0);
    filter_loop(v + 4, 1, uv_bps, 8, lim, ilim, hv, 0);
}

static void he8(u8 *u, u8 *v, int lim, int ilim, int hv)
{
    filter_loop(u, uv_bps, 1, 8, lim, ilim, hv, 1);
    filter_loop(v, uv_bps, 1, 8, lim, ilim, hv, 1);
}

/* A chroma block is eight samples wide, so its inner edge sits at four. */
static void he8i(u8 *u, u8 *v, int lim, int ilim, int hv)
{
    filter_loop(u + 4 * uv_bps, uv_bps, 1, 8, lim, ilim, hv, 0);
    filter_loop(v + 4 * uv_bps, uv_bps, 1, 8, lim, ilim, hv, 0);
}

static void sve16(u8 *p, int lim)
{
    simple_loop(p, 1, BPS, 16, lim);
}

static void sve16i(u8 *p, int lim)
{
    for (int k = 4; k <= 12; k += 4)
        simple_loop(p + k, 1, BPS, 16, lim);
}

static void she16(u8 *p, int lim)
{
    simple_loop(p, BPS, 1, 16, lim);
}

static void she16i(u8 *p, int lim)
{
    for (int k = 4; k <= 12; k += 4)
        simple_loop(p + k * BPS, BPS, 1, 16, lim);
}

static void filter_mb(Vp8 *v, int mbx, int row)
{
    FStr *f = &fstr[mb_fstr[row * mb_cols + mbx]];
    int inner = mb_inner[row * mb_cols + mbx];
    int lim = f->limit;
    u8 *yd = yp + row * 16 * BPS + mbx * 16;
    u8 *ud = up + row * 8 * uv_bps + mbx * 8;
    u8 *vd = vp + row * 8 * uv_bps + mbx * 8;

    if (!lim)
        return;
    if (v->simple) {
        if (mbx)
            sve16(yd, lim + 4);
        if (row)
            she16(yd, lim + 4);
        if (inner) {
            sve16i(yd, lim);
            she16i(yd, lim);
        }
        return;
    }
    if (mbx) {
        ve16(yd, lim + 4, f->ilevel, f->hev);
        ve8(ud, vd, lim + 4, f->ilevel, f->hev);
    }
    if (inner) {
        ve16i(yd, lim, f->ilevel, f->hev);
        ve8i(ud, vd, lim, f->ilevel, f->hev);
    }
    if (row) {
        he16(yd, lim + 4, f->ilevel, f->hev);
        he8(ud, vd, lim + 4, f->ilevel, f->hev);
    }
    if (inner) {
        he16i(yd, lim, f->ilevel, f->hev);
        he8i(ud, vd, lim, f->ilevel, f->hev);
    }
}

static void build_fstr(Vp8 *v)
{
    for (int s = 0; s < 4; s++) {
        int base = v->level;

        if (v->seg_on)
            base = v->seg_abs ? v->seg_q[s] : base + v->seg_q[s];
        for (int m = 0; m < 2; m++) {
            FStr *f = &fstr[s * 2 + m];
            int lv = base;

            if (v->lf_delta) {
                lv += v->ref_delta[0];
                if (m)
                    lv += v->mode_delta[0];
            }
            lv = lv < 0 ? 0 : lv > 63 ? 63 : lv;
            f->limit = 0;
            if (!lv)
                continue;
            int il = lv;
            if (v->sharp > 0) {
                il >>= v->sharp > 4 ? 2 : 1;
                if (il > 9 - v->sharp)
                    il = 9 - v->sharp;
            }
            if (il < 1)
                il = 1;
            f->ilevel = (u8)il;
            f->limit = (u8)(2 * lv + il);
            f->hev = (u8)(lv >= 40 ? 2 : lv >= 15 ? 1 : 0);
        }
    }
}

/* Header ------------------------------------------------------------------ */

static int vp8_header(Vp8 *v, const u8 *d, int len, BDec *hd)
{
    u32 tag, plen;
    int base, avail;

    if (len < 10)
        return 0;
    tag = (u32)d[0] | ((u32)d[1] << 8) | ((u32)d[2] << 16);
    if (tag & 1)                       /* not a key frame */
        return 0;
    if (!(tag & (1u << 4)))            /* frame not displayable */
        return 0;
    if (((tag >> 1) & 7) > 3)
        return 0;
    if (d[3] != 0x9d || d[4] != 0x01 || d[5] != 0x2a)
        return 0;
    v->w = (int)((((u32)d[7] << 8) | d[6]) & 0x3fff);
    v->h = (int)((((u32)d[9] << 8) | d[8]) & 0x3fff);
    if (v->w < 1 || v->h < 1)
        return 0;

    plen = tag >> 5;
    if (plen < 1 || plen > (u32)len - 10)
        return 0;
    bd_init(hd, d + 10, (int)plen);

    (void)bd_bool(hd, 128);            /* colour space */
    (void)bd_bool(hd, 128);            /* clamping type */

    v->seg_on = bd_bool(hd, 128);
    if (v->seg_on) {
        v->seg_map = bd_bool(hd, 128);
        if (bd_bool(hd, 128)) {
            v->seg_abs = bd_bool(hd, 128);
            for (int i = 0; i < 4; i++)
                v->seg_q[i] = bd_bool(hd, 128) ? bd_signed(hd, 7) : 0;
            for (int i = 0; i < 4; i++)
                v->seg_lf[i] = bd_bool(hd, 128) ? bd_signed(hd, 6) : 0;
        }
        if (v->seg_map)
            for (int i = 0; i < 3; i++)
                v->seg_p[i] = bd_bool(hd, 128) ? (int)bd_bits(hd, 8) : 255;
    }

    v->simple = bd_bool(hd, 128);
    v->level = (int)bd_bits(hd, 6);
    v->sharp = (int)bd_bits(hd, 3);
    v->lf_delta = bd_bool(hd, 128);
    if (v->lf_delta && bd_bool(hd, 128)) {
        for (int i = 0; i < 4; i++)
            if (bd_bool(hd, 128))
                v->ref_delta[i] = bd_signed(hd, 6);
        for (int i = 0; i < 4; i++)
            if (bd_bool(hd, 128))
                v->mode_delta[i] = bd_signed(hd, 6);
    }

    v->nparts = 1 << (int)bd_bits(hd, 2);
    if (hd->err)
        return 0;

    base = 10 + (int)plen;
    avail = len - base;
    if (avail < 3 * (v->nparts - 1))
        return 0;
    {
        const u8 *sz = d + base;
        int used = 3 * (v->nparts - 1);
        int off = base + used;

        for (int i = 0; i < v->nparts - 1; i++) {
            int n = (int)sz[0] | ((int)sz[1] << 8) | ((int)sz[2] << 16);

            if (n > avail - used)
                return 0;
            bd_init(&v->tp[i], d + off, n);
            off += n;
            used += n;
            sz += 3;
        }
        bd_init(&v->tp[v->nparts - 1], d + off, avail - used);
    }

    v->q_index = (int)bd_bits(hd, 7);
    v->y1dc = bd_bool(hd, 128) ? bd_signed(hd, 4) : 0;
    v->y2dc = bd_bool(hd, 128) ? bd_signed(hd, 4) : 0;
    v->y2ac = bd_bool(hd, 128) ? bd_signed(hd, 4) : 0;
    v->uvdc = bd_bool(hd, 128) ? bd_signed(hd, 4) : 0;
    v->uvac = bd_bool(hd, 128) ? bd_signed(hd, 4) : 0;

    (void)bd_bool(hd, 128);            /* refresh entropy probabilities */

    for (int t = 0; t < 4; t++)
        for (int b = 0; b < 8; b++)
            for (int c = 0; c < 3; c++)
                for (int i = 0; i < 11; i++) {
                    if (bd_bool(hd, vp8_coeff_update[t][b][c][i]))
                        v->coef[t][b][c][i] = (u8)bd_bits(hd, 8);
                    else
                        v->coef[t][b][c][i] = vp8_coeff_probs[t][b][c][i];
                }

    v->skip_on = bd_bool(hd, 128);
    if (v->skip_on)
        v->skip_prob = (int)bd_bits(hd, 8);

    return !hd->err;
}

/* Colour conversion ------------------------------------------------------- */

#define YUV_MASK2 ((256 << 6) - 1)

static int yuv_clip(int v)
{
    if (v & ~YUV_MASK2)
        return v < 0 ? 0 : 255;
    return v >> 6;
}

static int yuv_r(int y, int v)
{
    return yuv_clip((y * 19077 >> 8) + (v * 26149 >> 8) - 14234);
}

static int yuv_g(int y, int u, int v)
{
    return yuv_clip((y * 19077 >> 8) - (u * 6419 >> 8) - (v * 13320 >> 8) +
                    8708);
}

static int yuv_b(int y, int u)
{
    return yuv_clip((y * 19077 >> 8) + (u * 33050 >> 8) - 17685);
}

static u32 rgb_of(int y, int u, int v)
{
    return (0xffu << 24) | ((u32)yuv_r(y, v) << 16) |
           ((u32)yuv_g(y, u, v) << 8) | (u32)yuv_b(y, u);
}

/* Chroma upsampling.  A 4:2:0 chroma sample sits at the centre of the 2x2 luma
   quad it covers, so luma rows and columns fall a quarter of a sample away
   from it and are mixed 3:1 with the neighbour instead of being replicated.
   This is what browsers do, and it avoids hard chroma edges at half
   resolution.  `r1` is the second luma row of the pair (-1 for none). */
static void up_rows(const u8 *yp, int r0, int r1, const u8 *tu, const u8 *tv,
                    const u8 *cu, const u8 *cv, u32 *out, int off, int w)
{
    const u8 *y0 = yp + r0 * y_bps;
    const u8 *y1 = r1 >= 0 ? yp + r1 * y_bps : 0;
    u32 *o0 = out + off;
    u32 *o1 = r1 >= 0 ? out + off + w : 0;
    int tl_u = tu[0], tl_v = tv[0], bl_u = cu[0], bl_v = cv[0];
    int last = (w - 1) >> 1;
    int x, u, v;

    u = (3 * tl_u + bl_u + 2) >> 2;
    v = (3 * tl_v + bl_v + 2) >> 2;
    o0[0] = rgb_of(y0[0], u, v);
    if (o1) {
        u = (3 * bl_u + tl_u + 2) >> 2;
        v = (3 * bl_v + tl_v + 2) >> 2;
        o1[0] = rgb_of(y1[0], u, v);
    }

    for (x = 1; x <= last; x++) {
        int t_u = tu[x], t_v = tv[x], c_u = cu[x], c_v = cv[x];
        int au = tl_u + t_u + bl_u + c_u + 8;
        int av = tl_v + t_v + bl_v + c_v + 8;
        int d12u = (au + 2 * (t_u + bl_u)) >> 3;
        int d12v = (av + 2 * (t_v + bl_v)) >> 3;
        int d03u = (au + 2 * (tl_u + c_u)) >> 3;
        int d03v = (av + 2 * (tl_v + c_v)) >> 3;

        o0[2 * x - 1] = rgb_of(y0[2 * x - 1], (d12u + tl_u) >> 1,
                               (d12v + tl_v) >> 1);
        o0[2 * x] = rgb_of(y0[2 * x], (d03u + t_u) >> 1, (d03v + t_v) >> 1);
        if (o1) {
            o1[2 * x - 1] = rgb_of(y1[2 * x - 1], (d03u + bl_u) >> 1,
                                   (d03v + bl_v) >> 1);
            o1[2 * x] = rgb_of(y1[2 * x], (d12u + c_u) >> 1,
                               (d12v + c_v) >> 1);
        }
        tl_u = t_u;
        tl_v = t_v;
        bl_u = c_u;
        bl_v = c_v;
    }

    if (!(w & 1)) {
        u = (3 * tl_u + bl_u + 2) >> 2;
        v = (3 * tl_v + bl_v + 2) >> 2;
        o0[w - 1] = rgb_of(y0[w - 1], u, v);
        if (o1) {
            u = (3 * bl_u + tl_u + 2) >> 2;
            v = (3 * bl_v + tl_v + 2) >> 2;
            o1[w - 1] = rgb_of(y1[w - 1], u, v);
        }
    }
}

/* Entry point ------------------------------------------------------------- */

int vp8_decode(const u8 *d, int len, u32 *out, int maxpx, Img *img,
               const u8 *alpha, int alen)
{
    Vp8 v;
    BDec hd;
    int i, x, y, row;

    memset(&v, 0, sizeof(v));
    if (!vp8_header(&v, d, len, &hd))
        return 0;
    if ((i64)v.w * v.h > (i64)maxpx || (i64)v.w * v.h > VP8_MAX_PX)
        return 0;
    mb_cols = (v.w + 15) / 16;
    mb_rows = (v.h + 15) / 16;
    if (mb_cols > VP8_MAX_MB || mb_rows > VP8_MAX_MB ||
        mb_cols * mb_rows > VP8_MAX_MBS)
        return 0;
    y_bps = mb_cols * 16 + 5;
    uv_bps = mb_cols * 8 + 5;
    if ((i64)y_bps * (mb_rows * 16 + 1) > (i64)VP8_Y_BUF ||
        (i64)uv_bps * (mb_rows * 8 + 1) > (i64)VP8_UV_BUF)
        return 0;

    yp = ybuf + y_bps + 1;
    up = ubuf + uv_bps + 1;
    vp = vbuf + uv_bps + 1;

    memset(ybuf, 127, y_bps);
    memset(ubuf, 127, uv_bps);
    memset(vbuf, 127, uv_bps);
    for (y = 0; y < mb_rows * 16; y++)
        yp[y * y_bps - 1] = 129;
    for (y = 0; y < mb_rows * 8; y++) {
        up[y * uv_bps - 1] = 129;
        vp[y * uv_bps - 1] = 129;
    }

    memset(above_nz, 0, mb_cols);
    memset(above_dc, 0, mb_cols);
    memset(mb_above_modes, 0, (size_t)mb_cols * 4);

    build_fstr(&v);

    for (row = 0; row < mb_rows; row++) {
        BDec *tb = &v.tp[row & (v.nparts - 1)];
        u8 left_modes[4] = { 0, 0, 0, 0 };
        u8 bmodes[16];

        left_nz = 0;
        left_dc = 0;

        for (int mbx = 0; mbx < mb_cols; mbx++) {
            u8 *top = mb_above_modes + mbx * 4;
            int seg = 0, skip = 0, y_mode;

            if (v.seg_on && v.seg_map)
                seg = !bd_bool(&hd, v.seg_p[0]) ? bd_bool(&hd, v.seg_p[1])
                      : 2 + bd_bool(&hd, v.seg_p[2]);
            if (v.skip_on)
                skip = bd_bool(&hd, v.skip_prob);
            if (!bd_bool(&hd, 145)) {
                y_mode = 4;
                for (i = 0; i < 4; i++) {
                    int lm = left_modes[i];
                    for (int j = 0; j < 4; j++) {
                        const u8 *p = vp8_bmode_probs[top[j]][lm];
                        int m = !bd_bool(&hd, p[0]) ? 0
                                : !bd_bool(&hd, p[1]) ? 1
                                : !bd_bool(&hd, p[2]) ? 2
                                : !bd_bool(&hd, p[3])
                                      ? (!bd_bool(&hd, p[4]) ? 3
                                         : (!bd_bool(&hd, p[5]) ? 4 : 5))
                                      : (!bd_bool(&hd, p[6]) ? 6
                                         : (!bd_bool(&hd, p[7]) ? 7
                                            : (!bd_bool(&hd, p[8]) ? 8 : 9)));
                        top[j] = (u8)m;
                        bmodes[i * 4 + j] = (u8)m;
                        lm = m;
                    }
                    left_modes[i] = (u8)lm;
                }
            } else {
                y_mode = bd_bool(&hd, 156)
                             ? (bd_bool(&hd, 128) ? 1 : 3)
                             : (bd_bool(&hd, 163) ? 2 : 0);
                for (i = 0; i < 4; i++) {
                    top[i] = (u8)y_mode;
                    left_modes[i] = (u8)y_mode;
                }
            }
            {
                int uv_mode = !bd_bool(&hd, 142) ? 0
                              : !bd_bool(&hd, 114) ? 2
                              : bd_bool(&hd, 183) ? 1 : 3;

                decode_mb(&v, tb, mbx, row, seg, skip, y_mode, uv_mode,
                          bmodes);
            }
            if (hd.err || tb->err)
                return 0;
        }
    }

    for (row = 0; row < mb_rows; row++)
        for (int mbx = 0; mbx < mb_cols; mbx++)
            filter_mb(&v, mbx, row);

    if (alpha && alen > 0) {
        int method = alpha[0] & 3;
        int filt = (alpha[0] >> 2) & 3;

        if (method == 0) {
            if (alen - 1 < v.w * v.h)
                return 0;
            memcpy(abuf, alpha + 1, (size_t)v.w * v.h);
        } else if (method == 1) {
            if (!webp_alpha_decode(alpha, alen, out, v.w, v.h, abuf))
                return 0;
        } else {
            return 0;
        }
        for (y = 0; y < v.h; y++)
            for (x = 0; x < v.w; x++) {
                int idx = y * v.w + x;
                int a = abuf[idx], pred;

                if (!idx)
                    pred = 0;
                else if (filt == 1)
                    pred = x ? abuf[idx - 1] : abuf[idx - v.w];
                else if (filt == 2)
                    pred = y ? abuf[idx - v.w] : abuf[idx - 1];
                else if (filt == 3)
                    pred = !y ? abuf[idx - 1]
                           : !x ? abuf[idx - v.w]
                                : clip8(abuf[idx - 1] + abuf[idx - v.w] -
                                        abuf[idx - v.w - 1]);
                else
                    pred = 0;
                abuf[idx] = (u8)((pred + a) & 0xff);
            }
    }

    {
        const u8 *u0 = up, *v0 = vp;
        int r;

        /* Row 0 mirrors the first chroma row (no sample above the frame). */
        up_rows(yp, 0, 0, u0, v0, u0, v0, out, 0, v.w);
        for (r = 1; 2 * r < v.h; r++) {
            const u8 *tu = up + (r - 1) * uv_bps;
            const u8 *tv = vp + (r - 1) * uv_bps;

            up_rows(yp, 2 * r - 1, 2 * r, tu, tv, tu + uv_bps, tv + uv_bps,
                    out, (2 * r - 1) * v.w, v.w);
        }
        if (!(v.h & 1)) {
            const u8 *lu = up + (v.h / 2 - 1) * uv_bps;
            const u8 *lv = vp + (v.h / 2 - 1) * uv_bps;

            up_rows(yp, v.h - 1, -1, lu, lv, lu, lv, out,
                    (v.h - 1) * v.w, v.w);
        }
    }

    if (alpha && alen > 0)
        for (y = 0; y < v.h; y++)
            for (x = 0; x < v.w; x++)
                out[y * v.w + x] = (out[y * v.w + x] & 0x00ffffffu) |
                                   ((u32)abuf[y * v.w + x] << 24);

    img->w = v.w;
    img->h = v.h;
    img->px = out;
    return 1;
}
