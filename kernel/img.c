/* Image decoders for the browser.

   PNG, GIF (first frame), BMP and baseline JPEG, all producing packed
   0xAARRGGBB pixels in a caller-owned scratch buffer.  Every decoder is
   written against a fixed limit and validates each length before it is used:
   the input is whatever a web server sent, so nothing here may trust it. */

#include "img.h"
#include "inflate.h"
#include "svg.h"
#include "webp.h"
#include "string.h"

/* Compressed input and the unfiltered PNG rows.  One decode runs at a time,
   so the two work areas are shared between decoders. */
#define PNG_IN_MAX   (640 * 1024)
#define PNG_RAW_MAX  (800 * 1024)

static u8 png_in[PNG_IN_MAX];
static u8 png_raw[PNG_RAW_MAX];

static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static u32 le32(const u8 *p)
{
    return ((u32)p[3] << 24) | ((u32)p[2] << 16) | ((u32)p[1] << 8) | p[0];
}

static u16 le16(const u8 *p)
{
    return (u16)(p[0] | (p[1] << 8));
}

static u32 pack(u32 r, u32 g, u32 b, u32 a)
{
    return (a << 24) | (r << 16) | (g << 8) | b;
}

int img_format(const u8 *d, int n)
{
    static const u8 png_sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    if (n >= 8 && memcmp(d, png_sig, 8) == 0)
        return IMG_FORMAT_PNG;
    if (n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0))
        return IMG_FORMAT_GIF;
    if (n >= 2 && d[0] == 'B' && d[1] == 'M')
        return IMG_FORMAT_BMP;
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF)
        return IMG_FORMAT_JPEG;
    if (n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
        return IMG_FORMAT_WEBP;
    if (svg_detect(d, n))
        return IMG_FORMAT_SVG;
    return IMG_FORMAT_NONE;
}

