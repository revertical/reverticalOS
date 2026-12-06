/* Web font loader.

   Parses a TrueType/OpenType file (or a WOFF wrapper) and rasterises the
   printable ASCII range into an 8-bit coverage atlas at one size.  The
   result is registered with the compositor as an ordinary FontDef, so the
   browser's text drawing needs no special case.

   Outlines are flattened to line segments and filled with a non-zero winding
   rule, four sub-scanlines per row and exact horizontal coverage, which is
   plenty for 15 px text and costs no floating point. */

#include "font.h"
#include "gfx.h"
#include "inflate.h"
#include "string.h"

#define FONT_FILE_MAX  (512 * 1024)
#define ATLAS_W        512
#define ATLAS_H        100
#define CELL           20
#define MAX_PTS        512
#define MAX_EDGE       1024

typedef struct {
    const u8 *base;
    int len;
    int upem, nglyphs, loca_fmt, nhmetrics;
    int ascent, descent, linegap;
    const u8 *glyf, *loca, *hmtx, *cmap;
    int glyf_len, loca_len, hmtx_len, cmap_len;
    int f4;
} Ttf;

/* Decompressed WOFF output.  One buffer is enough: a family is parsed and
   rasterised before the next one is loaded. */
static u8 font_file[FONT_FILE_MAX];
static u32 atlas[FONT_FAMILIES][ATLAS_W * ATLAS_H];
static GlyphMetric metrics[FONT_FAMILIES][96];
static FontDef defs[FONT_FAMILIES];
static char family_name[FONT_FAMILIES][40];
static int family_count;

/* ------------------------------------------------------------------------- */
/*  Byte helpers                                                              */
/* ------------------------------------------------------------------------- */
static u16 b16(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }

static u32 b32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static i16 s16(const u8 *p) { return (i16)b16(p); }

static int tag_eq(const u8 *p, const char *t)
{
    for (int i = 0; i < 4; i++)
        if (p[i] != (u8)t[i])
            return 0;
    return 1;
}

/* ------------------------------------------------------------------------- */
/*  WOFF                                                                      */
/* ------------------------------------------------------------------------- */
static int woff_to_sfnt(const u8 *w, int wlen, u8 *dst, int cap)
{
    if (wlen < 44 || !tag_eq(w, "wOFF"))
        return 0;
    int nt = b16(w + 12);
    if (nt < 1 || nt > 64)
        return 0;
    if (44 + nt * 20 > wlen)
        return 0;

    int total = b32(w + 16);
    if (total <= 0 || total > cap)
        return 0;

    memcpy(dst, w + 4, 4);              /* flavour */
    dst[4] = (u8)(nt >> 8); dst[5] = (u8)nt;
    dst[6] = dst[7] = 0;
    dst[8] = dst[9] = dst[10] = dst[11] = 0;

    int dir = 12;
    int out = 12 + nt * 16;
    for (int i = 0; i < nt; i++) {
        const u8 *e = w + 44 + i * 20;
        u32 off = b32(e + 4);
        u32 clen = b32(e + 8);
        u32 olen = b32(e + 12);
        if (off > (u32)wlen || clen > (u32)wlen || off + clen > (u32)wlen)
            return 0;
        if (olen > (u32)cap || out + (int)olen > cap)
            return 0;
        u8 *d = dst + out;
        if (clen == olen) {
            memcpy(d, w + off, clen);
        } else {
            int got = inflate_zlib(w + off, (int)clen, d, (int)olen);
            if (got != (int)olen)
                return 0;
        }
        /* sfnt directory: tag, checksum, offset, length. */
        u8 *de = dst + dir + i * 16;
        memcpy(de, e, 4);
        de[4] = de[5] = de[6] = de[7] = 0;
        de[8] = (u8)(out >> 24); de[9] = (u8)(out >> 16);
        de[10] = (u8)(out >> 8);  de[11] = (u8)out;
        de[12] = (u8)(olen >> 24); de[13] = (u8)(olen >> 16);
        de[14] = (u8)(olen >> 8); de[15] = (u8)olen;
        out += (int)olen;
        out = (out + 3) & ~3;
    }
    return out;
}

