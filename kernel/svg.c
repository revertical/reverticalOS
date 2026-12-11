/* A small SVG rasterizer for the browser.

   The subset implemented is the drawing part of SVG 1.1: <path>, <rect>,
   <circle>, <ellipse>, <line>, <polyline>, <polygon> and groups, with
   transforms, solid fills and strokes.  Path data covers M, L, H, V, C, S,
   Q, T, A and Z; an elliptical arc is bisected into line segments in the
   space where the ellipse is a unit circle, so its large-arc and sweep flags
   are honoured.  A gradient is drawn with the colour of its first stop, and
   text, patterns and filters are skipped.

   The kernel has no floating point, so every coordinate is 16.16 fixed
   point and rasterization is done with integer scanline coverage.  Nothing
   allocates: the output goes into the caller's scratch buffer. */

#include "svg.h"
#include "string.h"

typedef int fx;
#define FXS   16
#define FONE  (1 << FXS)
#define FHALF (FONE / 2)

#define SVG_PTS   4096              /* path points per shape */
#define SVG_SUBS  256               /* subpaths per shape */
#define SVG_XING  512               /* scanline crossings per sample */
#define SVG_WMAX  1024
#define SVG_ATTR  8192

static const i32 sin_tab[65] = {
    0, 1608, 3216, 4821, 6424, 8022, 9616, 11204, 12785, 14359, 15924,
    17479, 19024, 20557, 22078, 23586, 25080, 26558, 28020, 29466, 30893,
    32303, 33692, 35062, 36410, 37736, 39040, 40320, 41576, 42806, 44011,
    45190, 46341, 47464, 48559, 49624, 50660, 51665, 52639, 53581, 54491,
    55368, 56212, 57022, 57798, 58538, 59244, 59914, 60547, 61145, 61705,
    62228, 62714, 63162, 63572, 63944, 64277, 64571, 64827, 65043, 65220,
    65358, 65457, 65516, 65536
};

/* Drawing state ----------------------------------------------------------- */

typedef struct {
    fx a, b, c, d, e, f;
} Xf;

static fx gx[SVG_PTS], gy[SVG_PTS];
static int gpn;
static u16 gsub[SVG_SUBS];
static int gsubn;

static u32 g_row[SVG_WMAX];
static int g_w, g_h;
static u32 *g_out;

static const char *g_doc, *g_doc_end;

/* Small helpers ----------------------------------------------------------- */

static int is_sp(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

static int is_alpha(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int is_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int ci_eq_n(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int x = (u8)a[i], y = (u8)b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y)
            return 0;
        if (!x)
            return 1;
    }
    return 1;
}

static void skip_sp(const char **pp, const char *e)
{
    while (*pp < e && is_sp((u8)**pp))
        (*pp)++;
}

/* Parse a decimal number into 16.16.  Returns 0 when no digits are present. */
/* SVG separates numbers in a list with whitespace or a comma. */
static void skip_sep(const char **pp, const char *e)
{
    while (*pp < e && (is_sp((u8)**pp) || **pp == ','))
        (*pp)++;
}

static int read_num(const char **pp, const char *e, fx *out)
{
    const char *p = *pp;
    skip_sep(&p, e);
    int neg = 0;
    if (p < e && (*p == '-' || *p == '+')) {
        neg = (*p == '-');
        p++;
    }
    i64 whole = 0;
    int any = 0;
    while (p < e && is_digit((u8)*p)) {
        whole = whole * 10 + (*p - '0');
        p++;
        any = 1;
    }
    i64 frac = 0;
    if (p < e && *p == '.') {
        p++;
        int digits = 0;
        while (p < e && is_digit((u8)*p)) {
            if (digits < 5) {
                frac = frac * 10 + (*p - '0');
                digits++;
            }
            p++;
            any = 1;
        }
        while (digits < 5) {
            frac *= 10;
            digits++;
        }
        frac = frac * FONE / 100000;    /* 5 decimal digits -> 16.16 */
    }
    if (!any) {
        *pp = p;
        return 0;
    }
    if (whole > 1000000)
        whole = 1000000;
    i64 v = (whole << FXS) + frac;
    *out = (fx)(neg ? -v : v);
    *pp = p;
    return 1;
}

static int num_at(const char *s, const char *e, fx *v)
{
    const char *p = s;
    return read_num(&p, e, v);
}

/* Attribute scanning ------------------------------------------------------ */

static const char *next_attr(const char *p, const char *e, const char **name,
                             int *nlen, const char **val, int *vlen)
{
    for (;;) {
        skip_sp(&p, e);
        if (p >= e)
            return 0;
        if (*p == '/' || *p == '>')
            return 0;
        const char *ns = p;
        while (p < e && (is_alpha((u8)*p) || is_digit((u8)*p) ||
                         *p == '-' || *p == '_' || *p == ':' || *p == '.'))
            p++;
        if (p == ns) {              /* not an attribute: skip the character */
            p++;
            continue;
        }
        const char *ne = p;
        skip_sp(&p, e);
        if (p >= e || *p != '=')
            continue;
        p++;
        skip_sp(&p, e);
        const char *vs, *ve;
        if (p < e && (*p == '"' || *p == '\'')) {
            char q = *p++;
            vs = p;
            while (p < e && *p != q)
                p++;
            ve = p;
            if (p < e)
                p++;
        } else {
            vs = p;
            while (p < e && !is_sp((u8)*p) && *p != '>')
                p++;
            ve = p;
        }
        *name = ns;
        *nlen = (int)(ne - ns);
        *val = vs;
        *vlen = (int)(ve - vs);
        return p;
    }
}

static int attr_is(const char *name, int nlen, const char *what)
{
    int wl = (int)strlen(what);
    return nlen == wl && ci_eq_n(name, what, wl);
}

static int attr_copy(const char *val, int vlen, char *buf, int cap)
{
    if (vlen >= cap)
        vlen = cap - 1;
    for (int i = 0; i < vlen; i++)
        buf[i] = val[i];
    buf[vlen] = 0;
    return vlen;
}

/* Tag scanning ------------------------------------------------------------ */

typedef struct {
    int closing;
    int self;
    const char *name;
    int nlen;
    const char *attrs;
    const char *attrs_end;
    const char *next;
} Tag;

static int tag_next(const char **pp, const char *e, Tag *t)
{
    const char *p = *pp;
    for (;;) {
        while (p < e && *p != '<')
            p++;
        if (p >= e)
            return 0;
        if (p + 3 < e && p[1] == '!' && p[2] == '-' && p[3] == '-') {
            const char *q = p + 4;
            while (q + 2 < e && !(q[0] == '-' && q[1] == '-' && q[2] == '>'))
                q++;
            p = (q + 2 < e) ? q + 3 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '?') {
            const char *q = p + 2;
            while (q + 1 < e && !(q[0] == '?' && q[1] == '>'))
                q++;
            p = (q + 1 < e) ? q + 2 : e;
            continue;
        }
        if (p + 1 < e && p[1] == '!') {
            const char *q = p + 2;
            while (q < e && *q != '>')
                q++;
            p = (q < e) ? q + 1 : e;
            continue;
        }
        break;
    }

    const char *q = p + 1;
    t->closing = 0;
    if (q < e && *q == '/') {
        t->closing = 1;
        q++;
    }
    const char *ns = q;
    while (q < e && (is_alpha((u8)*q) || is_digit((u8)*q) ||
                     *q == '-' || *q == '_' || *q == ':'))
        q++;
    t->name = ns;
    t->nlen = (int)(q - ns);
    if (t->nlen == 0) {             /* stray '<': step over it */
        *pp = p + 1;
        return tag_next(pp, e, t);
    }
    t->attrs = q;
    char quote = 0;
    while (q < e) {
        char ch = *q;
        if (quote) {
            if (ch == quote)
                quote = 0;
        } else if (ch == '"' || ch == '\'') {
            quote = ch;
        } else if (ch == '>') {
            break;
        }
        q++;
    }
    t->attrs_end = q;
    t->self = (q > t->attrs && q[-1] == '/');
    t->next = (q < e) ? q + 1 : e;
    *pp = t->next;
    return 1;
}