/* ------------------------------------------------------------------------- */
/*  PNG                                                                       */
/* ------------------------------------------------------------------------- */
static int paeth(int a, int b, int c)
{
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static int png_decode(const u8 *d, int n, u32 *out, int maxpx, Img *img)
{
    if (n < 8 || img_format(d, n) != IMG_FORMAT_PNG)
        return 0;

    int pos = 8;
    u32 w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    const u8 *plte = 0;
    int plte_len = 0;
    const u8 *trns = 0;
    int trns_len = 0;
    int idat_len = 0;
    int seen_ihdr = 0;

    while (pos + 8 <= n) {
        u32 clen = be32(d + pos);
        const u8 *type = d + pos + 4;
        const u8 *data = d + pos + 8;
        if (clen > (u32)(n - pos - 8))
            return 0;
        pos += 8 + (int)clen + 4;

        if (memcmp(type, "IHDR", 4) == 0) {
            if (clen < 13) return 0;
            w = be32(data);
            h = be32(data + 4);
            depth = data[8];
            ctype = data[9];
            interlace = data[12];
            seen_ihdr = 1;
        } else if (memcmp(type, "PLTE", 4) == 0) {
            plte = data;
            plte_len = (int)clen;
        } else if (memcmp(type, "tRNS", 4) == 0) {
            trns = data;
            trns_len = (int)clen;
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (idat_len + (int)clen > PNG_IN_MAX)
                return 0;
            memcpy(png_in + idat_len, data, clen);
            idat_len += (int)clen;
        } else if (memcmp(type, "IEND", 4) == 0) {
            break;
        }
    }
    if (!seen_ihdr || w == 0 || h == 0 || w > 8192 || h > 8192)
        return 0;
    if ((u64)w * h > (u64)maxpx || interlace != 0)
        return 0;

    int channels;
    switch (ctype) {
    case 0: channels = 1; break;          /* gray */
    case 2: channels = 3; break;          /* rgb */
    case 3: channels = 1; break;          /* palette */
    case 4: channels = 2; break;          /* gray + alpha */
    case 6: channels = 4; break;          /* rgba */
    default: return 0;
    }
    if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16)
        return 0;
    if (ctype == 3 && depth > 8)
        return 0;
    if (ctype != 0 && ctype != 3 && depth < 8)
        return 0;
    if (ctype == 3 && !plte)
        return 0;

    int bits_pp = channels * depth;
    int stride = (int)(((u64)w * (u32)bits_pp + 7) / 8);
    u64 need = (u64)h * (u64)(stride + 1);
    if (need > PNG_RAW_MAX || idat_len <= 0)
        return 0;

    int raw = inflate_zlib(png_in, idat_len, png_raw, (int)need);
    if (raw < (int)need)
        return 0;

    int bpp = bits_pp >= 8 ? bits_pp / 8 : 1;
    for (u32 y = 0; y < h; y++) {
        u8 *row = png_raw + y * (u32)(stride + 1);
        int filter = row[0];
        u8 *cur = row + 1;
        u8 *prev = y ? (png_raw + (y - 1) * (u32)(stride + 1) + 1) : 0;
        for (int i = 0; i < stride; i++) {
            int a = i >= bpp ? cur[i - bpp] : 0;
            int b = prev ? prev[i] : 0;
            int c = (prev && i >= bpp) ? prev[i - bpp] : 0;
            int v = cur[i];
            switch (filter) {
            case 0: break;
            case 1: v += a; break;
            case 2: v += b; break;
            case 3: v += (a + b) >> 1; break;
            case 4: v += paeth(a, b, c); break;
            default: return 0;
            }
            cur[i] = (u8)v;
        }
    }

    for (u32 y = 0; y < h; y++) {
        const u8 *row = png_raw + y * (u32)(stride + 1) + 1;
        u32 *dst = out + y * w;
        for (u32 x = 0; x < w; x++) {
            u32 r, g, b, a = 255;
            if (ctype == 3) {
                int idx;
                if (depth == 8) {
                    idx = row[x];
                } else {
                    int per = 8 / depth;
                    int byte = row[x / (u32)per];
                    int shift = 8 - depth * ((int)(x % (u32)per) + 1);
                    idx = (byte >> shift) & ((1 << depth) - 1);
                }
                if (idx * 3 + 2 >= plte_len) { r = g = b = 0; }
                else { r = plte[idx * 3]; g = plte[idx * 3 + 1]; b = plte[idx * 3 + 2]; }
                if (trns && idx < trns_len)
                    a = trns[idx];
            } else if (ctype == 0 || ctype == 4) {
                int step = depth == 16 ? 2 : 1;
                const u8 *p = row + x * (u32)(channels * step);
                if (depth == 16)
                    r = p[0];
                else if (depth == 8)
                    r = p[0];
                else {
                    int per = 8 / depth;
                    int byte = row[x / (u32)per];
                    int shift = 8 - depth * ((int)(x % (u32)per) + 1);
                    int v = (byte >> shift) & ((1 << depth) - 1);
                    r = (u32)(v * 255 / ((1 << depth) - 1));
                }
                g = b = r;
                if (ctype == 4)
                    a = depth == 16 ? p[2] : p[1];
            } else {
                int step = depth == 16 ? 2 : 1;
                const u8 *p = row + x * (u32)(channels * step);
                r = p[0];
                g = p[step];
                b = p[2 * step];
                if (ctype == 6)
                    a = p[3 * step];
            }
            dst[x] = pack(r, g, b, a);
        }
    }

    img->w = (int)w;
    img->h = (int)h;
    img->px = out;
    return 1;
}

/* ------------------------------------------------------------------------- */
/*  GIF                                                                       */
/* ------------------------------------------------------------------------- */
static u16 gif_prefix[4096];
static u8  gif_suffix[4096];

