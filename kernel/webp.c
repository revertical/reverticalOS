/* WebP decoder.

   Two bitstreams share the RIFF container: VP8L (lossless) and VP8 (lossy).
   Both are decoded here without allocations; the caller's scratch buffer is
   used for the image and for the small transform sub-images, and the few
   tables that have to outlive a transform live in static arrays.

   Everything is integer arithmetic: no floating point, no libc. */

#include "webp.h"
#include "string.h"

#define WGREEN_MAX  (256 + 24 + 2048)
#define WMAX_GROUPS 64
#define WMAX_BLOCKS (96 * 1024)

static u32 le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static u32 pack(u32 r, u32 g, u32 b, u32 a)
{
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* Bit reader -------------------------------------------------------------- */

typedef struct {
    const u8 *d;
    int len;
    int pos;                        /* bit position */
    int err;
} BR;

static u32 br_bits(BR *b, int n)
{
    u32 v = 0;
    for (int i = 0; i < n; i++) {
        int byte = b->pos >> 3;
        if (byte >= b->len) {
            b->err = 1;
            return v;
        }
        v |= (u32)((b->d[byte] >> (b->pos & 7)) & 1) << i;
        b->pos++;
    }
    return v;
}

static int br_bit(BR *b)
{
    return (int)(br_bits(b, 1) & 1);
}

/* Canonical prefix codes -------------------------------------------------- */

typedef struct {
    u16 count[16];
    u16 *sym;
    int nsym;
    int empty;
} Huff;

static void huff_build(Huff *h, const u8 *lens, int n, u16 *sym)
{
    memset(h->count, 0, sizeof(h->count));
    for (int i = 0; i < n; i++) {
        int l = lens[i];
        if (l > 15)
            l = 15;
        h->count[l]++;
    }
    h->count[0] = 0;
    int total = 0;
    for (int l = 1; l <= 15; l++)
        total += h->count[l];
    h->sym = sym;
    h->nsym = total;
    h->empty = (total == 0);
    int offs[16], acc = 0;
    for (int l = 1; l <= 15; l++) {
        offs[l] = acc;
        acc += h->count[l];
    }
    for (int i = 0; i < n; i++)
        if (lens[i])
            sym[offs[lens[i]]++] = (u16)i;
}

static int huff_code(BR *b, const Huff *h)
{
    if (h->empty)
        return 0;
    /* A single-leaf code consumes no bits at all. */
    if (h->nsym == 1)
        return h->sym[0];
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code = (code << 1) | br_bit(b);
        int cnt = h->count[len];
        int v = code - first;
        if (v < cnt)
            return h->sym[index + v];
        index += cnt;
        first = (first + cnt) << 1;
    }
    b->err = 1;
    return 0;
}

/* Read one prefix code's lengths. */
static int read_huff(BR *b, int alphabet, u8 *lens)
{
        memset(lens, 0, (size_t)alphabet);
    if (br_bit(b)) {                /* simple code */
        int nsym = br_bit(b) + 1;
        int is8 = br_bit(b);
        int s0 = (int)br_bits(b, is8 ? 8 : 1);
        if (s0 >= alphabet) {
            b->err = 1;
            return 0;
        }
        lens[s0] = 1;
        if (nsym == 2) {
            int s1 = (int)br_bits(b, 8);
            if (s1 < alphabet)
                lens[s1] = 1;
        }
        return 1;
    }

    int ncl = 4 + (int)br_bits(b, 4);
        static const u8 order[19] = {
        17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    };
    u8 cl[19];
    memset(cl, 0, sizeof(cl));
    for (int i = 0; i < ncl && i < 19; i++)
        cl[order[i]] = (u8)br_bits(b, 3);
    Huff ch;
    u16 csym[19];
    huff_build(&ch, cl, 19, csym);
        if (ch.empty) {
        b->err = 1;
        return 0;
    }

    int maxsym = alphabet;
    if (br_bit(b)) {
        int nbits = 2 + 2 * (int)br_bits(b, 3);
        maxsym = 2 + (int)br_bits(b, nbits);
        if (maxsym > alphabet) {
            b->err = 1;
            return 0;
        }
    }
        /* max_symbol counts the number of symbols read from the code-length
       code itself; a repeat symbol may emit more lengths than that.  The
       runs are only clipped by the alphabet. */
    int i = 0, prev = 8, ncode = 0;
    while (i < alphabet && ncode < maxsym) {
        int c;
        ncode++;
        c = huff_code(b, &ch);
        if (b->err)
            return 0;
        if (c < 16) {
            lens[i++] = (u8)c;
            if (c)
                prev = c;
        } else if (c == 16) {
            int n = 3 + (int)br_bits(b, 2);
            while (n-- > 0 && i < alphabet)
                lens[i++] = (u8)prev;
        } else if (c == 17) {
            int n = 3 + (int)br_bits(b, 3);
            while (n-- > 0 && i < alphabet)
                lens[i++] = 0;
        } else {
            int n = 11 + (int)br_bits(b, 7);
            while (n-- > 0 && i < alphabet)
                lens[i++] = 0;
        }
    }
    return !b->err;
}