/* ------------------------------------------------------------------------- */
/*  sfnt tables                                                               */
/* ------------------------------------------------------------------------- */
static const u8 *find_table(const u8 *d, int len, const char *tag, int *tlen)
{
    if (len < 12)
        return 0;
    int nt = b16(d + 4);
    if (nt < 0 || 12 + nt * 16 > len)
        return 0;
    for (int i = 0; i < nt; i++) {
        const u8 *e = d + 12 + i * 16;
        if (!tag_eq(e, tag))
            continue;
        u32 off = b32(e + 8), l = b32(e + 12);
        if (off > (u32)len || l > (u32)len || off + l > (u32)len)
            return 0;
        *tlen = (int)l;
        return d + off;
    }
    return 0;
}

static int ttf_parse(Ttf *t, const u8 *d, int len)
{
    memset(t, 0, sizeof(*t));
    t->base = d;
    t->len = len;
    if (len < 12)
        return 0;
    u32 ver = b32(d);
    if (ver != 0x00010000u && ver != 0x74727565u &&   /* 1.0, 'true' */
        ver != 0x4F54544Fu)                             /* 'OTTO' */
        return 0;

    int hl, ml;
    const u8 *head = find_table(d, len, "head", &hl);
    const u8 *maxp = find_table(d, len, "maxp", &ml);
    const u8 *hhea;
    int hhl;
    hhea = find_table(d, len, "hhea", &hhl);
    if (!head || hl < 54 || !maxp || ml < 6 || !hhea || hhl < 36)
        return 0;

    t->upem = b16(head + 18);
    t->loca_fmt = s16(head + 50);
    t->nglyphs = b16(maxp + 4);
    t->nhmetrics = b16(hhea + 34);
    t->ascent = s16(hhea + 4);
    t->descent = s16(hhea + 6);
    t->linegap = s16(hhea + 8);
    if (t->upem < 16 || t->upem > 16384 || t->nglyphs < 1 || t->nhmetrics < 1)
        return 0;

    t->glyf = find_table(d, len, "glyf", &t->glyf_len);
    t->loca = find_table(d, len, "loca", &t->loca_len);
    t->hmtx = find_table(d, len, "hmtx", &t->hmtx_len);
    t->cmap = find_table(d, len, "cmap", &t->cmap_len);
    if (!t->glyf || !t->loca || !t->hmtx || !t->cmap)
        return 0;

    /* Find a Unicode BMP format 4 subtable. */
    if (t->cmap_len < 4)
        return 0;
    int n = b16(t->cmap + 2);
    int best = -1;
    for (int i = 0; i < n && 4 + i * 8 + 8 <= t->cmap_len; i++) {
        const u8 *r = t->cmap + 4 + i * 8;
        int pid = b16(r), eid = b16(r + 2);
        u32 off = b32(r + 4);
        if (off + 2 > (u32)t->cmap_len)
            continue;
        if (b16(t->cmap + off) != 4)
            continue;
        if (pid == 3 && (eid == 1 || eid == 10))
            best = (int)off;
        else if (best < 0 && (pid == 0 || pid == 3))
            best = (int)off;
    }
    if (best < 0)
        return 0;
    t->f4 = best;
    return 1;
}

static int cmap_glyph(const Ttf *t, int c)
{
    const u8 *s = t->cmap + t->f4;
    int segx2 = b16(s + 6);
    int seg = segx2 / 2;
    if (seg <= 0 || seg > 1024)
        return 0;
    const u8 *endc = s + 14;
    const u8 *startc = endc + segx2 + 2;
    const u8 *delta = startc + segx2;
    const u8 *range = delta + segx2;
    if (range + segx2 > t->cmap + t->cmap_len)
        return 0;
    for (int i = 0; i < seg; i++) {
        int end = b16(endc + i * 2);
        if (c > end)
            continue;
        int start = b16(startc + i * 2);
        if (c < start)
            return 0;
        int d = s16(delta + i * 2);
        int ro = b16(range + i * 2);
        if (!ro)
            return (c + d) & 0xFFFF;
        const u8 *p = range + i * 2 + ro + (c - start) * 2;
        if (p + 2 > t->cmap + t->cmap_len)
            return 0;
        int g = b16(p);
        return g ? (g + d) & 0xFFFF : 0;
    }
    return 0;
}