static int gif_decode(const u8 *d, int n, u32 *out, int maxpx, Img *img)
{
    if (n < 13)
        return 0;
    int w = le16(d + 6), h = le16(d + 8);
    int flags = d[10];
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192)
        return 0;
    if ((u64)w * h > (u64)maxpx)
        return 0;
    memset(out, 0, (size_t)w * (size_t)h * 4);

    int pos = 13;
    u8 gct[256 * 3];
    int gct_n = 0;
    if (flags & 0x80) {
        gct_n = 2 << (flags & 7);
        if (pos + gct_n * 3 > n)
            return 0;
        memcpy(gct, d + pos, (size_t)(gct_n * 3));
        pos += gct_n * 3;
    }

    int transparent = -1;
    while (pos < n) {
        int block = d[pos++];
        if (block == 0x3B)                  /* trailer */
            break;
        if (block == 0x21) {                /* extension */
            if (pos >= n) return 0;
            int label = d[pos++];
            if (label == 0xF9 && pos + 1 < n) {
                int size = d[pos];
                if (size >= 4 && pos + 1 + size <= n && (d[pos + 1] & 1))
                    transparent = d[pos + 4];
            }
            while (pos < n) {               /* skip sub-blocks */
                int len = d[pos++];
                if (len == 0) break;
                pos += len;
            }
            continue;
        }
        if (block != 0x2C)                  /* not an image descriptor */
            return 0;
        if (pos + 9 > n)
            return 0;
        int ix = le16(d + pos), iy = le16(d + pos + 2);
        int iw = le16(d + pos + 4), ih = le16(d + pos + 6);
        int iflags = d[pos + 8];
        pos += 9;
        const u8 *ct = gct;
        int ct_n = gct_n;
        u8 lct[256 * 3];
        if (iflags & 0x80) {
            ct_n = 2 << (iflags & 7);
            if (pos + ct_n * 3 > n)
                return 0;
            memcpy(lct, d + pos, (size_t)(ct_n * 3));
            ct = lct;
            pos += ct_n * 3;
        }
        if (iw <= 0 || ih <= 0 || ix + iw > w || iy + ih > h || !ct_n)
            return 0;
        if (pos >= n)
            return 0;
        int min_code = d[pos++];
        if (min_code < 2 || min_code > 11)
            return 0;

        /* The LZW stream is read straight out of the sub-block chain: a
           single frame can carry far more compressed data than any fixed
           buffer would hold. */
        int bp = pos;
        int bleft = 0;
        u32 bitbuf = 0;
        int bitcnt = 0;
        int done = 0;

        int clear = 1 << min_code;
        int eoi = clear + 1;
        int size = min_code + 1;
        int next = eoi + 1;
        int prev = -1;
        int x = 0, y = 0;
        int interlace = (iflags & 0x40) != 0;
        static const int pass_start[4] = { 0, 4, 2, 1 };
        static const int pass_step[4] = { 8, 8, 4, 2 };
        int pass = 0;
        static u16 stack[4096];

        for (int i = 0; i < clear; i++) {
            gif_prefix[i] = 0;
            gif_suffix[i] = (u8)i;
        }

        while (!done) {
            while (bitcnt < size) {
                if (bleft == 0) {
                    if (bp >= n) { done = 1; break; }
                    bleft = d[bp++];
                    if (bleft == 0) { done = 1; break; }
                }
                bitbuf |= (u32)d[bp++] << bitcnt;
                bitcnt += 8;
                bleft--;
            }
            if (done || bitcnt < size)
                break;

            int code = (int)(bitbuf & ((1u << size) - 1));
            bitbuf >>= size;
            bitcnt -= size;

            if (code == clear) {
                size = min_code + 1;
                next = eoi + 1;
                prev = -1;
                continue;
            }
            if (code == eoi)
                break;
            if (code > next)
                return 0;

            int first;
            int cur = code;
            int added = -1;
            if (prev < 0) {
                if (code >= clear)
                    return 0;
                added = -1;
                cur = code;
            } else if (code == next) {
                /* "one past the table": prev's string plus its own first
                   character. */
                cur = prev;
                added = first;
            }
            int sn = 0;
            int t = cur;
            while (t >= clear) {
                if (sn >= 4095)
                    return 0;
                stack[sn++] = gif_suffix[t];
                t = gif_prefix[t];
            }
            if (sn >= 4095)
                return 0;
            stack[sn++] = (u16)t;
            first = t;

            while (sn > 0) {
                int idx = stack[--sn];
                u32 r = 0, g = 0, b2 = 0, a = 255;
                if (ct_n && idx * 3 + 2 < ct_n * 3) {
                    r = ct[idx * 3];
                    g = ct[idx * 3 + 1];
                    b2 = ct[idx * 3 + 2];
                }
                if (idx == transparent) a = 0;
                if (x < iw && y < ih)
                    out[(iy + y) * w + ix + x] = pack(r, g, b2, a);
                x++;
                if (x >= iw) {
                    x = 0;
                    if (interlace) {
                        y += pass_step[pass];
                        while (y >= ih && pass < 3) {
                            pass++;
                            y = pass_start[pass];
                        }
                    } else {
                        y++;
                    }
                }
            }
            if (added >= 0) {
                int idx = added;
                u32 r = 0, g = 0, b2 = 0, a = 255;
                if (ct_n && idx * 3 + 2 < ct_n * 3) {
                    r = ct[idx * 3];
                    g = ct[idx * 3 + 1];
                    b2 = ct[idx * 3 + 2];
                }
                if (idx == transparent) a = 0;
                if (x < iw && y < ih)
                    out[(iy + y) * w + ix + x] = pack(r, g, b2, a);
                x++;
                if (x >= iw) {
                    x = 0;
                    if (interlace) {
                        y += pass_step[pass];
                        while (y >= ih && pass < 3) {
                            pass++;
                            y = pass_start[pass];
                        }
                    } else {
                        y++;
                    }
                }
            }

            if (prev >= 0 && next < 4096) {
                gif_prefix[next] = (u16)prev;
                gif_suffix[next] = (u8)first;
                next++;
                if (next == (1 << size) && size < 12)
                    size++;
            }
            prev = code;
            if (y >= ih)
                break;
        }

        img->w = w;
        img->h = h;
        img->px = out;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  BMP                                                                       */
/* ------------------------------------------------------------------------- */
static int bmp_decode(const u8 *d, int n, u32 *out, int maxpx, Img *img)
{
    if (n < 26 || d[0] != 'B' || d[1] != 'M')
        return 0;
    u32 off = le32(d + 10);
    u32 hdr = le32(d + 14);
    if (hdr < 12 || (int)hdr + 14 > n)
        return 0;

    int w, h, bpp, compression = 0;
    u32 palette_off;
    int palette_n = 0;
    if (hdr == 12) {
        w = (int)le16(d + 18);
        h = (int)le16(d + 20);
        bpp = le16(d + 24);
        palette_off = 26;
    } else {
        w = (int)le32(d + 18);
        h = (int)le32(d + 22);
        bpp = (int)le16(d + 28);
        compression = (int)le32(d + 30);
        u32 colors = le32(d + 46);
        palette_off = 14 + hdr;
        if (bpp <= 8)
            palette_n = colors ? (int)colors : (1 << bpp);
    }
    if (w <= 0 || h == 0 || w > 8192 || h > 8192 || h < -8192)
        return 0;
    if ((u64)w * (u64)(h < 0 ? -h : h) > (u64)maxpx)
        return 0;
    if (compression != 0)
        return 0;
    if (bpp != 8 && bpp != 24 && bpp != 32)
        return 0;

    int flip = h > 0;
    if (h < 0) h = -h;
    int stride = ((w * bpp + 31) / 32) * 4;
    if (off > (u32)n || (u64)off + (u64)stride * (u64)h > (u64)n)
        return 0;
    if (palette_n && (int)palette_off + palette_n * 4 > n)
        return 0;

    for (int y = 0; y < h; y++) {
        const u8 *row = d + off + (u32)(flip ? (h - 1 - y) : y) * (u32)stride;
        u32 *dst = out + y * w;
        for (int x = 0; x < w; x++) {
            u32 r, g, b, a = 255;
            if (bpp == 8) {
                int idx = row[x];
                if (idx >= palette_n) { r = g = b = 0; }
                else {
                    const u8 *pe = d + palette_off + (u32)idx * 4;
                    b = pe[0]; g = pe[1]; r = pe[2];
                }
            } else if (bpp == 24) {
                const u8 *p = row + x * 3;
                b = p[0]; g = p[1]; r = p[2];
            } else {
                const u8 *p = row + x * 4;
                b = p[0]; g = p[1]; r = p[2];
                a = p[3] ? p[3] : 255;
            }
            dst[x] = pack(r, g, b, a);
        }
    }
    img->w = w;
    img->h = h;
    img->px = out;
    return 1;
}

/* ------------------------------------------------------------------------- */
/*  JPEG (baseline sequential, Huffman, 8-bit)                                */
/* ------------------------------------------------------------------------- */
typedef struct {
    const u8 *d;
    int n;
    int pos;

    int qt[4][64];
    u8 dc_lens[4][17], dc_vals[4][256];
    u8 ac_lens[4][17], ac_vals[4][256];
    int dc_ok[4], ac_ok[4];

    int W, H, ncomp;
    int id[4], hs[4], vs[4], tq[4], td[4], ta[4];
    int pred[4];
    int hmax, vmax;
    int mcux, mcuy;
    int restart, rst_left;

    u32 bb;
    int bc;
    int eof;

    u32 *out;
} Jpg;

/* 0.5 * C(u) * cos((2x+1)u pi/16), Q12. */
static const int idct_tab[8][8] = {
    {  1448,  2009,  1892,  1703,  1448,  1138,   784,   400 },
    {  1448,  1703,   784,  -400, -1448, -2009, -1892, -1138 },
    {  1448,  1138,  -784, -2009, -1448,   400,  1892,  1703 },
    {  1448,   400, -1892, -1138,  1448,  1703,  -784, -2009 },
    {  1448,  -400, -1892,  1138,  1448, -1703,  -784,  2009 },
    {  1448, -1138,  -784,  2009, -1448,  -400,  1892, -1703 },
    {  1448, -1703,   784,   400, -1448,  2009, -1892,  1138 },
    {  1448, -2009,  1892, -1703,  1448, -1138,   784,  -400 },
};

/* Stream order to natural 8x8 order. */
static const u8 jpg_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static int jpg_byte(Jpg *j)
{
    if (j->pos >= j->n) {
        j->eof = 1;
        return 0;
    }
    int b = j->d[j->pos++];
    if (b == 0xFF) {
        if (j->pos < j->n && j->d[j->pos] == 0x00)
            j->pos++;
        else {
            j->pos--;                   /* a marker: stop the scan */
            j->eof = 1;
            return 0;
        }
    }
    return b;
}

static u32 jpg_bits(Jpg *j, int need)
{
    u32 v;
    while (j->bc < need) {
        j->bb = (j->bb << 8) | (u32)jpg_byte(j);
        j->bc += 8;
    }
    v = (j->bb >> (j->bc - need)) & ((1u << need) - 1u);
    j->bc -= need;
    return v;
}

static int jpg_huff(Jpg *j, const u8 *lens, const u8 *vals)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 16; len++) {
        code = (code << 1) | (int)jpg_bits(j, 1);
        int count = lens[len];
        if (code >= first && code - first < count)
            return vals[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        if (j->eof)
            return 0;
    }
    return 0;
}