/* LZ77 prefix value ------------------------------------------------------- */

static int prefix_val(BR *b, int code)
{
    if (code < 0 || code > 39) {
        b->err = 1;
        return 0;
    }
    if (code < 4)
        return code + 1;
    int extra = (code - 2) >> 1;
    int offset = (2 + (code & 1)) << extra;
    return offset + (int)br_bits(b, extra) + 1;
}

/* Distance mapping for the 120 near codes, as (x, y) pairs. */
static const i8 dist_map[240] = {
     0, 1,   1, 0,   1, 1,  -1, 1,   0, 2,   2, 0,   1, 2,  -1, 2,
     2, 1,  -2, 1,   2, 2,  -2, 2,   0, 3,   3, 0,   1, 3,  -1, 3,
     3, 1,  -3, 1,   2, 3,  -2, 3,   3, 2,  -3, 2,   0, 4,   4, 0,
     1, 4,  -1, 4,   4, 1,  -4, 1,   3, 3,  -3, 3,   2, 4,  -2, 4,
     4, 2,  -4, 2,   0, 5,   3, 4,  -3, 4,   4, 3,  -4, 3,   5, 0,
     1, 5,  -1, 5,   5, 1,  -5, 1,   2, 5,  -2, 5,   5, 2,  -5, 2,
     4, 4,  -4, 4,   3, 5,  -3, 5,   5, 3,  -5, 3,   0, 6,   6, 0,
     1, 6,  -1, 6,   6, 1,  -6, 1,   2, 6,  -2, 6,   6, 2,  -6, 2,
     4, 5,  -4, 5,   5, 4,  -5, 4,   3, 6,  -3, 6,   6, 3,  -6, 3,
     0, 7,   7, 0,   1, 7,  -1, 7,   5, 5,  -5, 5,   7, 1,  -7, 1,
     4, 6,  -4, 6,   6, 4,  -6, 4,   2, 7,  -2, 7,   7, 2,  -7, 2,
     3, 7,  -3, 7,   7, 3,  -7, 3,   5, 6,  -5, 6,   6, 5,  -6, 5,
     8, 0,   4, 7,  -4, 7,   7, 4,  -7, 4,   8, 1,   8, 2,   6, 6,
    -6, 6,   8, 3,   5, 7,  -5, 7,   7, 5,  -7, 5,   8, 4,   6, 7,
    -6, 7,   7, 6,  -7, 6,   8, 5,   7, 7,  -7, 7,   8, 6,   8, 7
};

/* Shared state ------------------------------------------------------------ */

static u8 g_lg[WMAX_GROUPS][WGREEN_MAX];
static u8 g_lr[WMAX_GROUPS][256];
static u8 g_lb[WMAX_GROUPS][256];
static u8 g_la[WMAX_GROUPS][256];
static u8 g_ld[WMAX_GROUPS][40];

static u16 hsym_g[WGREEN_MAX];
static u16 hsym_r[256], hsym_b[256], hsym_a[256];
static u16 hsym_d[40];

static Huff g_hg, g_hr, g_hb, g_ha, g_hd;

static u16 g_meta[WMAX_BLOCKS];
static u8  g_pred[WMAX_BLOCKS];
static u32 g_ct[WMAX_BLOCKS];
static u32 g_cache[2048];
static u32 g_pal[256];

/* Decode one entropy-coded image.  level0 selects the ARGB image, which may
   carry meta prefix codes and transforms; sub-images are always plain. */