static int glyph_range(const Ttf *t, int g, int *off, int *len)
{
    if (g < 0 || g >= t->nglyphs)
        return 0;
    u32 a, b;
    if (t->loca_fmt == 0) {
        if ((g + 2) * 2 > t->loca_len)
            return 0;
        a = (u32)b16(t->loca + g * 2) * 2;
        b = (u32)b16(t->loca + g * 2 + 2) * 2;
    } else {
        if ((g + 2) * 4 > t->loca_len)
            return 0;
        a = b32(t->loca + g * 4);
        b = b32(t->loca + g * 4 + 4);
    }
    if (b <= a || b > (u32)t->glyf_len)
        return 0;
    *off = (int)a;
    *len = (int)(b - a);
    return 1;
}

static int glyph_advance(const Ttf *t, int g)
{
    int idx = g < t->nhmetrics ? g : t->nhmetrics - 1;
    /* Each longHorMetric is four bytes: advanceWidth then leftSideBearing. */
    if (idx < 0 || idx * 4 + 2 > t->hmtx_len)
        return t->upem / 2;
    return b16(t->hmtx + idx * 4);
}

/* ------------------------------------------------------------------------- */
/*  Outline flattening                                                        */
/* ------------------------------------------------------------------------- */
typedef struct { int x, y; u8 on; } FPt;

static FPt pts[MAX_PTS];
static int npts;

static int contour_end[MAX_PTS / 2];
static int ncont;

static int add_pt(int x, int y, int on)
{
    if (npts >= MAX_PTS)
        return 0;
    pts[npts].x = x;
    pts[npts].y = y;
    pts[npts].on = (u8)on;
    npts++;
    return 1;
}