static int jpg_extend(int v, int bits)
{
    if (bits == 0)
        return 0;
    if (v < (1 << (bits - 1)))
        v -= (1 << bits) - 1;
    return v;
}

static void jpg_idct(const int *coef, const int *qt, u8 *dst)
{
    int t[64];
    /* Columns first: t[v][x] = sum_u A[x][u] * F[v][u] */
    for (int v = 0; v < 8; v++) {
        const int *row = coef + v * 8;
        const int *q = qt + v * 8;
        for (int x = 0; x < 8; x++) {
            i64 s = 0;
            for (int u = 0; u < 8; u++)
                s += (i64)idct_tab[x][u] * (i64)(row[u] * q[u]);
            t[v * 8 + x] = (int)(s >> 12);
        }
    }
    /* Rows: out[y][x] = sum_v A[y][v] * t[v][x] */
    for (int x = 0; x < 8; x++) {
        for (int y = 0; y < 8; y++) {
            i64 s = 0;
            for (int v = 0; v < 8; v++)
                s += (i64)idct_tab[y][v] * (i64)t[v * 8 + x];
            int p = (int)(s >> 12) + 128;
            if (p < 0) p = 0;
            if (p > 255) p = 255;
            dst[y * 8 + x] = (u8)p;
        }
    }
}