static int decode_image(BR *b, int w, int h, u32 *dst, int level0)
{
    if (b->err || w <= 0 || h <= 0)
        return 0;
    i64 np = (i64)w * h;
    if (np > 16 * 1024 * 1024)
        return 0;

    int cache_bits = 0;
    if (br_bit(b)) {
        cache_bits = (int)br_bits(b, 4);
        if (cache_bits < 1 || cache_bits > 11)
            return 0;
    }
    int cache_size = cache_bits ? (1 << cache_bits) : 0;
    int green_n = 256 + 24 + cache_size;

    int ngroups = 1;
    int meta_bits = 0, meta_w = 0, meta = 0;
    if (level0 && br_bit(b)) {
        meta_bits = (int)br_bits(b, 3) + 2;
        meta_w = (w + (1 << meta_bits) - 1) >> meta_bits;
        int meta_h = (h + (1 << meta_bits) - 1) >> meta_bits;
        if ((i64)meta_w * meta_h > WMAX_BLOCKS)
            return 0;
        if (!decode_image(b, meta_w, meta_h, dst, 0))
            return 0;
        int maxg = 0;
        i64 mn = (i64)meta_w * meta_h;
        for (i64 i = 0; i < mn; i++) {
            int g = (int)((dst[i] >> 8) & 0xffff);
            g_meta[i] = (u16)g;
            if (g > maxg)
                maxg = g;
        }
        ngroups = maxg + 1;
        if (ngroups > WMAX_GROUPS)
            return 0;
        meta = 1;
    }
    if (b->err)
        return 0;

    for (int g = 0; g < ngroups; g++) {
        if (!read_huff(b, green_n, g_lg[g])) return 0;
        if (!read_huff(b, 256, g_lr[g])) return 0;
        if (!read_huff(b, 256, g_lb[g])) return 0;
        if (!read_huff(b, 256, g_la[g])) return 0;
        if (!read_huff(b, 40, g_ld[g])) return 0;
    }

    int cur = -1;
    i64 pos = 0;
    while (pos < np) {
        int g = 0;
        if (meta) {
            int x = (int)(pos % w), y = (int)(pos / w);
            g = g_meta[(y >> meta_bits) * meta_w + (x >> meta_bits)];
            if (g >= ngroups)
                return 0;
        }
        if (g != cur) {
            huff_build(&g_hg, g_lg[g], green_n, hsym_g);
            huff_build(&g_hr, g_lr[g], 256, hsym_r);
            huff_build(&g_hb, g_lb[g], 256, hsym_b);
            huff_build(&g_ha, g_la[g], 256, hsym_a);
            huff_build(&g_hd, g_ld[g], 40, hsym_d);
            cur = g;
        }

        int s = huff_code(b, &g_hg);
        if (b->err)
            return 0;
        if (s < 256) {
            int r = huff_code(b, &g_hr);
            int bl = huff_code(b, &g_hb);
            int al = huff_code(b, &g_ha);
            if (b->err)
                return 0;
            u32 color = pack((u32)r, (u32)s, (u32)bl, (u32)al);
            dst[pos] = color;
            if (cache_size) {
                u32 key = (0x1e35a7bdu * color) >> (32 - cache_bits);
                g_cache[key] = color;
            }
            pos++;
        } else if (s < 280) {
            int len = prefix_val(b, s - 256);
            int dcode = huff_code(b, &g_hd);
            int dc = prefix_val(b, dcode);
            i64 dist;
            if (b->err)
                return 0;
            if (dc <= 120) {
                int xi = dist_map[(dc - 1) * 2];
                int yi = dist_map[(dc - 1) * 2 + 1];
                dist = (i64)xi + (i64)yi * w;
                if (dist < 1)
                    dist = 1;
            } else {
                dist = dc - 120;
            }
            if (dist <= 0 || dist > pos || pos + len > np)
                return 0;
            for (int k = 0; k < len; k++) {
                u32 color = dst[pos - dist];
                dst[pos] = color;
                if (cache_size) {
                    u32 key = (0x1e35a7bdu * color) >> (32 - cache_bits);
                    g_cache[key] = color;
                }
                pos++;
            }
        } else {
            int idx = s - 280;
            if (!cache_size || idx >= cache_size)
                return 0;
            dst[pos] = g_cache[idx];
            pos++;
        }
    }
    if (b->err) return 0;
    return 1;
}