/* Load a simple or composite glyph outline into pts[]. */
static int load_glyph(const Ttf *t, int g, int depth, int dx, int dy)
{
    int off, len;
    if (!glyph_range(t, g, &off, &len) || depth > 3)
        return 0;
    const u8 *p = t->glyf + off;
    int nc = s16(p);
    if (nc >= 0) {
        if (nc == 0 || ncont + nc > MAX_PTS / 2)
            return 0;
        int base = npts;
        int ends[64];
        if (nc > 64)
            return 0;
        for (int i = 0; i < nc; i++)
            ends[i] = b16(p + 10 + i * 2);
        int total = ends[nc - 1] + 1;
        if (total <= 0 || total > MAX_PTS - npts)
            return 0;
        int ip = 10 + nc * 2;
        int ilen = b16(p + ip);
        ip += 2 + ilen;
        if (ip > len)
            return 0;

        static u8 flags[MAX_PTS];
        memset(flags, 0, (size_t)total);
        int k = 0;
        while (k < total && ip < len) {
            u8 f = p[ip++];
            flags[k++] = f;
            if (f & 8) {
                if (ip >= len) return 0;
                int rep = p[ip++];
                for (int r = 0; r < rep && k < total; r++)
                    flags[k++] = f;
            }
        }
        if (k < total)
            return 0;

        int v = 0;
        for (int i = 0; i < total; i++) {
            if (flags[i] & 2) {
                if (ip >= len) return 0;
                int d = p[ip++];
                v += (flags[i] & 16) ? d : -d;
            } else if (!(flags[i] & 16)) {
                if (ip + 2 > len) return 0;
                v += s16(p + ip);
                ip += 2;
            }
            if (!add_pt(v, 0, flags[i] & 1))
                return 0;
        }
        v = 0;
        for (int i = 0; i < total; i++) {
            if (flags[i] & 4) {
                if (ip >= len) return 0;
                int d = p[ip++];
                v += (flags[i] & 32) ? d : -d;
            } else if (!(flags[i] & 32)) {
                if (ip + 2 > len) return 0;
                v += s16(p + ip);
                ip += 2;
            }
            pts[base + i].y = v;
        }
        int s = base;
        for (int i = 0; i < nc; i++) {
            contour_end[ncont++] = base + ends[i];
            s = base + ends[i] + 1;
        }
        (void)s;
        return 1;
    }

    /* Composite: walk the components and recurse. */
    int ip = 10;
    for (;;) {
        if (ip + 4 > len)
            return 0;
        int flags = b16(p + ip);
        int cg = b16(p + ip + 2);
        ip += 4;
        int a1 = 0, a2 = 0;
        if (flags & 0x0001) {
            if (ip + 4 > len) return 0;
            a1 = s16(p + ip); a2 = s16(p + ip + 2);
            ip += 4;
        } else {
            if (ip + 2 > len) return 0;
            a1 = (i8)p[ip]; a2 = (i8)p[ip + 1];
            ip += 2;
        }
        int tx = 0, ty = 0;
        if (flags & 0x0002) {
            tx = a1;
            ty = a2;
        }
        if (flags & 0x0008) {
            if (ip + 2 > len) return 0;
            ip += 2;
        } else if (flags & 0x0040) {
            if (ip + 4 > len) return 0;
            ip += 4;
        } else if (flags & 0x0080) {
            if (ip + 8 > len) return 0;
            ip += 8;
        }
        int save = npts;
        int ncont_save = ncont;
        if (!load_glyph(t, cg, depth + 1, dx + tx, dy + ty))
            return 0;
        for (int i = save; i < npts; i++) {
            pts[i].x += dx + tx;
            pts[i].y += dy + ty;
        }
        (void)ncont_save;
        if (!(flags & 0x0020))
            break;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/*  Rasteriser                                                                */
/* ------------------------------------------------------------------------- */
typedef struct { int x0, y0, x1, y1, dir; } Edge;
static Edge edges[MAX_EDGE];
static int nedge;

static void add_edge(int x0, int y0, int x1, int y1)
{
    if (y0 == y1 || nedge >= MAX_EDGE)
        return;
    Edge *e = &edges[nedge++];
    if (y0 < y1) {
        e->x0 = x0; e->y0 = y0; e->x1 = x1; e->y1 = y1; e->dir = 1;
    } else {
        e->x0 = x1; e->y0 = y1; e->x1 = x0; e->y1 = y0; e->dir = -1;
    }
}

static int acc[CELL];
static int cov[CELL * CELL];

static void span(int x0, int x1, int w)
{
    if (x1 <= x0)
        return;
    if (x0 < 0) x0 = 0;
    if (x1 > w * 64) x1 = w * 64;
    int a = x0 >> 6, b = (x1 - 1) >> 6;
    if (a < 0) a = 0;
    if (b >= w) b = w - 1;
    if (a == b) {
        acc[a] += (x1 - x0);
        return;
    }
    acc[a] += 64 - (x0 & 63);
    for (int i = a + 1; i < b; i++)
        acc[i] += 64;
    acc[b] += ((x1 - 1) & 63) + 1;
}

static void rasterise(int w, int h)
{
    for (int row = 0; row < h; row++) {
        memset(acc, 0, sizeof(acc));
        for (int sub = 0; sub < 4; sub++) {
            int sy = row * 64 + 8 + sub * 16;
            int cx[MAX_EDGE];
            int cd[MAX_EDGE];
            int nc = 0;
            for (int i = 0; i < nedge; i++) {
                Edge *e = &edges[i];
                if (sy < e->y0 || sy >= e->y1)
                    continue;
                int t = ((sy - e->y0) << 6) / (e->y1 - e->y0);
                cx[nc] = e->x0 + (((e->x1 - e->x0) * t) >> 6);
                cd[nc] = e->dir;
                nc++;
            }
            for (int i = 1; i < nc; i++) {
                int kx = cx[i], kd = cd[i], j = i - 1;
                while (j >= 0 && cx[j] > kx) {
                    cx[j + 1] = cx[j];
                    cd[j + 1] = cd[j];
                    j--;
                }
                cx[j + 1] = kx;
                cd[j + 1] = kd;
            }
            int wind = 0, px = 0;
            for (int i = 0; i < nc; i++) {
                if (wind != 0)
                    span(px, cx[i], w);
                wind += cd[i];
                px = cx[i];
            }
        }
        for (int x = 0; x < w; x++)
            cov[row * w + x] = acc[x];
    }
}

/* ------------------------------------------------------------------------- */
/*  Family construction                                                       */
/* ------------------------------------------------------------------------- */
static int fdiv(int a, int b)
{
    int q = a / b;
    if ((a % b) != 0 && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static int cdiv(int a, int b)
{
    int q = a / b;
    if ((a % b) != 0 && ((a < 0) == (b < 0)))
        q++;
    return q;
}

static int build_family(int fam, const Ttf *t, int size)
{
    u32 *px = atlas[fam];
    memset(px, 0, (size_t)ATLAS_W * ATLAS_H * 4);
    GlyphMetric *gm = metrics[fam];
    memset(gm, 0, sizeof(metrics[fam]));

    int per_row = ATLAS_W / CELL;
    int slot = 0;
    int upem = t->upem;

    int asc_px = (int)(((i64)t->ascent * size + upem / 2) / upem);
    int desc_px = (int)(((i64)(-t->descent) * size + upem / 2) / upem);
    if (asc_px < 1) asc_px = size;
    if (desc_px < 1) desc_px = 3;

    for (int c = 32; c < 128; c++) {
        GlyphMetric *m = &gm[c - 32];
        int g = cmap_glyph(t, c);
        int adv = (int)(((i64)glyph_advance(t, g) * size + upem / 2) / upem);
        m->cp = (u16)c;
        m->adv = (u16)(adv < 0 ? 0 : adv);
        m->x = (u16)((slot % per_row) * CELL);
        m->y = (u16)((slot / per_row) * CELL);
        m->w = 0;
        m->h = 0;
        m->ox = 0;
        m->oy = 0;

        npts = 0;
        ncont = 0;
        nedge = 0;
        if (g <= 0 || !load_glyph(t, g, 0, 0, 0))
            continue;
        if (npts < 2 || ncont < 1)
            continue;

        /* Bounding box in font units. */
        int xmin = pts[0].x, xmax = pts[0].x;
        int ymin = pts[0].y, ymax = pts[0].y;
        for (int i = 1; i < npts; i++) {
            if (pts[i].x < xmin) xmin = pts[i].x;
            if (pts[i].x > xmax) xmax = pts[i].x;
            if (pts[i].y < ymin) ymin = pts[i].y;
            if (pts[i].y > ymax) ymax = pts[i].y;
        }
        int x0 = fdiv((int)((i64)xmin * size * 64 / upem), 64);
        int x1 = cdiv((int)((i64)xmax * size * 64 / upem), 64);
        int y0 = fdiv((int)((i64)ymin * size * 64 / upem), 64);
        int y1 = cdiv((int)((i64)ymax * size * 64 / upem), 64);
        int gw = x1 - x0, gh = y1 - y0;
        if (gw <= 0 || gh <= 0 || gw >= CELL || gh >= CELL)
            continue;

        /* Flatten the contours into edges, in cell coordinates. */
        int start = 0;
        for (int ci = 0; ci < ncont; ci++) {
            int end = contour_end[ci];
            int n = end - start + 1;
            if (n < 2) {
                start = end + 1;
                continue;
            }
            /* Find an on-curve start point; insert implied midpoints between
               consecutive off-curve points first. */
            static FPt ep[MAX_PTS];
            int m2 = 0;
            for (int i = 0; i < n; i++) {
                FPt p = pts[start + i];
                if (m2 < MAX_PTS) ep[m2++] = p;
                FPt q = pts[start + (i + 1) % n];
                if (!p.on && !q.on && m2 < MAX_PTS) {
                    FPt mid;
                    mid.x = (p.x + q.x) / 2;
                    mid.y = (p.y + q.y) / 2;
                    mid.on = 1;
                    ep[m2++] = mid;
                }
            }
            int s = -1;
            for (int i = 0; i < m2; i++)
                if (ep[i].on) { s = i; break; }
            if (s < 0) {
                start = end + 1;
                continue;
            }

            int curx = ep[s].x, cury = ep[s].y;
            for (int k = 1; k <= m2; k++) {
                FPt p = ep[(s + k) % m2];
                if (p.on) {
                    int ax = (int)((i64)curx * size * 64 / upem) - x0 * 64;
                    int ay = y1 * 64 - (int)((i64)cury * size * 64 / upem);
                    int bx = (int)((i64)p.x * size * 64 / upem) - x0 * 64;
                    int by = y1 * 64 - (int)((i64)p.y * size * 64 / upem);
                    add_edge(ax, ay, bx, by);
                    curx = p.x;
                    cury = p.y;
                } else {
                    FPt p2 = ep[(s + k + 1) % m2];
                    if (!p2.on) {
                        /* Should not happen after the midpoint pass. */
                        curx = p.x;
                        cury = p.y;
                        continue;
                    }
                    int ax = (int)((i64)curx * size * 64 / upem) - x0 * 64;
                    int ay = y1 * 64 - (int)((i64)cury * size * 64 / upem);
                    int bx = (int)((i64)p.x * size * 64 / upem) - x0 * 64;
                    int by = y1 * 64 - (int)((i64)p.y * size * 64 / upem);
                    int ex = (int)((i64)p2.x * size * 64 / upem) - x0 * 64;
                    int ey = y1 * 64 - (int)((i64)p2.y * size * 64 / upem);
                    int px0 = ax, py0 = ay;
                    for (int st = 1; st <= 8; st++) {
                        int num = st, den = 8;
                        int u = den - num;
                        int qx = (u * u * px0 + 2 * u * num * bx + num * num * ex) / (den * den);
                        int qy = (u * u * py0 + 2 * u * num * by + num * num * ey) / (den * den);
                        add_edge(ax, ay, qx, qy);
                        ax = qx;
                        ay = qy;
                    }
                    curx = p2.x;
                    cury = p2.y;
                    k++;
                }
            }
            start = end + 1;
        }

        rasterise(gw, gh);

        int ox = (slot % per_row) * CELL;
        int oy = (slot / per_row) * CELL;
        for (int y = 0; y < gh; y++) {
            for (int x = 0; x < gw; x++) {
                int v = cov[y * gw + x];
                if (v <= 0)
                    continue;
                if (v > 255) v = 255;
                px[(u32)(oy + y) * ATLAS_W + (u32)(ox + x)] =
                    ((u32)v << 16) | ((u32)v << 8) | (u32)v;
            }
        }
        m->x = (u16)ox;
        m->y = (u16)oy;
        m->w = (u16)gw;
        m->h = (u16)gh;
        m->ox = (i16)x0;
        m->oy = (i16)(-y1);
        slot++;
        if (slot / per_row >= ATLAS_H / CELL)
            break;
    }

    FontDef *d = &defs[fam];
    d->asset = 0;
    d->ascent = (u16)asc_px;
    d->line_height = (u16)(asc_px + desc_px + 2);
    d->count = 96;
    d->glyphs = gm;
    return 1;
}

int font_add(const char *family, const u8 *data, int len)
{
    if (!family || !family[0] || !data || len < 32)
        return 0;
    if (family_count >= FONT_FAMILIES)
        return 0;

    int fam = family_count;
    const u8 *sfnt = data;
    int sfnt_len = len;

    if (len >= 4 && tag_eq(data, "wOFF")) {
        /* WOFF is decompressed into the family's static buffer, because the
           network receive buffer is reused after this call. */
        sfnt_len = woff_to_sfnt(data, len, font_file, FONT_FILE_MAX);
        if (sfnt_len <= 0)
            return 0;
        sfnt = font_file;
    } else if (len > 8 * 1024 * 1024) {
        return 0;
    }
    /* A plain TTF/OTF is parsed straight from the caller's buffer: it is
       only needed until the atlas has been built. */

    Ttf t;
    if (!ttf_parse(&t, sfnt, sfnt_len))
        return 0;

    int size = 15;
    if (!build_family(fam, &t, size))
        return 0;

    if (!gfx_font_register(&defs[fam], atlas[fam], ATLAS_W, ATLAS_H))
        return 0;

    int k = 0;
    while (family[k] && k < 39) {
        family_name[fam][k] = family[k];
        k++;
    }
    family_name[fam][k] = 0;
    family_count++;
    return fam + 1;
}

int font_family_id(const char *name, int len)
{
    while (len > 0 && (name[0] == ' ' || name[0] == '"' || name[0] == '\'')) {
        name++;
        len--;
    }
    while (len > 0 && (name[len - 1] == ' ' || name[len - 1] == '"' ||
                       name[len - 1] == '\''))
        len--;
    for (int i = 0; i < family_count; i++) {
        int k = 0;
        while (k < len && family_name[i][k]) {
            char a = name[k], b = family_name[i][k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b)
                break;
            k++;
        }
        if (k == len && family_name[i][k] == 0)
            return i + 1;
    }
    return 0;
}

const FontDef *font_def(int family)
{
    if (family < 1 || family > family_count)
        return 0;
    return &defs[family - 1];
}