static void jpg_block(Jpg *j, int c, int *coef)
{
    memset(coef, 0, 64 * sizeof(int));
    int t = jpg_huff(j, j->dc_lens[j->td[c]], j->dc_vals[j->td[c]]);
    j->pred[c] += t ? jpg_extend((int)jpg_bits(j, t), t) : 0;
    coef[0] = j->pred[c];
    int k = 1;
    while (k < 64) {
        int rs = jpg_huff(j, j->ac_lens[j->ta[c]], j->ac_vals[j->ta[c]]);
        int run = rs >> 4, size = rs & 15;
        if (size == 0) {
            if (run != 15)
                break;
            k += 16;
            continue;
        }
        k += run;
        if (k > 63)
            break;
        coef[jpg_zigzag[k]] = jpg_extend((int)jpg_bits(j, size), size);
        k++;
    }
}

static void jpg_restart(Jpg *j)
{
    j->bb = 0;
    j->bc = 0;
    j->eof = 0;
    for (int i = 0; i < 4; i++)
        j->pred[i] = 0;
    while (j->pos + 1 < j->n) {
        if (j->d[j->pos] == 0xFF && (j->d[j->pos + 1] & 0xF8) == 0xD0) {
            j->pos += 2;
            return;
        }
        j->pos++;
    }
}