/* Inverse transforms ------------------------------------------------------ */

static u32 avg2(u32 a, u32 b)
{
    u32 r = (((a >> 16) & 255) + ((b >> 16) & 255)) >> 1;
    u32 g = (((a >> 8) & 255) + ((b >> 8) & 255)) >> 1;
    u32 bl = ((a & 255) + (b & 255)) >> 1;
    u32 al = (((a >> 24) & 255) + ((b >> 24) & 255)) >> 1;
    return pack(r, g, bl, al);
}

static int clamp255(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return v;
}

static u32 select_pred(u32 l, u32 t, u32 tl)
{
    int pa = (int)((l >> 24) & 255) + (int)((t >> 24) & 255) -
             (int)((tl >> 24) & 255);
    int pr = (int)((l >> 16) & 255) + (int)((t >> 16) & 255) -
             (int)((tl >> 16) & 255);
    int pg = (int)((l >> 8) & 255) + (int)((t >> 8) & 255) -
             (int)((tl >> 8) & 255);
    int pb = (int)(l & 255) + (int)(t & 255) - (int)(tl & 255);
    int pl = (pa - (int)((l >> 24) & 255) < 0 ? -pa + (int)((l >> 24) & 255)
                                              : pa - (int)((l >> 24) & 255));
    int pt = (pa - (int)((t >> 24) & 255) < 0 ? -pa + (int)((t >> 24) & 255)
                                              : pa - (int)((t >> 24) & 255));
    pl += (pr - (int)((l >> 16) & 255) < 0 ? -pr + (int)((l >> 16) & 255)
                                           : pr - (int)((l >> 16) & 255));
    pt += (pr - (int)((t >> 16) & 255) < 0 ? -pr + (int)((t >> 16) & 255)
                                           : pr - (int)((t >> 16) & 255));
    pl += (pg - (int)((l >> 8) & 255) < 0 ? -pg + (int)((l >> 8) & 255)
                                          : pg - (int)((l >> 8) & 255));
    pt += (pg - (int)((t >> 8) & 255) < 0 ? -pg + (int)((t >> 8) & 255)
                                          : pg - (int)((t >> 8) & 255));
    pl += (pb - (int)(l & 255) < 0 ? -pb + (int)(l & 255)
                                    : pb - (int)(l & 255));
    pt += (pb - (int)(t & 255) < 0 ? -pb + (int)(t & 255)
                                    : pb - (int)(t & 255));
    return pl < pt ? l : t;
}

static u32 clamp_add(u32 a, u32 b, u32 c)
{
    u32 r = (u32)clamp255((int)((a >> 16) & 255) + (int)((b >> 16) & 255) -
                          (int)((c >> 16) & 255));
    u32 g = (u32)clamp255((int)((a >> 8) & 255) + (int)((b >> 8) & 255) -
                          (int)((c >> 8) & 255));
    u32 bl = (u32)clamp255((int)(a & 255) + (int)(b & 255) - (int)(c & 255));
    u32 al = (u32)clamp255((int)((a >> 24) & 255) + (int)((b >> 24) & 255) -
                           (int)((c >> 24) & 255));
    return pack(r, g, bl, al);
}

static u32 clamp_add_half(u32 a, u32 b)
{
    u32 r = (u32)clamp255((int)((a >> 16) & 255) +
                          (((int)((a >> 16) & 255) -
                            (int)((b >> 16) & 255)) / 2));
    u32 g = (u32)clamp255((int)((a >> 8) & 255) +
                          (((int)((a >> 8) & 255) -
                            (int)((b >> 8) & 255)) / 2));
    u32 bl = (u32)clamp255((int)(a & 255) +
                           (((int)(a & 255) - (int)(b & 255)) / 2));
    u32 al = (u32)clamp255((int)((a >> 24) & 255) +
                           (((int)((a >> 24) & 255) -
                             (int)((b >> 24) & 255)) / 2));
    return pack(r, g, bl, al);
}