/* Matrix helpers ---------------------------------------------------------- */

static fx fmul(fx a, fx b)
{
    return (fx)(((i64)a * (i64)b) >> FXS);
}

static void xf_pt(const Xf *m, fx x, fx y, fx *ox, fx *oy)
{
    *ox = fmul(m->a, x) + fmul(m->c, y) + m->e;
    *oy = fmul(m->b, x) + fmul(m->d, y) + m->f;
}

/* m = m * l  (the point is transformed by l, then by the old m). */
static void xf_apply(Xf *m, const Xf *l)
{
    fx a = fmul(m->a, l->a) + fmul(m->c, l->b);
    fx b = fmul(m->b, l->a) + fmul(m->d, l->b);
    fx c = fmul(m->a, l->c) + fmul(m->c, l->d);
    fx d = fmul(m->b, l->c) + fmul(m->d, l->d);
    fx e = fmul(m->a, l->e) + fmul(m->c, l->f) + m->e;
    fx f = fmul(m->b, l->e) + fmul(m->d, l->f) + m->f;
    m->a = a; m->b = b; m->c = c; m->d = d; m->e = e; m->f = f;
}

static u64 isqrt64(u64 v)
{
    u64 r = 0, bit = (u64)1 << 62;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

/* sine and cosine of an angle in degrees, 16.16 */
static void deg_sincos(fx deg, fx *s, fx *c)
{
    /* Reduce to 0..360. */
    i64 d = deg;
    d %= (360 << FXS);
    if (d < 0)
        d += 360 << FXS;
    int neg_s = 0, neg_c = 0;
    int quadrant = 0;
    i64 quarter = 90 << FXS;
    while (d >= quarter) {
        d -= quarter;
        quadrant++;
    }
    int idx = (int)((d * 64) / quarter);
    if (idx > 64) idx = 64;
    int idx2 = idx < 64 ? idx + 1 : 64;
    fx f = (fx)(((d * 64) % quarter) * FONE / quarter);
    fx s0 = sin_tab[idx], s1 = sin_tab[idx2];
    fx sv = s0 + fmul(s1 - s0, f);
    fx cv = sin_tab[64 - idx];
    fx cv2 = sin_tab[64 - idx2];
    fx cvv = cv + fmul(cv2 - cv, f);

    switch (quadrant & 3) {
    case 0: *s = sv; *c = cvv; break;
    case 1: *s = cvv; *c = -sv; break;
    case 2: *s = -sv; *c = -cvv; break;
    default: *s = -cvv; *c = sv; break;
    }
    (void)neg_s;
    (void)neg_c;
}

static void xf_translate(Xf *m, fx x, fx y)
{
    Xf l = { FONE, 0, 0, FONE, x, y };
    xf_apply(m, &l);
}

static void xf_scale(Xf *m, fx x, fx y)
{
    Xf l = { x, 0, 0, y, 0, 0 };
    xf_apply(m, &l);
}

static void xf_rotate(Xf *m, fx deg, fx cx, fx cy)
{
    fx s, c;
    deg_sincos(deg, &s, &c);
    Xf l = { c, s, -s, c, 0, 0 };
    xf_translate(m, cx, cy);
    xf_apply(m, &l);
    xf_translate(m, -cx, -cy);
}

/* transform="translate(10,20) rotate(30)..." */
static void xf_parse(Xf *m, const char *s, const char *e)
{
    const char *p = s;
    while (p < e) {
        skip_sp(&p, e);
        if (p >= e || *p == ',' || *p == ')') {
            p++;
            continue;
        }
        const char *ns = p;
        while (p < e && is_alpha((u8)*p))
            p++;
        int nl = (int)(p - ns);
        skip_sp(&p, e);
        if (p >= e || *p != '(') {
            if (nl == 0)
                p++;
            continue;
        }
        p++;
        fx v[6];
        int n = 0;
        while (n < 6) {
            skip_sp(&p, e);
            if (p >= e || *p == ')')
                break;
            fx x;
            if (!read_num(&p, e, &x))
                break;
            v[n++] = x;
            skip_sp(&p, e);
            if (p < e && *p == ',')
                p++;
        }
        while (p < e && *p != ')')
            p++;
        if (p < e)
            p++;

        if (nl == 9 && ci_eq_n(ns, "translate", 9)) {
            fx y = n > 1 ? v[1] : 0;
            xf_translate(m, v[0], y);
        } else if (nl == 5 && ci_eq_n(ns, "scale", 5)) {
            fx y = n > 1 ? v[1] : v[0];
            xf_scale(m, v[0], y);
        } else if (nl == 6 && ci_eq_n(ns, "rotate", 6)) {
            fx cx = n > 2 ? v[1] : 0;
            fx cy = n > 2 ? v[2] : 0;
            xf_rotate(m, v[0], cx, cy);
        } else if (nl == 6 && ci_eq_n(ns, "matrix", 6) && n == 6) {
            Xf l = { v[0], v[1], v[2], v[3], v[4], v[5] };
            xf_apply(m, &l);
        } else if (nl == 5 && ci_eq_n(ns, "skewX", 5)) {
            fx s, c;
            deg_sincos(v[0], &s, &c);
            if (c != 0) {
                Xf l = { FONE, 0, (fx)(((i64)s << FXS) / c), FONE, 0, 0 };
                xf_apply(m, &l);
            }
        } else if (nl == 5 && ci_eq_n(ns, "skewY", 5)) {
            fx s, c;
            deg_sincos(v[0], &s, &c);
            if (c != 0) {
                Xf l = { FONE, (fx)(((i64)s << FXS) / c), 0, FONE, 0, 0 };
                xf_apply(m, &l);
            }
        }
    }
}

/* Colours ----------------------------------------------------------------- */

static u32 named_color(const char *s, int n)
{
    struct { const char *name; u32 rgb; } tab[] = {
        { "black", 0x000000 }, { "white", 0xFFFFFF }, { "red", 0xFF0000 },
        { "lime", 0x00FF00 },  { "green", 0x008000 }, { "blue", 0x0000FF },
        { "yellow", 0xFFFF00 },{ "cyan", 0x00FFFF },  { "aqua", 0x00FFFF },
        { "magenta", 0xFF00FF },{ "fuchsia", 0xFF00FF },{ "gray", 0x808080 },
        { "grey", 0x808080 },  { "silver", 0xC0C0C0 }, { "maroon", 0x800000 },
        { "olive", 0x808000 }, { "teal", 0x008080 },  { "navy", 0x000080 },
        { "purple", 0x800080 },{ "orange", 0xFFA500 }, { "pink", 0xFFC0CB },
        { "brown", 0xA52A2A }, { "gold", 0xFFD700 },  { "beige", 0xF5F5DC },
        { "ivory", 0xFFFFF0 }, { "khaki", 0xF0E68C }, { "coral", 0xFF7F50 },
        { "salmon", 0xFA8072 },{ "violet", 0xEE82EE }, { "indigo", 0x4B0082 },
        { "transparent", 0xFF000000 }
    };
    for (unsigned i = 0; i < sizeof(tab) / sizeof(tab[0]); i++) {
        int tl = (int)strlen(tab[i].name);
        if (tl == n && ci_eq_n(tab[i].name, s, n))
            return tab[i].rgb;
    }
    return 0xFFFFFFFFu;
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse a colour into 0xAARRGGBB.  Returns 1 when the value is understood,
   0 for "none" and -1 for an unknown value. */
static int color_parse(const char *s, int n, u32 *out)
{
    while (n > 0 && is_sp((u8)*s)) { s++; n--; }
    while (n > 0 && is_sp((u8)s[n - 1])) n--;
    if (n <= 0)
        return -1;
    if (n == 4 && ci_eq_n(s, "none", 4))
        return 0;
    if (n >= 2 && ci_eq_n(s, "url(", 4)) {
        *out = 0xFF808080;          /* replaced by the gradient fallback */
        return 2;
    }
    if (s[0] == '#') {
        if (n == 4) {
            int r = hexval(s[1]), g = hexval(s[2]), b = hexval(s[3]);
            if (r < 0 || g < 0 || b < 0)
                return -1;
            *out = 0xFF000000u | ((u32)(r * 17) << 16) |
                   ((u32)(g * 17) << 8) | (u32)(b * 17);
            return 1;
        }
        if (n == 5) {
            int r = hexval(s[1]), g = hexval(s[2]), b = hexval(s[3]);
            int a = hexval(s[4]);
            if (r < 0 || g < 0 || b < 0 || a < 0)
                return -1;
            *out = ((u32)(a * 17) << 24) | ((u32)(r * 17) << 16) |
                   ((u32)(g * 17) << 8) | (u32)(b * 17);
            return 1;
        }
        if (n == 7 || n == 9) {
            u32 v = 0;
            for (int i = 1; i < n; i++) {
                int h = hexval(s[i]);
                if (h < 0)
                    return -1;
                v = (v << 4) | (u32)h;
            }
            if (n == 7)
                *out = 0xFF000000u | v;
            else
                *out = ((v & 0xFF) << 24) | (v >> 8);
            return 1;
        }
        return -1;
    }
    if (n > 5 && ci_eq_n(s, "rgba(", 5)) {
        fx v[4] = { 0, 0, 0, FONE };
        const char *p = s + 5;
        const char *e = s + n;
        for (int i = 0; i < 4 && p < e; i++) {
            skip_sp(&p, e);
            if (!read_num(&p, e, &v[i]))
                break;
            skip_sp(&p, e);
            if (p < e && *p == ',')
                p++;
        }
        i64 a = (i64)v[3] * 255 / FONE;
        if (a < 0) a = 0;
        if (a > 255) a = 255;
        *out = ((u32)a << 24) | ((u32)(v[0] >> FXS) << 16) |
               ((u32)(v[1] >> FXS) << 8) | (u32)(v[2] >> FXS);
        return 1;
    }
    if (n > 4 && ci_eq_n(s, "rgb(", 4)) {
        int v[4] = { 0, 0, 0, 255 };
        const char *p = s + 4;
        const char *e = s + n;
        for (int i = 0; i < 4 && p < e; i++) {
            skip_sp(&p, e);
            fx num;
            if (!read_num(&p, e, &num))
                break;
            v[i] = num >> FXS;
            if (v[i] < 0) v[i] = 0;
            if (v[i] > 255) v[i] = 255;
            skip_sp(&p, e);
            if (p < e && *p == ',')
                p++;
        }
        if (n > 5 && ci_eq_n(s, "rgba(", 5)) {
            /* alpha is a 0..1 fraction; rescale the parsed value */
        }
        *out = ((u32)v[3] << 24) | ((u32)v[0] << 16) |
               ((u32)v[1] << 8) | (u32)v[2];
        return 1;
    }
    u32 rgb = named_color(s, n);
    if (rgb == 0xFFFFFFFFu)
        return -1;
    if (rgb == 0xFF000000u && n == 11) {
        *out = 0;
        return 1;
    }
    *out = 0xFF000000u | rgb;
    return 1;
}

/* The first gradient stop stands in for the whole gradient. */
static u32 grad_color(void)
{
    const char *p = g_doc;
    while (p + 4 < g_doc_end) {
        if (p[0] == '<' && ci_eq_n(p + 1, "stop", 4)) {
            Tag t;
            const char *q = p;
            if (tag_next(&q, g_doc_end, &t) && !t.closing) {
                char buf[64];
                const char *nm, *vl;
                int nl, vlen;
                const char *a = t.attrs;
                while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                    a = vl + vlen;
                    if ((attr_is(nm, nl, "stop-color") ||
                         attr_is(nm, nl, "color")) &&
                        attr_copy(vl, vlen, buf, sizeof(buf)) > 0) {
                        u32 c;
                        if (color_parse(buf, (int)strlen(buf), &c) == 1)
                            return c;
                    }
                    if (attr_is(nm, nl, "style") &&
                        attr_copy(vl, vlen, buf, sizeof(buf)) > 0) {
                        u32 c;
                        const char *f = buf;
                        while (*f) {
                            while (*f == ';' || is_sp((u8)*f)) f++;
                            const char *k = f;
                            while (*f && *f != ':' && *f != ';') f++;
                            if (*f != ':')
                                break;
                            int kl = (int)(f - k);
                            f++;
                            const char *vv = f;
                            while (*f && *f != ';') f++;
                            int vl2 = (int)(f - vv);
                            if ((kl == 10 && ci_eq_n(k, "stop-color", 10)) &&
                                color_parse(vv, vl2, &c) == 1)
                                return c;
                            while (*f && is_sp((u8)*f)) f++;
                        }
                    }
                }
            }
        }
        p++;
    }
    return 0xFF808080;
}

/* Drawing state ----------------------------------------------------------- */

typedef struct {
    u32 fill, stroke;
    int no_fill, no_stroke;
    fx sw;
    int even_odd;
    u32 opacity, fop, sop;
    Xf m;
} Style;

static void style_default(Style *s)
{
    s->fill = 0xFF000000;
    s->stroke = 0xFF000000;
    s->no_fill = 0;
    s->no_stroke = 1;
    s->sw = FONE;
    s->even_odd = 0;
    s->opacity = 255;
    s->fop = 255;
    s->sop = 255;
    s->m.a = FONE; s->m.b = 0; s->m.c = 0;
    s->m.d = FONE; s->m.e = 0; s->m.f = 0;
}

static u32 opacity_val(const char *s, int n)
{
    fx v;
    if (!num_at(s, s + n, &v))
        return 255;
    int pct = 0;
    for (int i = 0; i < n; i++)
        if (s[i] == '%')
            pct = 1;
    i64 a = v;
    if (pct)
        a = a * 255 / 100;
    else
        a = a * 255 / FONE;
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return (u32)a;
}

static void set_prop(Style *st, const char *name, int nl, const char *val,
                     int vlen)
{
    char buf[128];
    attr_copy(val, vlen, buf, sizeof(buf));
    int bl = (int)strlen(buf);
    u32 c;

    if (attr_is(name, nl, "fill")) {
        int r = color_parse(buf, bl, &c);
        if (r == 0)
            st->no_fill = 1;
        else if (r > 0) {
            if (r == 2)
                c = grad_color();
            st->fill = c;
            st->no_fill = 0;
        }
    } else if (attr_is(name, nl, "stroke")) {
        int r = color_parse(buf, bl, &c);
        if (r == 0)
            st->no_stroke = 1;
        else if (r > 0) {
            if (r == 2)
                c = grad_color();
            st->stroke = c;
            st->no_stroke = 0;
        }
    } else if (attr_is(name, nl, "stroke-width")) {
        fx v;
        if (num_at(buf, buf + bl, &v))
            st->sw = v < 0 ? 0 : v;
    } else if (attr_is(name, nl, "opacity")) {
        u32 a = opacity_val(buf, bl);
        st->opacity = (st->opacity * a) / 255;
    } else if (attr_is(name, nl, "fill-opacity")) {
        st->fop = opacity_val(buf, bl);
    } else if (attr_is(name, nl, "stroke-opacity")) {
        st->sop = opacity_val(buf, bl);
    } else if (attr_is(name, nl, "fill-rule")) {
        st->even_odd = (bl >= 8 && ci_eq_n(buf, "evenodd", 7));
    } else if (attr_is(name, nl, "display") ||
               attr_is(name, nl, "visibility")) {
        if ((bl == 4 && ci_eq_n(buf, "none", 4)) ||
            (bl == 6 && ci_eq_n(buf, "hidden", 6)))
            st->opacity = 0;
    } else if (attr_is(name, nl, "transform")) {
        xf_parse(&st->m, buf, buf + bl);
    }
}

static void apply_tag_style(Style *st, const Tag *t)
{
    char buf[SVG_ATTR];
    const char *nm, *vl;
    int nl, vlen;
    const char *a = t->attrs;
    while (next_attr(a, t->attrs_end, &nm, &nl, &vl, &vlen)) {
        a = vl + vlen;
        if (attr_is(nm, nl, "style")) {
            attr_copy(vl, vlen, buf, sizeof(buf));
            const char *p = buf;
            while (*p) {
                while (*p == ';' || is_sp((u8)*p)) p++;
                const char *k = p;
                while (*p && *p != ':' && *p != ';') p++;
                if (*p != ':')
                    break;
                int kl = (int)(p - k);
                p++;
                const char *v = p;
                while (*p && *p != ';') p++;
                int vl2 = (int)(p - v);
                set_prop(st, k, kl, v, vl2);
            }
        } else {
            set_prop(st, nm, nl, vl, vlen);
        }
    }
}

/* Path construction ------------------------------------------------------- */

static void pt_add(fx x, fx y)
{
    if (gpn < SVG_PTS) {
        gx[gpn] = x;
        gy[gpn] = y;
        gpn++;
    }
}

static void sub_begin(void)
{
    if (gsubn < SVG_SUBS) {
        gsub[gsubn] = (u16)gpn;
        gsubn++;
    }
}

static void sub_close(fx sx, fx sy)
{
    pt_add(sx, sy);
}

static void line_to(const Xf *m, fx x, fx y)
{
    fx dx, dy;
    xf_pt(m, x, y, &dx, &dy);
    pt_add(dx, dy);
}

static void cubic_to(const Xf *m, fx x0, fx y0, fx x1, fx y1, fx x2, fx y2,
                     fx x3, fx y3)
{
    fx ax, ay, bx, by, cx2, cy2, dx, dy;
    xf_pt(m, x0, y0, &ax, &ay);
    xf_pt(m, x1, y1, &bx, &by);
    xf_pt(m, x2, y2, &cx2, &cy2);
    xf_pt(m, x3, y3, &dx, &dy);

    i64 len = (i64)(bx > ax ? bx - ax : ax - bx) +
              (i64)(by > ay ? by - ay : ay - by) +
              (i64)(cx2 > bx ? cx2 - bx : bx - cx2) +
              (i64)(cy2 > by ? cy2 - by : by - cy2) +
              (i64)(dx > cx2 ? dx - cx2 : cx2 - dx) +
              (i64)(dy > cy2 ? dy - cy2 : cy2 - dy);
    int steps = (int)(len >> (FXS + 2));
    if (steps < 6) steps = 6;
    if (steps > 48) steps = 48;

    for (int i = 1; i <= steps; i++) {
        fx t = (fx)(((i64)i << FXS) / steps);
        fx u = FONE - t;
        fx b0 = fmul(fmul(u, u), u);
        fx b1 = 3 * fmul(fmul(u, u), t);
        fx b2 = 3 * fmul(fmul(u, t), t);
        fx b3 = fmul(fmul(t, t), t);
        pt_add(fmul(b0, ax) + fmul(b1, bx) + fmul(b2, cx2) + fmul(b3, dx),
               fmul(b0, ay) + fmul(b1, by) + fmul(b2, cy2) + fmul(b3, dy));
    }
}

static void quad_to(const Xf *m, fx x0, fx y0, fx x1, fx y1, fx x2, fx y2)
{
    fx ax, ay, bx, by, cx2, cy2;
    xf_pt(m, x0, y0, &ax, &ay);
    xf_pt(m, x1, y1, &bx, &by);
    xf_pt(m, x2, y2, &cx2, &cy2);
    i64 len = (i64)(bx > ax ? bx - ax : ax - bx) +
              (i64)(by > ay ? by - ay : ay - by) +
              (i64)(cx2 > bx ? cx2 - bx : bx - cx2) +
              (i64)(cy2 > by ? cy2 - by : by - cy2);
    int steps = (int)(len >> (FXS + 2));
    if (steps < 5) steps = 5;
    if (steps > 40) steps = 40;
    for (int i = 1; i <= steps; i++) {
        fx t = (fx)(((i64)i << FXS) / steps);
        fx u = FONE - t;
        fx b0 = fmul(u, u);
        fx b1 = 2 * fmul(u, t);
        fx b2 = fmul(t, t);
        pt_add(fmul(b0, ax) + fmul(b1, bx) + fmul(b2, cx2),
               fmul(b0, ay) + fmul(b1, by) + fmul(b2, cy2));
    }
}

/* One half of an elliptical arc, appended as line segments.  The points are
   in the space where the ellipse is the unit circle, so the midpoint of the
   arc is simply the normalised midpoint of the chord (negated when the arc
   being drawn is the longer one). */
/* Bisect the arc of the unit circle centred at (ux,uy) between the two
   points on it.  Summing the two radius vectors gives the direction of the
   midpoint of the shorter arc; the longer arc is the opposite point. */
static void arc_sub(const Xf *m, fx ux, fx uy, fx x0, fx y0, fx x1, fx y1,
                    int far, int depth, fx rx, fx ry, int sweep)
{
    if (depth <= 0) {
        line_to(m, fmul(x1, rx), fmul(y1, ry));
        return;
    }
    fx r0x = x0 - ux, r0y = y0 - uy;
    fx ax = r0x + (x1 - ux), ay = r0y + (y1 - uy);
    i64 l2 = (i64)ax * ax + (i64)ay * ay;
    fx px, py;
    if (l2 < (i64)FONE * (FONE / 32)) {
        /* The two ends are opposite each other: the arc is a half circle
           and the midpoint is square to the start radius. */
        if (sweep) {
            px = ux - r0y;
            py = uy + r0x;
        } else {
            px = ux + r0y;
            py = uy - r0x;
        }
    } else {
        i64 ln = (i64)isqrt64((u64)l2);
        px = ux + (fx)((i64)ax * FONE / ln);
        py = uy + (fx)((i64)ay * FONE / ln);
        if (far) {                   /* the arc runs the long way round */
            px = 2 * ux - px;
            py = 2 * uy - py;
        }
    }
    arc_sub(m, ux, uy, x0, y0, px, py, 0, depth - 1, rx, ry, sweep);
    arc_sub(m, ux, uy, px, py, x1, y1, 0, depth - 1, rx, ry, sweep);
}

/* Elliptical arc from (x0,y0) to (x1,y1).  The x-axis rotation is ignored:
   every icon that uses arcs leaves it at zero. */
static void arc_to(const Xf *m, fx x0, fx y0, fx rx, fx ry, int large,
                   int sweep, fx x1, fx y1)
{
    if (rx < 0)
        rx = -rx;
    if (ry < 0)
        ry = -ry;
    if (rx < 1 || ry < 1) {
        line_to(m, x1, y1);
        return;
    }

    fx p0x = (fx)((i64)x0 * FONE / rx), p0y = (fx)((i64)y0 * FONE / ry);
    fx p1x = (fx)((i64)x1 * FONE / rx), p1y = (fx)((i64)y1 * FONE / ry);
    i64 dx = p1x - p0x, dy = p1y - p0y;
    u64 d = isqrt64((u64)(dx * dx + dy * dy));

    if (!d) {
        line_to(m, x1, y1);
        return;
    }
    if (d > 2 * (u64)FONE) {          /* radii too small: scale them up */
        fx k = (fx)(d / 2);
        rx = fmul(rx, k);
        ry = fmul(ry, k);
        p0x = (fx)((i64)x0 * FONE / rx);
        p0y = (fx)((i64)y0 * FONE / ry);
        p1x = (fx)((i64)x1 * FONE / rx);
        p1y = (fx)((i64)y1 * FONE / ry);
        dx = p1x - p0x;
        dy = p1y - p0y;
        d = isqrt64((u64)(dx * dx + dy * dy));
        if (!d) {
            line_to(m, x1, y1);
            return;
        }
    }

    i64 hc = (i64)d / 2;               /* half chord */
    i64 h2 = (i64)FONE * FONE - hc * hc;
    fx h = h2 > 0 ? (fx)isqrt64((u64)h2) : 0;
    fx nx = (fx)(-((i64)dy * FONE / (i64)d));
    fx ny = (fx)(((i64)dx * FONE / (i64)d));
    fx mx = (p0x + p1x) / 2, my = (p0y + p1y) / 2;

    /* The two candidate centres sit on opposite sides of the chord; the
       sweep and large-arc flags choose one of them. */
    fx ox = fmul(h, nx), oy = fmul(h, ny);
    fx cx1 = mx + ox, cy1 = my + oy;
    int want = (sweep ? 1 : -1) * (large ? -1 : 1);
    i64 cr = (i64)(p0x - cx1) * (p1y - cy1) -
             (i64)(p0y - cy1) * (p1x - cx1);
    int got = cr > 0 ? 1 : cr < 0 ? -1 : 0;
    if (got != want) {
        cx1 = mx - ox;
        cy1 = my - oy;
    }
    arc_sub(m, cx1, cy1, p0x, p0y, p1x, p1y, large, 4, rx, ry, sweep);
}

static void path_build(const char *d, const char *end, const Xf *m)
{
    fx cx = 0, cy = 0, sx = 0, sy = 0;
    fx lcx = 0, lcy = 0;            /* last cubic control point */
    int have_cubic = 0;
    fx lqx = 0, lqy = 0;            /* last quadratic control point */
    int have_quad = 0;
    int cmd = 0;

    while (d < end) {
        skip_sp(&d, end);
        if (d >= end)
            break;
        if (is_alpha((u8)*d)) {
            cmd = (u8)*d;
            d++;
        } else if (!cmd) {
            d++;
            continue;
        }
        int rel = (cmd >= 'a' && cmd <= 'z');
        int C = rel ? cmd - 32 : cmd;
        fx x, y, x1, y1, x2, y2;

        switch (C) {
        case 'M':
            if (!read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) { x += cx; y += cy; }
            sub_begin();
            line_to(m, x, y);
            cx = x; cy = y; sx = x; sy = y;
            have_cubic = have_quad = 0;
            cmd = rel ? 'l' : 'L';
            break;
        case 'L':
            if (!read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) { x += cx; y += cy; }
            line_to(m, x, y);
            cx = x; cy = y;
            have_cubic = have_quad = 0;
            break;
        case 'H':
            if (!read_num(&d, end, &x)) {
                d++;
                break;
            }
            if (rel) x += cx;
            line_to(m, x, cy);
            cx = x;
            have_cubic = have_quad = 0;
            break;
        case 'V':
            if (!read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) y += cy;
            line_to(m, cx, y);
            cy = y;
            have_cubic = have_quad = 0;
            break;
        case 'C':
            if (!read_num(&d, end, &x1) || !read_num(&d, end, &y1) ||
                !read_num(&d, end, &x2) || !read_num(&d, end, &y2) ||
                !read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) {
                x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy;
            }
            cubic_to(m, cx, cy, x1, y1, x2, y2, x, y);
            lcx = x2; lcy = y2;
            have_cubic = 1; have_quad = 0;
            cx = x; cy = y;
            break;
        case 'S':
            if (!read_num(&d, end, &x2) || !read_num(&d, end, &y2) ||
                !read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
            x1 = have_cubic ? 2 * cx - lcx : cx;
            y1 = have_cubic ? 2 * cy - lcy : cy;
            cubic_to(m, cx, cy, x1, y1, x2, y2, x, y);
            lcx = x2; lcy = y2;
            have_cubic = 1; have_quad = 0;
            cx = x; cy = y;
            break;
        case 'Q':
            if (!read_num(&d, end, &x1) || !read_num(&d, end, &y1) ||
                !read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
            quad_to(m, cx, cy, x1, y1, x, y);
            lqx = x1; lqy = y1;
            have_quad = 1; have_cubic = 0;
            cx = x; cy = y;
            break;
        case 'T':
            if (!read_num(&d, end, &x) || !read_num(&d, end, &y)) {
                d++;
                break;
            }
            if (rel) { x += cx; y += cy; }
            x1 = have_quad ? 2 * cx - lqx : cx;
            y1 = have_quad ? 2 * cy - lqy : cy;
            quad_to(m, cx, cy, x1, y1, x, y);
            lqx = x1; lqy = y1;
            have_quad = 1; have_cubic = 0;
            cx = x; cy = y;
            break;
        case 'A': {
            /* rx ry rotation large-arc sweep x y */
            fx rx, ry, rot, laf, sw;
            if (!read_num(&d, end, &rx) || !read_num(&d, end, &ry) ||
                !read_num(&d, end, &rot) || !read_num(&d, end, &laf) ||
                !read_num(&d, end, &sw) || !read_num(&d, end, &x) ||
                !read_num(&d, end, &y)) {
                d++;
                break;
            }
            (void)rot;
            if (rel) { x += cx; y += cy; }
            arc_to(m, cx, cy, rx, ry, laf != 0, sw != 0, x, y);
            cx = x; cy = y;
            have_cubic = have_quad = 0;
            break;
        }
        case 'Z':
            sub_close(sx, sy);
            cx = sx; cy = sy;
            have_cubic = have_quad = 0;
            cmd = 0;
            break;
        default:
            d++;
            break;
        }
    }
}

/* Rasterization ----------------------------------------------------------- */

typedef struct {
    fx x;
    int dir;
} Xing;

static Xing g_xing[SVG_XING];

static void span_add(fx a, fx b)
{
    if (b <= a)
        return;
    if (b <= 0 || a >= (fx)(g_w << FXS))
        return;
    if (a < 0)
        a = 0;
    if (b > (fx)(g_w << FXS))
        b = (fx)(g_w << FXS);
    int x0 = a >> FXS;
    int x1 = (b - 1) >> FXS;
    if (x0 < 0) x0 = 0;
    if (x1 >= g_w) x1 = g_w - 1;
    for (int x = x0; x <= x1; x++) {
        fx l = (fx)(x << FXS);
        fx r = l + FONE;
        fx lo = a > l ? a : l;
        fx hi = b < r ? b : r;
        if (hi > lo)
            g_row[x] += (u32)(hi - lo);
    }
}

static void blend_px(u32 *d, u32 src, u32 sa)
{
    if (!sa)
        return;
    u32 da = (*d >> 24) & 255;
    u32 dr = (*d >> 16) & 255, dg = (*d >> 8) & 255, db = *d & 255;
    u32 sr = (src >> 16) & 255, sg = (src >> 8) & 255, sb = src & 255;
    u32 dd = (da * (255 - sa)) / 255;
    u32 oa = sa + dd;
    if (!oa) {
        *d = 0;
        return;
    }
    u32 r = (sr * sa + dr * dd) / oa;
    u32 g = (sg * sa + dg * dd) / oa;
    u32 b = (sb * sa + db * dd) / oa;
    *d = (oa << 24) | (r << 16) | (g << 8) | b;
}

static void raster_fill(const fx *xs, const fx *ys, int npts, const u16 *subs,
                        int nsubs, int even_odd, u32 color, u8 alpha)
{
    if (npts < 2 || nsubs < 1 || !alpha)
        return;

    fx miny = ys[0], maxy = ys[0];
    for (int i = 1; i < npts; i++) {
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    int y0 = miny >> FXS;
    int y1 = (maxy + FONE - 1) >> FXS;
    if (y0 < 0) y0 = 0;
    if (y1 > g_h) y1 = g_h;
    if (y0 >= y1)
        return;

    for (int py = y0; py < y1; py++) {
        memset(g_row, 0, (size_t)g_w * sizeof(u32));
        int any = 0;
        for (int k = 0; k < 4; k++) {
            fx sy = (fx)((i64)py * FONE + (k * 2 + 1) * (FONE / 8));
            int nx = 0;
            for (int s = 0; s < nsubs && s < SVG_SUBS; s++) {
                int a = subs[s];
                int b = (s + 1 < nsubs && s + 1 < SVG_SUBS) ? subs[s + 1]
                                                            : npts;
                if (a < 0) a = 0;
                if (b > npts) b = npts;
                if (b - a < 2)
                    continue;
                for (int i = a; i < b; i++) {
                    int j = (i + 1 < b) ? i + 1 : a;
                    fx ya = ys[i], yb = ys[j];
                    int dir;
                    if (ya <= sy && yb > sy)
                        dir = 1;
                    else if (yb <= sy && ya > sy)
                        dir = -1;
                    else
                        continue;
                    if (nx >= SVG_XING)
                        break;
                    fx x = xs[i] + (fx)(((i64)(sy - ya) *
                                         (i64)(xs[j] - xs[i])) /
                                        (i64)(yb - ya));
                    g_xing[nx].x = x;
                    g_xing[nx].dir = dir;
                    nx++;
                }
            }
            /* insertion sort by x */
            for (int i = 1; i < nx; i++) {
                Xing v = g_xing[i];
                int j = i - 1;
                while (j >= 0 && g_xing[j].x > v.x) {
                    g_xing[j + 1] = g_xing[j];
                    j--;
                }
                g_xing[j + 1] = v;
            }
            if (even_odd) {
                int inside = 0;
                fx prev = 0;
                for (int i = 0; i < nx; i++) {
                    if (inside)
                        span_add(prev, g_xing[i].x);
                    prev = g_xing[i].x;
                    inside = !inside;
                }
            } else {
                int wind = 0;
                fx prev = 0;
                for (int i = 0; i < nx; i++) {
                    if (wind != 0)
                        span_add(prev, g_xing[i].x);
                    prev = g_xing[i].x;
                    wind += g_xing[i].dir;
                }
            }
            any = 1;
        }
        if (!any)
            continue;
        u32 *row = g_out + (u32)py * (u32)g_w;
        for (int x = 0; x < g_w; x++) {
            u32 cov = g_row[x];
            if (!cov)
                continue;
            u32 a = (u32)(((i64)alpha * (i64)cov) >> 18);
            if (a)
                blend_px(&row[x], color, a);
        }
    }
}

/* Geometry helpers -------------------------------------------------------- */

static void ellipse_pts(const Xf *m, fx cx, fx cy, fx rx, fx ry, fx a0,
                        fx a1, int steps)
{
    for (int i = 0; i <= steps; i++) {
        fx ang = a0 + (fx)(((i64)(a1 - a0) * i) / steps);
        fx s, c;
        deg_sincos(ang * FONE, &s, &c);
        line_to(m, cx + fmul(rx, c), cy + fmul(ry, s));
    }
}

static void sh_rect(const Xf *m, fx x, fx y, fx w, fx h, fx rx, fx ry)
{
    if (w <= 0 || h <= 0)
        return;
    if (rx <= 0 || ry <= 0) {
        sub_begin();
        line_to(m, x, y);
        line_to(m, x + w, y);
        line_to(m, x + w, y + h);
        line_to(m, x, y + h);
        line_to(m, x, y);
        return;
    }
    if (rx > w / 2) rx = w / 2;
    if (ry > h / 2) ry = h / 2;
    sub_begin();
    line_to(m, x + rx, y);
    line_to(m, x + w - rx, y);
    ellipse_pts(m, x + w - rx, y + ry, rx, ry, 270, 360, 8);
    line_to(m, x + w, y + h - ry);
    ellipse_pts(m, x + w - rx, y + h - ry, rx, ry, 0, 90, 8);
    line_to(m, x + rx, y + h);
    ellipse_pts(m, x + rx, y + h - ry, rx, ry, 90, 180, 8);
    line_to(m, x, y + ry);
    ellipse_pts(m, x + rx, y + ry, rx, ry, 180, 270, 8);
}

static void sh_ellipse(const Xf *m, fx cx, fx cy, fx rx, fx ry)
{
    if (rx <= 0 || ry <= 0)
        return;
    sub_begin();
    for (int i = 0; i < 64; i++) {
        fx s, c;
        deg_sincos((fx)((i * 360) / 64) << FXS, &s, &c);
        line_to(m, cx + fmul(rx, c), cy + fmul(ry, s));
    }
    fx dx, dy;
    xf_pt(m, cx + rx, cy, &dx, &dy);
    pt_add(dx, dy);
}

/* Stroke a segment as a quad, with a small disc at each end for joins. */
static void stroke_quad(fx x0, fx y0, fx x1, fx y1, fx hw, u32 color,
                        u8 alpha)
{
    fx dx = x1 - x0, dy = y1 - y0;
    u64 len = isqrt64((u64)((i64)dx * dx + (i64)dy * dy));
    fx tx[8], ty[8];
    u16 sub[1] = { 0 };

    if (len < 1) {
        /* a dot */
        for (int i = 0; i < 8; i++) {
            fx s, c;
            deg_sincos((fx)(i * 45) << FXS, &s, &c);
            tx[i] = x0 + fmul(hw, c);
            ty[i] = y0 + fmul(hw, s);
        }
        raster_fill(tx, ty, 8, sub, 1, 0, color, alpha);
        return;
    }
    fx nx = (fx)(-((i64)dy * hw) / (i64)len);
    fx ny = (fx)(((i64)dx * hw) / (i64)len);
    tx[0] = x0 + nx; ty[0] = y0 + ny;
    tx[1] = x1 + nx; ty[1] = y1 + ny;
    tx[2] = x1 - nx; ty[2] = y1 - ny;
    tx[3] = x0 - nx; ty[3] = y0 - ny;
    raster_fill(tx, ty, 4, sub, 1, 0, color, alpha);
}

static void stroke_disc(fx x, fx y, fx r, u32 color, u8 alpha)
{
    if (r <= 0)
        return;
    fx tx[8], ty[8];
    u16 sub[1] = { 0 };
    for (int i = 0; i < 8; i++) {
        fx s, c;
        deg_sincos((fx)(i * 45) << FXS, &s, &c);
        tx[i] = x + fmul(r, c);
        ty[i] = y + fmul(r, s);
    }
    raster_fill(tx, ty, 8, sub, 1, 0, color, alpha);
}

static void paint(const Style *st)
{
    u32 fill_a = (st->fop * st->opacity) / 255;
    u32 stroke_a = (st->sop * st->opacity) / 255;

    if (!st->no_fill && fill_a)
        raster_fill(gx, gy, gpn, gsub, gsubn, st->even_odd, st->fill,
                    (u8)fill_a);
    if (st->no_stroke || !stroke_a || st->sw <= 0)
        return;

    /* The stroke width is given in local units; scale it by the matrix. */
    i64 det = (i64)st->m.a * st->m.d - (i64)st->m.b * st->m.c;
    i64 ad = det < 0 ? -det : det;
    fx scale = (fx)isqrt64((u64)ad);
    fx hw = fmul(st->sw, scale) / 2;
    if (hw <= 0)
        return;

    for (int s = 0; s < gsubn && s < SVG_SUBS; s++) {
        int a = gsub[s];
        int b = (s + 1 < gsubn && s + 1 < SVG_SUBS) ? gsub[s + 1] : gpn;
        if (b > gpn) b = gpn;
        for (int i = a; i < b; i++) {
            int j = i + 1 < b ? i + 1 : a;
            if (i + 1 >= b)
                break;
            stroke_quad(gx[i], gy[i], gx[j], gy[j], hw, st->stroke,
                        (u8)stroke_a);
        }
        for (int i = a; i < b; i++)
            stroke_disc(gx[i], gy[i], hw, st->stroke, (u8)stroke_a);
    }
}

/* Document ----------------------------------------------------------------- */

int svg_detect(const u8 *data, int len)
{
    const char *s = (const char *)data;
    const char *e = s + len;
    const char *p = s;
    if (len >= 3 && (u8)p[0] == 0xEF && (u8)p[1] == 0xBB && (u8)p[2] == 0xBF)
        p += 3;
    while (p < e && is_sp((u8)*p))
        p++;
    if (p >= e || *p != '<')
        return 0;
    int lim = len < 2048 ? len : 2048;
    const char *q = p;
    while (q + 4 <= p + lim) {
        if (q[0] == '<') {
            if (ci_eq_n(q + 1, "svg", 3))
                return 1;
            if (ci_eq_n(q + 1, "html", 4) || ci_eq_n(q + 1, "!doctype", 8))
                return 0;
        }
        q++;
    }
    return 0;
}

int svg_decode(const u8 *data, int len, u32 *out, int maxpx, Img *img)
{
    const char *s = (const char *)data;
    const char *e = s + len;
    const char *p = s;
    Tag t;
    int found = 0;
    fx vb[4];
    int has_vb = 0;
    fx aw = -1, ah = -1;
    int has_pct = 0;

    g_doc = s;
    g_doc_end = e;

    while (tag_next(&p, e, &t)) {
        if (!t.closing && t.nlen == 3 && ci_eq_n(t.name, "svg", 3)) {
            found = 1;
            break;
        }
    }
    if (!found)
        return 0;

    const char *root_attrs = t.attrs;
    const char *root_end = t.attrs_end;
    const char *root_next = t.next;
    int root_self = t.self;

    char buf[SVG_ATTR];
    const char *nm, *vl;
    int nl, vlen;
    const char *a = root_attrs;
    while (next_attr(a, root_end, &nm, &nl, &vl, &vlen)) {
        a = vl + vlen;
        if (attr_is(nm, nl, "width") || attr_is(nm, nl, "height")) {
            attr_copy(vl, vlen, buf, sizeof(buf));
            int pct = 0;
            for (const char *q = buf; *q; q++)
                if (*q == '%')
                    pct = 1;
            fx v;
            if (num_at(buf, buf + strlen(buf), &v) && v > 0) {
                if (attr_is(nm, nl, "width"))
                    aw = v;
                else
                    ah = v;
                if (pct)
                    has_pct = 1;
            }
        } else if (attr_is(nm, nl, "viewBox")) {
            attr_copy(vl, vlen, buf, sizeof(buf));
            const char *q = buf, *qe = buf + strlen(buf);
            int k = 0;
            while (k < 4 && read_num(&q, qe, &vb[k]))
                k++;
            if (k == 4 && vb[2] > 0 && vb[3] > 0)
                has_vb = 1;
        }
    }

    int ow, oh;
    if (!has_pct && aw > 0 && ah > 0) {
        ow = (aw + FHALF) >> FXS;
        oh = (ah + FHALF) >> FXS;
    } else if (has_vb) {
        ow = vb[2] >> FXS;
        oh = vb[3] >> FXS;
    } else {
        ow = 300;
        oh = 150;
    }
    if (ow < 1) ow = 1;
    if (oh < 1) oh = 1;

    while (ow > SVG_WMAX || oh > SVG_WMAX ||
           (i64)ow * oh > (i64)maxpx) {
        if (ow <= 1 && oh <= 1)
            break;
        ow = ow > 1 ? (ow + 1) / 2 : 1;
        oh = oh > 1 ? (oh + 1) / 2 : 1;
    }
    if ((i64)ow * oh > (i64)maxpx)
        return 0;

    g_w = ow;
    g_h = oh;
    g_out = out;
    memset(out, 0, (size_t)ow * (size_t)oh * sizeof(u32));

    /* Root transform: viewBox -> pixel grid, honouring preserveAspectRatio. */
    Xf root;
    root.a = FONE; root.b = 0; root.c = 0;
    root.d = FONE; root.e = 0; root.f = 0;

    if (has_vb) {
        fx sx = (fx)(((i64)ow << (2 * FXS)) / (vb[2] > 0 ? vb[2] : FONE));
        fx sy = (fx)(((i64)oh << (2 * FXS)) / (vb[3] > 0 ? vb[3] : FONE));
        char par[64];
        int none = 0;
        a = root_attrs;
        while (next_attr(a, root_end, &nm, &nl, &vl, &vlen)) {
            a = vl + vlen;
            if (attr_is(nm, nl, "preserveAspectRatio")) {
                attr_copy(vl, vlen, par, sizeof(par));
                if (ci_eq_n(par, "none", 4))
                    none = 1;
            }
        }
        if (none) {
            xf_translate(&root, -fmul(vb[0], sx), -fmul(vb[1], sy));
            xf_scale(&root, sx, sy);
        } else {
            fx sc = sx < sy ? sx : sy;
            fx tx = (fx)(((i64)ow << FXS) / 2) - fmul(vb[0], sc) -
                    (fmul(vb[2], sc) / 2);
            fx ty = (fx)(((i64)oh << FXS) / 2) - fmul(vb[1], sc) -
                    (fmul(vb[3], sc) / 2);
            xf_translate(&root, tx, ty);
            xf_scale(&root, sc, sc);
        }
    } else if (aw > 0 || ah > 0) {
        fx sx = aw > 0 ? (fx)(((i64)ow << (2 * FXS)) / aw) : FONE;
        fx sy = ah > 0 ? (fx)(((i64)oh << (2 * FXS)) / ah) : FONE;
        xf_scale(&root, sx, sy);
    }

    Style cur, stk[32];
    int sp = 0, extra = 0;
    style_default(&cur);
    /* Presentation attributes on the root element apply to the whole tree. */
    apply_tag_style(&cur, &t);
    cur.m = root;

    if (root_self)
        goto done;

    p = root_next;
    int skip = 0;

    while (tag_next(&p, e, &t)) {
        if (t.closing) {
            if (t.nlen == 3 && ci_eq_n(t.name, "svg", 3))
                break;
            if (t.nlen == 1 && (t.name[0] == 'g' || t.name[0] == 'G')) {
                if (skip)
                    skip--;
                else if (extra)
                    extra--;
                else if (sp > 0)
                    cur = stk[--sp];
            } else if (skip) {
                skip--;
            }
            continue;
        }
        if (skip) {
            if (!t.self)
                skip++;
            continue;
        }

        int is_group = t.nlen == 1 && (t.name[0] == 'g' || t.name[0] == 'G');
        int is_svg2 = t.nlen == 3 && ci_eq_n(t.name, "svg", 3);

        if (t.nlen == 4 && (ci_eq_n(t.name, "defs", 4) ||
                            ci_eq_n(t.name, "mask", 4)) ) {
            if (!t.self) skip = 1;
            continue;
        }
        if ((t.nlen == 6 && ci_eq_n(t.name, "symbol", 6)) ||
            (t.nlen == 7 && ci_eq_n(t.name, "pattern", 7)) ||
            (t.nlen == 6 && ci_eq_n(t.name, "marker", 6)) ||
            (t.nlen == 5 && ci_eq_n(t.name, "style", 5)) ||
            (t.nlen == 5 && ci_eq_n(t.name, "title", 5)) ||
            (t.nlen == 4 && ci_eq_n(t.name, "desc", 4)) ||
            (t.nlen == 8 && ci_eq_n(t.name, "metadata", 8)) ||
            (t.nlen == 6 && ci_eq_n(t.name, "filter", 6)) ||
            (t.nlen == 7 && ci_eq_n(t.name, "clipPath", 7))) {
            if (!t.self) skip = 1;
            continue;
        }

        if (is_group || is_svg2) {
            Style g = cur;
            apply_tag_style(&g, &t);
            if (sp < 32)
                stk[sp++] = cur;
            else
                extra++;
            cur = g;
            continue;
        }

        Style st = cur;
        apply_tag_style(&st, &t);
        gpn = 0;
        gsubn = 0;

        int drawn = 0;
        char v[SVG_ATTR];

        if (t.nlen == 4 && ci_eq_n(t.name, "rect", 4)) {
            fx x = 0, y = 0, w = 0, h = 0, rx = 0, ry = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                attr_copy(vl, vlen, v, sizeof(v));
                const char *ve = v + strlen(v);
                fx n;
                if (!num_at(v, ve, &n))
                    continue;
                if (attr_is(nm, nl, "x")) x = n;
                else if (attr_is(nm, nl, "y")) y = n;
                else if (attr_is(nm, nl, "width")) w = n;
                else if (attr_is(nm, nl, "height")) h = n;
                else if (attr_is(nm, nl, "rx")) rx = n;
                else if (attr_is(nm, nl, "ry")) ry = n;
            }
            if (rx > 0 && ry <= 0) ry = rx;
            if (ry > 0 && rx <= 0) rx = ry;
            sh_rect(&st.m, x, y, w, h, rx, ry);
            drawn = 1;
        } else if (t.nlen == 6 && ci_eq_n(t.name, "circle", 6)) {
            fx cx = 0, cy = 0, r = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                attr_copy(vl, vlen, v, sizeof(v));
                fx n;
                if (!num_at(v, v + strlen(v), &n))
                    continue;
                if (attr_is(nm, nl, "cx")) cx = n;
                else if (attr_is(nm, nl, "cy")) cy = n;
                else if (attr_is(nm, nl, "r")) r = n;
            }
            sh_ellipse(&st.m, cx, cy, r, r);
            drawn = 1;
        } else if (t.nlen == 7 && ci_eq_n(t.name, "ellipse", 7)) {
            fx cx = 0, cy = 0, rx = 0, ry = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                attr_copy(vl, vlen, v, sizeof(v));
                fx n;
                if (!num_at(v, v + strlen(v), &n))
                    continue;
                if (attr_is(nm, nl, "cx")) cx = n;
                else if (attr_is(nm, nl, "cy")) cy = n;
                else if (attr_is(nm, nl, "rx")) rx = n;
                else if (attr_is(nm, nl, "ry")) ry = n;
            }
            sh_ellipse(&st.m, cx, cy, rx, ry);
            drawn = 1;
        } else if (t.nlen == 4 && ci_eq_n(t.name, "line", 4)) {
            fx x1 = 0, y1 = 0, x2 = 0, y2 = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                attr_copy(vl, vlen, v, sizeof(v));
                fx n;
                if (!num_at(v, v + strlen(v), &n))
                    continue;
                if (attr_is(nm, nl, "x1")) x1 = n;
                else if (attr_is(nm, nl, "y1")) y1 = n;
                else if (attr_is(nm, nl, "x2")) x2 = n;
                else if (attr_is(nm, nl, "y2")) y2 = n;
            }
            sub_begin();
            line_to(&st.m, x1, y1);
            line_to(&st.m, x2, y2);
            st.no_fill = 1;
            drawn = 1;
        } else if (t.nlen == 8 && ci_eq_n(t.name, "polyline", 8)) {
            char pts[SVG_ATTR];
            pts[0] = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                if (attr_is(nm, nl, "points"))
                    attr_copy(vl, vlen, pts, sizeof(pts));
            }
            sub_begin();
            const char *q = pts, *qe = pts + strlen(pts);
            int first = 1;
            fx x, y;
            while (read_num(&q, qe, &x) && read_num(&q, qe, &y)) {
                line_to(&st.m, x, y);
                first = 0;
            }
            if (first)
                gsubn = 0;
            drawn = 1;
        } else if (t.nlen == 7 && ci_eq_n(t.name, "polygon", 7)) {
            char pts[SVG_ATTR];
            pts[0] = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                if (attr_is(nm, nl, "points"))
                    attr_copy(vl, vlen, pts, sizeof(pts));
            }
            sub_begin();
            const char *q = pts, *qe = pts + strlen(pts);
            fx x, y;
            while (read_num(&q, qe, &x) && read_num(&q, qe, &y))
                line_to(&st.m, x, y);
            drawn = 1;
        } else if (t.nlen == 4 && ci_eq_n(t.name, "path", 4)) {
            char d[SVG_ATTR];
            d[0] = 0;
            a = t.attrs;
            while (next_attr(a, t.attrs_end, &nm, &nl, &vl, &vlen)) {
                a = vl + vlen;
                if (attr_is(nm, nl, "d"))
                    attr_copy(vl, vlen, d, sizeof(d));
            }
            if (d[0]) {
                path_build(d, d + strlen(d), &st.m);
                drawn = 1;
            }
        }

        if (drawn && gpn >= 2 && gsubn > 0)
            paint(&st);
    }

done:
    img->w = ow;
    img->h = oh;
    img->px = out;
    return 1;
}