/* Read a 16-bit big-endian length-prefixed segment body. */
static int jpg_seg(Jpg *j, int *len)
{
    if (j->pos + 2 > j->n)
        return 0;
    *len = (j->d[j->pos] << 8) | j->d[j->pos + 1];
    j->pos += 2;
    if (*len < 2 || j->pos + *len - 2 > j->n)
        return 0;
    return 1;
}

static int jpg_decode(const u8 *d, int n, u32 *out, int maxpx, Img *img)
{
    Jpg j;
    memset(&j, 0, sizeof(j));
    j.d = d;
    j.n = n;
    j.out = out;

    int qt_ok[4];
    memset(qt_ok, 0, sizeof(qt_ok));
    int have_frame = 0, have_scan = 0;
    int seen_sof = 0;

    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8)
        return 0;
    j.pos = 2;

    while (j.pos + 1 < j.n && !have_scan) {
        if (j.d[j.pos] != 0xFF) { j.pos++; continue; }
        int m = j.d[j.pos + 1];
        j.pos += 2;
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7))
            continue;
        if (m == 0xD9)
            break;
        if (m == 0xDA) {
            /* Start of scan: the header is parsed after the loop, so step
               back onto the marker and stop here. */
            j.pos -= 2;
            break;
        }

        int len;
        if (!jpg_seg(&j, &len))
            return 0;
        int base = j.pos;
        int end = base + len - 2;

        if (m == 0xDB) {                        /* DQT */
            while (base < end) {
                int pq = j.d[base] >> 4, tq = j.d[base] & 15;
                base++;
                if (tq > 3) return 0;
                /* The table arrives in zigzag order; store it in natural
                   order so it lines up with the de-zigzagged coefficients. */
                for (int i = 0; i < 64; i++) {
                    int v = pq ? ((base + 1 < end) ? ((j.d[base] << 8) | j.d[base + 1]) : 1)
                               : ((base < end) ? j.d[base] : 1);
                    j.qt[tq][jpg_zigzag[i]] = v;
                    base += pq ? 2 : 1;
                }
                qt_ok[tq] = 1;
            }
        } else if (m == 0xC4) {                 /* DHT */
            while (base < end) {
                int tc = j.d[base] >> 4, th = j.d[base] & 15;
                base++;
                if (tc > 1 || th > 3 || base + 16 > end)
                    return 0;
                u8 *lens = tc ? j.ac_lens[th] : j.dc_lens[th];
                u8 *vals = tc ? j.ac_vals[th] : j.dc_vals[th];
                int total = 0;
                lens[0] = 0;
                for (int i = 1; i <= 16; i++) {
                    lens[i] = j.d[base + i - 1];
                    total += lens[i];
                }
                base += 16;
                if (total > 256 || base + total > end)
                    return 0;
                for (int i = 0; i < total; i++)
                    vals[i] = j.d[base + i];
                base += total;
                if (tc) j.ac_ok[th] = 1;
                else j.dc_ok[th] = 1;
            }
        } else if (m == 0xC0 || m == 0xC1) {    /* SOF0 / SOF1 */
            if (len < 8) return 0;
            int prec = j.d[base];
            j.H = (j.d[base + 1] << 8) | j.d[base + 2];
            j.W = (j.d[base + 3] << 8) | j.d[base + 4];
            j.ncomp = j.d[base + 5];
            if (prec != 8 || j.W <= 0 || j.H <= 0 || j.ncomp < 1 || j.ncomp > 4)
                return 0;
            if ((u64)j.W * j.H > (u64)maxpx)
                return 0;
            if (base + 6 + j.ncomp * 3 > end)
                return 0;
            j.hmax = 1;
            j.vmax = 1;
            for (int c = 0; c < j.ncomp; c++) {
                const u8 *p = j.d + base + 6 + c * 3;
                j.id[c] = p[0];
                j.hs[c] = p[1] >> 4;
                j.vs[c] = p[1] & 15;
                j.tq[c] = p[2];
                if (j.hs[c] < 1 || j.hs[c] > 4 || j.vs[c] < 1 || j.vs[c] > 4 ||
                    j.tq[c] > 3)
                    return 0;
                if (j.hs[c] > j.hmax) j.hmax = j.hs[c];
                if (j.vs[c] > j.vmax) j.vmax = j.vs[c];
            }
            have_frame = 1;
            seen_sof = 1;
        } else if (m == 0xDD) {                 /* DRI */
            if (len >= 4)
                j.restart = (j.d[base] << 8) | j.d[base + 1];
        } else if (m == 0xC2) {
            return 0;                           /* progressive: unsupported */
        }
        j.pos = end;
    }

    if (!have_frame || !seen_sof)
        return 0;

    /* Scan header. */
    if (j.pos + 1 < j.n && j.d[j.pos] == 0xFF && j.d[j.pos + 1] == 0xDA) {
        j.pos += 2;
        int len;
        if (!jpg_seg(&j, &len))
            return 0;
        int base = j.pos, end = base + len - 2;
        int ns = j.d[base];
        if (ns < 1 || ns > 4 || base + 1 + ns * 2 > end)
            return 0;
        for (int s = 0; s < ns; s++) {
            int cid = j.d[base + 1 + s * 2];
            int tbl = j.d[base + 2 + s * 2];
            int c;
            for (c = 0; c < j.ncomp; c++)
                if (j.id[c] == cid)
                    break;
            if (c >= j.ncomp)
                return 0;
            j.td[c] = tbl >> 4;
            j.ta[c] = tbl & 15;
            if (j.td[c] > 3 || j.ta[c] > 3)
                return 0;
        }
        j.pos = end;
        have_scan = 1;
    }
    if (!have_scan)
        return 0;

    for (int c = 0; c < j.ncomp; c++) {
        if (!qt_ok[j.tq[c]] || !j.dc_ok[j.td[c]] || !j.ac_ok[j.ta[c]])
            return 0;
    }

    j.mcux = (j.W + j.hmax * 8 - 1) / (j.hmax * 8);
    j.mcuy = (j.H + j.vmax * 8 - 1) / (j.vmax * 8);
    if (j.restart)
        j.rst_left = j.restart;

    /* One MCU of decoded blocks per component: at most 4x4 blocks. */
    static u8 cbuf[4][4 * 4 * 64];
    int coef[64];
    u8 blk[64];

    int mcu_w = j.hmax * 8, mcu_h = j.vmax * 8;

    for (int my = 0; my < j.mcuy; my++) {
        for (int mx = 0; mx < j.mcux; mx++) {
            if (j.restart && j.rst_left == 0) {
                jpg_restart(&j);
                j.rst_left = j.restart;
            }
            if (j.restart)
                j.rst_left--;

            for (int c = 0; c < j.ncomp; c++) {
                int cw = j.hs[c] * 8;
                for (int by = 0; by < j.vs[c]; by++) {
                    for (int bx = 0; bx < j.hs[c]; bx++) {
                        jpg_block(&j, c, coef);
                        jpg_idct(coef, j.qt[j.tq[c]], blk);
                        /* Place the 8x8 block in the component's MCU area,
                           which is cw pixels wide, not 8. */
                        u8 *dstb = cbuf[c] + (by * 8) * cw + bx * 8;
                        for (int r = 0; r < 8; r++)
                            memcpy(dstb + r * cw, blk + r * 8, 8);
                        if (j.eof)
                            goto done;
                    }
                }
            }

            for (int oy = 0; oy < mcu_h; oy++) {
                int py = my * mcu_h + oy;
                if (py >= j.H)
                    break;
                u32 *dst = j.out + (u32)py * (u32)j.W;
                for (int ox = 0; ox < mcu_w; ox++) {
                    int px = mx * mcu_w + ox;
                    if (px >= j.W)
                        break;
                    u32 r, g, b;
                    if (j.ncomp == 1) {
                        int cw = j.hs[0] * 8;
                        int cy = oy * j.vs[0] / j.vmax;
                        int cx = ox * j.hs[0] / j.hmax;
                        r = g = b = cbuf[0][cy * cw + cx];
                    } else {
                        int v[3];
                        for (int c = 0; c < 3; c++) {
                            int cw = j.hs[c] * 8;
                            int cy = oy * j.vs[c] / j.vmax;
                            int cx = ox * j.hs[c] / j.hmax;
                            v[c] = cbuf[c][cy * cw + cx];
                        }
                        int yy = v[0], cb = v[1] - 128, cr = v[2] - 128;
                        int rr = yy + ((91881 * cr) >> 16);
                        int gg = yy - ((22554 * cb + 46802 * cr) >> 16);
                        int bb = yy + ((116130 * cb) >> 16);
                        if (rr < 0) rr = 0;
                        if (rr > 255) rr = 255;
                        if (gg < 0) gg = 0;
                        if (gg > 255) gg = 255;
                        if (bb < 0) bb = 0;
                        if (bb > 255) bb = 255;
                        r = (u32)rr; g = (u32)gg; b = (u32)bb;
                    }
                    dst[px] = pack(r, g, b, 255);
                }
            }
        }
    }

done:
    img->w = j.W;
    img->h = j.H;
    img->px = out;
    return 1;
}

int img_decode(const u8 *data, int len, u32 *scratch, int scratch_px, Img *out)
{
    if (!data || len <= 0 || !scratch || scratch_px <= 0 || !out)
        return 0;
    switch (img_format(data, len)) {
    case IMG_FORMAT_PNG:
        return png_decode(data, len, scratch, scratch_px, out);
    case IMG_FORMAT_GIF:
        return gif_decode(data, len, scratch, scratch_px, out);
    case IMG_FORMAT_BMP:
        return bmp_decode(data, len, scratch, scratch_px, out);
    case IMG_FORMAT_JPEG:
        return jpg_decode(data, len, scratch, scratch_px, out);
    case IMG_FORMAT_SVG:
        return svg_decode(data, len, scratch, scratch_px, out);
    case IMG_FORMAT_WEBP:
        return webp_decode(data, len, scratch, scratch_px, out);
    default:
        return 0;
    }
}