static u32 predict(int mode, u32 l, u32 t, u32 tl, u32 tr)
{
    switch (mode) {
    case 0: return 0xff000000u;
    case 1: return l;
    case 2: return t;
    case 3: return tr;
    case 4: return tl;
    case 5: return avg2(avg2(l, tr), t);
    case 6: return avg2(l, tl);
    case 7: return avg2(l, t);
    case 8: return avg2(tl, t);
    case 9: return avg2(t, tr);
    case 10: return avg2(avg2(l, tl), avg2(t, tr));
    case 11: return select_pred(l, t, tl);
    case 12: return clamp_add(l, t, tl);
    case 13: return clamp_add_half(avg2(l, t), tl);
    default: return l;
    }
}

static u32 add_residual(u32 res, u32 pred)
{
    u32 r = (((res >> 16) & 255) + ((pred >> 16) & 255)) & 255;
    u32 g = (((res >> 8) & 255) + ((pred >> 8) & 255)) & 255;
    u32 b = ((res & 255) + (pred & 255)) & 255;
    u32 a = (((res >> 24) & 255) + ((pred >> 24) & 255)) & 255;
    return pack(r, g, b, a);
}

static void apply_predictor(u32 *img, int w, int h, int bits, int tw,
                            const u8 *modes)
{
    for (int y = 0; y < h; y++) {
        u32 *row = img + (i64)y * w;
        for (int x = 0; x < w; x++) {
            u32 pred;
            if (x == 0 && y == 0) {
                pred = 0xff000000u;
            } else if (y == 0) {
                pred = row[x - 1];
            } else if (x == 0) {
                pred = img[(i64)(y - 1) * w];
            } else {
                int mode = modes[(y >> bits) * tw + (x >> bits)];
                u32 l = row[x - 1];
                u32 t = img[(i64)(y - 1) * w + x];
                u32 tl = img[(i64)(y - 1) * w + x - 1];
                u32 tr = (x == w - 1) ? row[0]
                                      : img[(i64)(y - 1) * w + x + 1];
                pred = predict(mode, l, t, tl, tr);
            }
            row[x] = add_residual(row[x], pred);
        }
    }
}

static int ctdelta(int t, int c)
{
    int ts = (t & 0x80) ? t - 256 : t;
    int cs = (c & 0x80) ? c - 256 : c;
    return (ts * cs) >> 5;
}

static void apply_color(u32 *img, int w, int h, int bits, int tw,
                        const u32 *cte)
{
    for (int y = 0; y < h; y++) {
        u32 *row = img + (i64)y * w;
        for (int x = 0; x < w; x++) {
            u32 e = cte[(y >> bits) * tw + (x >> bits)];
            int g2r = (int)(e & 255);
            int g2b = (int)((e >> 8) & 255);
            int r2b = (int)((e >> 16) & 255);
            u32 px = row[x];
            int green = (int)((px >> 8) & 255);
            int red = (int)((px >> 16) & 255);
            int blue = (int)(px & 255);
            int tred = red + ctdelta(g2r, green);
            int tblue = blue + ctdelta(g2b, green) +
                        ctdelta(r2b, tred & 255);
            row[x] = (px & 0xff00ff00u) |
                     ((u32)(tred & 255) << 16) | (u32)(tblue & 255);
        }
    }
}

static void apply_sub_green(u32 *img, int w, int h)
{
    i64 n = (i64)w * h;
    for (i64 i = 0; i < n; i++) {
        u32 px = img[i];
        u32 g = (px >> 8) & 255;
        u32 r = (((px >> 16) & 255) + g) & 255;
        u32 b = ((px & 255) + g) & 255;
        img[i] = (px & 0xff00ff00u) | (r << 16) | b;
    }
}

static void expand_index(u32 *img, int cw, int h, int fw, int width_bits,
                         int pal_n)
{
    int ks = 1 << width_bits;
    int bits = 8 >> width_bits;
    for (int y = h - 1; y >= 0; y--) {
        const u32 *srow = img + (i64)y * cw;
        u32 *drow = img + (i64)y * fw;
        for (int x = cw - 1; x >= 0; x--) {
            int g = (int)((srow[x] >> 8) & 255);
            for (int j = ks - 1; j >= 0; j--) {
                int fx = x * ks + j;
                if (fx >= fw)
                    continue;
                int idx = (g >> (j * bits)) & ((1 << bits) - 1);
                drow[fx] = idx < pal_n ? g_pal[idx] : 0;
            }
        }
    }
}

typedef struct {
    int pred, pred_bits, pred_tw;
    int ct, ct_bits, ct_tw;
    int sub;
    int idx, idx_bits, idx_n, idx_xw;
} Tr;

typedef struct {
    Tr tr;
    int order[4];
    int ntr;
} Xf;

/* Reads the transform list that opens a VP8L image stream.  Both plain VP8L
   files and the payload of an ALPH chunk start with one: the bitstream itself
   is identical, only the five header bytes differ. */
static int read_xf(BR *b, int w, int h, u32 *out, Xf *x, int *curw)
{
    memset(x, 0, sizeof(*x));
    *curw = w;

        while (br_bit(b)) {
            int type = (int)br_bits(b, 2);
            if (x->ntr >= 4)
                return 0;
            if (type == 0) {
                if (x->tr.pred)
                    return 0;
                int bits = (int)br_bits(b, 3) + 2;
                int tw = ((*curw) + (1 << bits) - 1) >> bits;
                int th = (h + (1 << bits) - 1) >> bits;
                if ((i64)tw * th > WMAX_BLOCKS)
                    return 0;
                if (!decode_image(b, tw, th, out, 0))
                    return 0;
                for (i64 i = 0; i < (i64)tw * th; i++)
                    g_pred[i] = (u8)((out[i] >> 8) & 255);
                x->tr.pred = 1;
                x->tr.pred_bits = bits;
                x->tr.pred_tw = tw;
                x->order[x->ntr++] = 0;
            } else if (type == 1) {
                if (x->tr.ct)
                    return 0;
                int bits = (int)br_bits(b, 3) + 2;
                int tw = ((*curw) + (1 << bits) - 1) >> bits;
                int th = (h + (1 << bits) - 1) >> bits;
                if ((i64)tw * th > WMAX_BLOCKS)
                    return 0;
                if (!decode_image(b, tw, th, out, 0))
                    return 0;
                for (i64 i = 0; i < (i64)tw * th; i++)
                    g_ct[i] = out[i] & 0x00ffffffu;
                x->tr.ct = 1;
                x->tr.ct_bits = bits;
                x->tr.ct_tw = tw;
                x->order[x->ntr++] = 1;
            } else if (type == 2) {
                if (x->tr.sub)
                    return 0;
                x->tr.sub = 1;
                x->order[x->ntr++] = 2;
            } else {
                if (x->tr.idx)
                    return 0;
                int pn = (int)br_bits(b, 8) + 1;
                if (!decode_image(b, pn, 1, out, 0))
                    return 0;
                u32 ar = 0, ag = 0, ab = 0, aa = 0;
                for (int i = 0; i < pn; i++) {
                    u32 v = out[i];
                    ar += (v >> 16) & 255;
                    ag += (v >> 8) & 255;
                    ab += v & 255;
                    aa += (v >> 24) & 255;
                    g_pal[i] = pack(ar & 255, ag & 255, ab & 255, aa & 255);
                }
                x->tr.idx = 1;
                x->tr.idx_n = pn;
                x->tr.idx_bits = pn <= 2 ? 3 : pn <= 4 ? 2 : pn <= 16 ? 1 : 0;
                x->tr.idx_xw = (*curw);
                (*curw) = ((*curw) + (1 << x->tr.idx_bits) - 1) >>
                          x->tr.idx_bits;
                x->order[x->ntr++] = 3;
            }
            if (b->err)
                return 0;
        }

    return b->err ? 0 : 1;
}

/* Undoes the transforms, innermost first. */
static void apply_xf(u32 *out, int h, Xf *x, int *curw)
{
    for (int i = x->ntr - 1; i >= 0; i--) {
        switch (x->order[i]) {
        case 0:
            apply_predictor(out, *curw, h, x->tr.pred_bits, x->tr.pred_tw,
                            g_pred);
            break;
        case 1:
            apply_color(out, *curw, h, x->tr.ct_bits, x->tr.ct_tw, g_ct);
            break;
        case 2:
            apply_sub_green(out, *curw, h);
            break;
        default:
            expand_index(out, *curw, h, x->tr.idx_xw, x->tr.idx_bits,
                         x->tr.idx_n);
            *curw = x->tr.idx_xw;
            break;
        }
    }
}

static int vp8l_decode(const u8 *d, int n, u32 *out, int maxpx, Img *img)
{
    if (n < 5 || d[0] != 0x2f)
        return 0;
    BR b;
    b.d = d;
    b.len = n;
    b.pos = 8;
    b.err = 0;

    int w = (int)br_bits(&b, 14) + 1;
    int h = (int)br_bits(&b, 14) + 1;
    (void)br_bits(&b, 1);
    int ver = (int)br_bits(&b, 3);
    if (b.err || ver != 0)
        return 0;
    if (w > 16384 || h > 16384)
        return 0;
    if ((i64)w * h > (i64)maxpx)
        return 0;

    Xf x;
    int curw;

    if (!read_xf(&b, w, h, out, &x, &curw))
        return 0;

    if ((i64)curw * h > (i64)maxpx)
        return 0;
    if (!decode_image(&b, curw, h, out, 1))
        return 0;
    if (b.err)
        return 0;

    apply_xf(out, h, &x, &curw);

    img->w = w;
    img->h = h;
    img->px = out;
    return 1;
}

/* Container --------------------------------------------------------------- */

int webp_decode(const u8 *data, int len, u32 *out, int maxpx, Img *img)
{
    if (len < 20 || memcmp(data, "RIFF", 4) != 0 ||
        memcmp(data + 8, "WEBP", 4) != 0)
        return 0;

    int pos = 12;
    int lp = -1, ln = 0;
    int yp = -1, yn = 0;
    int ap = -1, an = 0;

    while (pos + 8 <= len) {
        const u8 *id = data + pos;
        u32 sz = le32(data + pos + 4);
        int off = pos + 8;
        if (sz > (u32)(len - off))
            sz = (u32)(len - off);
        if (memcmp(id, "VP8L", 4) == 0) {
            lp = off;
            ln = (int)sz;
        } else if (memcmp(id, "VP8 ", 4) == 0) {
            yp = off;
            yn = (int)sz;
        } else if (memcmp(id, "ALPH", 4) == 0) {
            ap = off;
            an = (int)sz;
        } else if (memcmp(id, "ANMF", 4) == 0 && sz > 16) {
            /* First frame of an animation: its sub-chunks start after a
               16-byte frame header. */
            int p2 = off + 16;
            int end = off + (int)sz;
            while (p2 + 8 <= end) {
                const u8 *id2 = data + p2;
                u32 sz2 = le32(data + p2 + 4);
                int off2 = p2 + 8;
                if (sz2 > (u32)(end - off2))
                    sz2 = (u32)(end - off2);
                if (memcmp(id2, "VP8L", 4) == 0 && lp < 0) {
                    lp = off2;
                    ln = (int)sz2;
                } else if (memcmp(id2, "VP8 ", 4) == 0 && yp < 0) {
                    yp = off2;
                    yn = (int)sz2;
                } else if (memcmp(id2, "ALPH", 4) == 0 && ap < 0) {
                    ap = off2;
                    an = (int)sz2;
                }
                p2 = off2 + (int)sz2 + ((int)sz2 & 1);
            }
        }
        pos = off + (int)sz + ((int)sz & 1);
    }

    if (lp >= 0 && ln > 0)
        return vp8l_decode(data + lp, ln, out, maxpx, img);
    if (yp >= 0 && yn > 0)
        return vp8_decode(data + yp, yn, out, maxpx, img,
                          ap >= 0 ? data + ap : 0, an);
    return 0;
}

/* Alpha plane ------------------------------------------------------------- */

/* The ALPH chunk of a lossy image carries the alpha samples as a VP8L
   bitstream without the RIFF and picture headers: the dimensions come from
   the frame and the samples sit in the green channel. */
int webp_alpha_decode(const u8 *a, int alen, u32 *scratch, int w, int h,
                      u8 *dst)
{
    BR b;

    if (!a || alen < 2 || w < 1 || h < 1 || w > 16384 || h > 16384)
        return 0;
    b.d = a + 1;
    b.len = alen - 1;
    b.pos = 0;
    b.err = 0;

    Xf x;
    int curw;

    if (!read_xf(&b, w, h, scratch, &x, &curw))
        return 0;
    if ((i64)curw * h > (i64)w * h + 4096)
        return 0;
    if (!decode_image(&b, curw, h, scratch, 1) || b.err)
        return 0;
    apply_xf(scratch, h, &x, &curw);
    if (curw != w)
        return 0;
    for (int i = 0; i < w * h; i++)
        dst[i] = (u8)(scratch[i] >> 8);
    return 1;
}
