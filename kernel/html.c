/* ReverticalOS HTML + CSS engine
 *
 *   html_layout(src, len, width)
 *
 * Parses a document and produces a display list of styled lines.  The
 * supported subset is deliberately small but it is a real layout engine:
 *
 *   - block and inline formatting, with the standard block elements
 *   - whitespace collapsing, <pre>, <br>, <hr>, lists with bullets and
 *     numbers, tables as rows, images as their alt text, form fields as
 *     boxed labels
 *   - a CSS cascade over tag, class and id selectors (plus inline style=)
 *     covering colour, background, font size/weight, text alignment,
 *     margins, padding, borders, line height and display:none
 *   - links, including relative hrefs resolved by the browser
 *
 * Memory is entirely static and every table is capped, so a malformed or
 * hostile page cannot run the kernel out of memory.
 */

#include "html.h"
#include "gfx.h"
#include "font.h"
#include "res.h"
#include "string.h"

HtmlPage html_page;

#define CSS_SRC_MAX     (320 * 1024)
#define CSS_RULE_MAX     3072
#define CSS_SEL_MAX      208
#define CSS_DECL_MAX     1152
#define CSS_VAR_MAX      256
#define CSS_VAR_NAME     28
#define CSS_VAR_VAL      120
#define TAG_MAX           48
#define WORD_MAX         240

#define DEFAULT_INK   0xFF24304Au
#define DEFAULT_LINK  0xFF1A5FD0u
#define DEFAULT_RULE  0xFFD6DEECu

/* ------------------------------------------------------------------------- */
/*  Fonts                                                                     */
/* ------------------------------------------------------------------------- */
static const FontDef *const font_tab[HTML_FONT_COUNT] = {
    &g_font_ui13, &g_font_ui15sb, &g_font_ui15, &g_font_title19
};

const FontDef *html_font(int id)
{
    if (id >= HTML_FONT_CUSTOM) {
        const FontDef *d = font_def(id - HTML_FONT_CUSTOM + 1);
        if (d)
            return d;
        id = HTML_FONT_BODY;
    }
    if (id < 0 || id >= HTML_FONT_COUNT)
        id = HTML_FONT_BODY;
    return font_tab[id];
}

int html_font_ascent(int id)
{
    return html_font(id)->ascent;
}

int html_font_height(int id)
{
    return html_font(id)->line_height;
}

/* ------------------------------------------------------------------------- */
/*  Character helpers                                                         */
/* ------------------------------------------------------------------------- */
static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static int is_digit(char c) { return c >= '0' && c <= '9'; }

static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static char upper_c(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static int ci_eqn(const char *a, int an, const char *b)
{
    int i = 0;
    for (; i < an; i++) {
        if (!b[i])
            return 0;
        if (lower_c(a[i]) != lower_c(b[i]))
            return 0;
    }
    return b[an] == 0;
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b)
            return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static int ci_has(const char *hay, int n, const char *needle)
{
    int nl = (int)strlen(needle);
    for (int i = 0; i + nl <= n; i++) {
        int k = 0;
        while (k < nl && lower_c(hay[i + k]) == lower_c(needle[k]))
            k++;
        if (k == nl)
            return 1;
    }
    return 0;
}

static int find_tag_end(const char *s, int i, int len)
{
    char quote = 0;
    while (i < len) {
        char c = s[i];
        if (quote) {
            if (c == quote)
                quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            return i;
        }
        i++;
    }
    return len - 1;
}

static int find_ci(const char *s, int from, int len, const char *needle)
{
    int nl = (int)strlen(needle);
    for (int i = from; i + nl <= len; i++) {
        int k = 0;
        while (k < nl && lower_c(s[i + k]) == lower_c(needle[k]))
            k++;
        if (k == nl)
            return i;
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/*  Text measurement                                                          */
/* ------------------------------------------------------------------------- */
static int text_w(int font, const char *s)
{
    return gfx_text_width(font_tab[font], s, 0);
}

static int measure_n(int font, const char *s, int n)
{
    static char buf[WORD_MAX + 4];
    if (n > WORD_MAX)
        n = WORD_MAX;
    for (int i = 0; i < n; i++)
        buf[i] = s[i];
    buf[n] = 0;
    return text_w(font, buf);
}

/* Number of leading characters of s that fit in ``avail`` pixels. */
static int fit_prefix(int font, const char *s, int n, int avail)
{
    static char buf[WORD_MAX + 4];
    int k = 0;
    if (n > WORD_MAX)
        n = WORD_MAX;
    while (k < n) {
        for (int i = 0; i <= k; i++)
            buf[i] = s[i];
        buf[k + 1] = 0;
        if (text_w(font, buf) > avail)
            break;
        k++;
    }
    return k > 0 ? k : 1;
}

/* ------------------------------------------------------------------------- */
/*  Colours                                                                   */
/* ------------------------------------------------------------------------- */
static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int color_name(const char *v, int n, u32 *out)
{
    static const struct { const char *n; u32 c; } names[] = {
        { "black", 0x000000u }, { "white", 0xFFFFFFu },
        { "red", 0xD32F2Fu },   { "green", 0x2E7D32u },
        { "blue", 0x1565C0u },  { "yellow", 0xF9D51Bu },
        { "orange", 0xEF6C00u },{ "purple", 0x6A1B9Au },
        { "gray", 0x757575u },  { "grey", 0x757575u },
        { "silver", 0xC0C0C0u },{ "maroon", 0x7B1FA2u },
        { "olive", 0x827717u }, { "lime", 0xC6FF00u },
        { "aqua", 0x00BCD4u },  { "cyan", 0x00BCD4u },
        { "teal", 0x00796Bu },  { "navy", 0x0D2B6Bu },
        { "fuchsia", 0xD000B0u }, { "magenta", 0xD000B0u },
        { "pink", 0xE91E63u },  { "brown", 0x795548u },
        { "gold", 0xD4A017u },  { "beige", 0xF5F5DCu },
        { "ivory", 0xFFFFF0u }, { "khaki", 0xC3B091u },
        { "crimson", 0xB71C1Cu }, { "violet", 0x8A5CFFu },
        { "indigo", 0x3949ABu },{ "tan", 0xD2B48Cu },
        { "dimgray", 0x696969u }, { "dimgrey", 0x696969u },
        { "darkgray", 0xA9A9A9u }, { "darkgrey", 0xA9A9A9u },
        { "lightgray", 0xD3D3D3u }, { "lightgrey", 0xD3D3D3u },
        { "whitesmoke", 0xF5F5F5u }, { "gainsboro", 0xDCDCDCu },
        { "lightblue", 0xADD8E6u }, { "skyblue", 0x87CEEBu },
        { "steelblue", 0x4682B4u }, { "royalblue", 0x4169E1u },
        { "darkblue", 0x00008Bu }, { "darkgreen", 0x006400u },
        { "darkred", 0x8B0000u }, { "coral", 0xFF7F50u },
        { "salmon", 0xFA8072u }, { "tomato", 0xFF6347u },
        { "rebeccapurple", 0x663399u }, { "aliceblue", 0xF0F8FFu },
        { "cornflowerblue", 0x6495EDu }, { "slategray", 0x708090u },
        { "slategrey", 0x708090u }, { "charcoal", 0x36454Fu },
        { "transparent", 0xFFFFFFFFu },
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (ci_eqn(v, n, names[i].n)) {
            *out = names[i].c == 0xFFFFFFFFu ? 0x00FFFFFFu
                                              : (0xFF000000u | names[i].c);
            return 1;
        }
    }
    return 0;
}

static int color_hex4(int d)
{
    return d * 17;
}

static int c8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static int hsl_to_rgb(int h, int s, int l, int *r, int *g, int *b)
{
    h %= 360;
    if (h < 0) h += 360;
    if (s < 0) s = 0;
    if (s > 100) s = 100;
    if (l < 0) l = 0;
    if (l > 100) l = 100;
    int d = 2 * l - 255;
    if (d < 0) d = -d;
    int c = (255 - d) * s / 100;
    int hm = h % 120;
    int x = hm < 60 ? c * hm / 60 : c * (120 - hm) / 60;
    int m = l * 255 / 100 - c / 2;
    int r1 = 0, g1 = 0, b1 = 0;
    switch (h / 60) {
    case 0: r1 = c; g1 = x; b1 = 0; break;
    case 1: r1 = x; g1 = c; b1 = 0; break;
    case 2: r1 = 0; g1 = c; b1 = x; break;
    case 3: r1 = 0; g1 = x; b1 = c; break;
    case 4: r1 = x; g1 = 0; b1 = c; break;
    default: r1 = c; g1 = 0; b1 = x; break;
    }
    *r = c8(r1 + m);
    *g = c8(g1 + m);
    *b = c8(b1 + m);
    return 1;
}

/* Parse an rgb()/rgba()/hsl()/hsla() colour.  Accepts both the comma form
   and the modern space-separated form with an optional / alpha.  Components
   are read as thousandths so fractional alpha such as 0.06 is exact enough. */
static int color_func(const char *v, int n, int *r, int *g, int *b, int *a)
{
    int hsl = (lower_c(v[0]) == 'h');
    int p = 0;
    while (p < n && v[p] != '(')
        p++;
    if (p >= n)
        return 0;
    p++;
    int val[4], pct[4], cnt = 0;
    while (p < n && cnt < 4) {
        while (p < n && (is_space(v[p]) || v[p] == ',' || v[p] == '/'))
            p++;
        if (p >= n || v[p] == ')')
            break;
        int neg = 0;
        if (v[p] == '-') { neg = 1; p++; }
        else if (v[p] == '+') p++;
        int whole = 0, frac = 0, fdiv = 1;
        while (p < n && is_digit(v[p]))
            whole = whole * 10 + (v[p++] - '0');
        if (p < n && v[p] == '.') {
            p++;
            while (p < n && is_digit(v[p])) {
                if (fdiv < 1000) {
                    frac = frac * 10 + (v[p] - '0');
                    fdiv *= 10;
                }
                p++;
            }
        }
        int fixed = whole * 1000 + frac * 1000 / fdiv;
        if (neg)
            fixed = -fixed;
        int pcf = 0;
        if (p < n && v[p] == '%') { pcf = 1; p++; }
        else if (p < n && lower_c(v[p]) == 'd' &&
                 p + 2 < n && lower_c(v[p + 1]) == 'e' &&
                 lower_c(v[p + 2]) == 'g') {
            p += 3;
        }
        val[cnt] = fixed;
        pct[cnt] = pcf;
        cnt++;
    }
    if (cnt < 3)
        return 0;
    if (hsl) {
        int hv = val[0] / 1000;
        if (pct[0])
            hv = hv * 360 / 100;
        int sv = val[1] / 1000;
        int lv = val[2] / 1000;
        int rr, gg, bb;
        hsl_to_rgb(hv, sv, lv, &rr, &gg, &bb);
        *r = rr; *g = gg; *b = bb;
    } else {
        int comp[3];
        for (int i = 0; i < 3; i++) {
            if (pct[i])
                comp[i] = (val[i] * 255 + 50000) / 100000;
            else
                comp[i] = (val[i] + 500) / 1000;
            comp[i] = c8(comp[i]);
        }
        *r = comp[0]; *g = comp[1]; *b = comp[2];
    }
    int av = 255;
    if (cnt >= 4) {
        if (pct[3])
            av = (val[3] * 255 + 50000) / 100000;
        else
            av = (val[3] * 255 + 500) / 1000;
        av = c8(av);
    }
    *a = av;
    return 1;
}

static int color_parse(const char *v, int n, u32 *out)
{
    int i = 0;
    while (i < n && is_space(v[i])) i++;
    while (n > i && is_space(v[n - 1])) n--;
    if (i >= n)
        return 0;
    if (v[i] == '#') {
        i++;
        int digits = n - i;
        int h[8], hn = 0;
        while (i < n && hn < 8) {
            int d = hex_val(v[i++]);
            if (d < 0)
                break;
            h[hn++] = d;
        }
        if (hn == 3 || hn == 4) {
            u32 alpha = hn == 4 ? (u32)color_hex4(h[3]) : 0xFFu;
            *out = (alpha << 24) | ((u32)color_hex4(h[0]) << 16) |
                   ((u32)color_hex4(h[1]) << 8) | (u32)color_hex4(h[2]);
            return 1;
        }
        if (hn == 6 || hn == 8) {
            u32 alpha = hn == 8 ? (u32)(h[6] * 16 + h[7]) : 0xFFu;
            *out = (alpha << 24) | ((u32)h[0] << 20) | ((u32)h[1] << 16) |
                   ((u32)h[2] << 12) | ((u32)h[3] << 8) |
                   ((u32)h[4] << 4) | (u32)h[5];
            return 1;
        }
        (void)digits;
        return 0;
    }
    if ((ci_eqn(v + i, 3, "rgb") || ci_eqn(v + i, 3, "hsl")) &&
        i + 3 < n && (v[i + 3] == '(' || v[i + 3] == 'a' ||
                      (i + 4 < n && lower_c(v[i + 4]) == '('))) {
        /* The slice is not NUL terminated, so copy it for the helper. */
        char tmp[64];
        int k = 0;
        for (int q = i; q < n && k < 63; q++)
            tmp[k++] = v[q];
        tmp[k] = 0;
        int r, g, b, a;
        if (color_func(tmp, k, &r, &g, &b, &a)) {
            *out = ((u32)a << 24) | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
            return 1;
        }
        return 0;
    }
    return color_name(v + i, n - i, out);
}

/* Layout width, needed while resolving percentage lengths. */
static int W_REF;

/* The page's URL, for resolving the resources a style names. */
static char g_base[HTML_URL_MAX];
static char g_css_base[HTML_URL_MAX];

/* ------------------------------------------------------------------------- */
/*  Computed style                                                            */
/* ------------------------------------------------------------------------- */
typedef struct {
    u32 color, bg, border;
    u16 margin_top, margin_bottom, margin_l, margin_r;
    u16 pad_l, pad_r, pad_t, pad_b;
    u16 indent;
    u16 max_w, min_w;
    u16 line_h;
    u16 line_h_mul;  /* unitless multiplier or percentage, fixed 1/256 */
    u8  line_h_pct;  /* line_h_mul is a percentage of the font size */
    u16 radius;
    u16 font_px;
    u8  font;        /* 0 body 13 px, 2 large 15 px, 3 title 19 px */
    u8  bold;
    u8  align;
    u8  underline;
    u8  link;
    u8  pre;
    u8  nowrap;
    u8  hidden;
    u8  box;
    u8  has_bg;
    u8  inline_bg;   /* background painted behind the text runs */
    u8  row;         /* display:flex container */
    u8  iblock;      /* display:inline/inline-block */
    u8  has_border;
    u8  bsides;      /* 1 top, 2 bottom, 4 left, 8 right */
    u8  family;      /* 0 = built-in face, else a loaded web font */
    u16 w, h;        /* explicit width and height, 0 = from content */
    u16 min_h, max_h;
    u16 bg_img;      /* 1-based resource image painted as a background */
    u8  center;      /* margin-left/right: auto */
    u8  hide_text;   /* text-indent: -9999px, or font-size: 0 */
    u8  blockify;    /* display:block on a tag that is inline by default */
    u8  abs;         /* position:absolute/fixed: out of the flow */
    u8  border_box;  /* box-sizing: border-box */
    u8  transform;   /* 0 none, 1 uppercase, 2 lowercase, 3 capitalize */
    u16 shift;       /* horizontal offset added by the enclosing boxes */
} Style;

static int eff_font(const Style *s)
{
    if (s->family)
        return HTML_FONT_CUSTOM + s->family - 1;
    if (s->font >= HTML_FONT_TITLE)
        return HTML_FONT_TITLE;
    if (s->bold)
        return HTML_FONT_BOLD;
    return s->font == HTML_FONT_LARGE ? HTML_FONT_LARGE : HTML_FONT_BODY;
}

static void style_base(Style *s)
{
    memset(s, 0, sizeof(*s));
    s->color = DEFAULT_INK;
    s->bg = 0xFFFFFFFFu;
    s->border = DEFAULT_RULE;
    s->font = HTML_FONT_BODY;
    s->font_px = 13;
    s->align = HTML_ALIGN_LEFT;
}

/* Block boxes do not inherit their parent's block properties. */
static void block_reset(Style *s)
{
    s->margin_top = 0;
    s->margin_bottom = 0;
    s->margin_l = 0;
    s->margin_r = 0;
    s->w = 0;
    s->h = 0;
    s->min_w = 0;
    s->min_h = 0;
    s->max_h = 0;
    s->center = 0;
    s->bg_img = 0;
    s->pad_l = 0;
    s->pad_r = 0;
    s->pad_t = 0;
    s->pad_b = 0;
    s->max_w = 0;
    s->line_h = 0;
    s->radius = 0;
    s->nowrap = 0;
    s->border_box = 0;
    s->has_bg = 0;
    s->has_border = 0;
    s->bsides = 0;
    s->bg = 0xFFFFFFFFu;
    s->border = DEFAULT_RULE;
}

static const char *g_src;

typedef struct {
    char name[10];
    char cls[64];
    char id[32];
    Style st;
    u8  is_block;
    u8  row;
    u8  list_kind;    /* 0 none, 1 ul, 2 ol */
    u16 list_i;
    u16 block_id;
    int w_ref;        /* the layout width this element was entered with */
    u16 var_mark;     /* custom-property pool mark at entry */
    u16 child_count;  /* element children opened so far */
    int attr_off;     /* source offset of the attribute string */
    int attr_len;
} TagEnt;

static TagEnt stack[TAG_MAX];
static int sp;

/* Source attribute slice for the element currently being styled. */
static int g_new_attr_off, g_new_attr_len;
static int g_new_child_idx;
static u16 g_new_var_mark;

/* ------------------------------------------------------------------------- */
/*  CSS custom properties                                                     */
/* ------------------------------------------------------------------------- */
typedef struct {
    char name[CSS_VAR_NAME];
    char val[CSS_VAR_VAL];
    u8 nlen, vlen;
} CssVar;

static CssVar css_vars[CSS_VAR_MAX];
static int css_var_count;

static void var_set(const char *name, int nl, const char *val, int vl)
{
    while (nl > 0 && is_space(name[0])) { name++; nl--; }
    while (nl > 0 && is_space(name[nl - 1])) nl--;
    while (vl > 0 && is_space(val[0])) { val++; vl--; }
    while (vl > 0 && is_space(val[vl - 1])) vl--;
    if (nl < 3 || nl >= CSS_VAR_NAME || name[0] != '-' || name[1] != '-')
        return;
    if (css_var_count >= CSS_VAR_MAX)
        return;
    CssVar *v = &css_vars[css_var_count++];
    int n = nl < CSS_VAR_NAME - 1 ? nl : CSS_VAR_NAME - 1;
    int m = vl < CSS_VAR_VAL - 1 ? vl : CSS_VAR_VAL - 1;
    for (int i = 0; i < n; i++) v->name[i] = name[i];
    v->name[n] = 0;
    v->nlen = (u8)n;
    for (int i = 0; i < m; i++) v->val[i] = val[i];
    v->val[m] = 0;
    v->vlen = (u8)m;
}

static int var_find(const char *name, int nl, char *out, int max)
{
    /* Names are compared case-sensitively, as CSS requires. */
    for (int i = css_var_count - 1; i >= 0; i--) {
        CssVar *v = &css_vars[i];
        if (v->nlen != nl)
            continue;
        int k = 0;
        while (k < nl && v->name[k] == name[k]) k++;
        if (k != nl)
            continue;
        int m = v->vlen;
        if (m > max - 1) m = max - 1;
        for (int q = 0; q < m; q++) out[q] = v->val[q];
        out[m] = 0;
        return m;
    }
    return -1;
}

/* Expand every var(--name[, fallback]) in a declaration value.  Returns 0
   when a referenced property has no value and no fallback, in which case the
   declaration is invalid and must be dropped. */
static int expand_vars_rec(const char *in, int n, char *out, int max,
                           int depth)
{
    if (depth > 8)
        return 0;
    int o = 0;
    int i = 0;
    while (i < n) {
        if (i + 3 < n && lower_c(in[i]) == 'v' &&
            lower_c(in[i + 1]) == 'a' && lower_c(in[i + 2]) == 'r') {
            int k = i + 3;
            while (k < n && is_space(in[k])) k++;
            if (k < n && in[k] == '(') {
                int ns = ++k;
                int name_e = k;
                while (k < n && in[k] != ',' && in[k] != ')') {
                    if (!is_space(in[k])) name_e = k + 1;
                    k++;
                }
                int name_len = name_e - ns;
                int has_fb = 0;
                int fb_s = 0, fb_e = 0;
                int depth_p = 1;
                while (k < n) {
                    if (in[k] == '(') depth_p++;
                    else if (in[k] == ')') {
                        depth_p--;
                        if (depth_p == 0)
                            break;
                    } else if (in[k] == ',' && depth_p == 1 && !has_fb) {
                        has_fb = 1;
                        fb_s = k + 1;
                    }
                    if (has_fb) fb_e = k + 1;
                    k++;
                }
                int close = k;
                if (close > fb_e) fb_e = close;
                if (has_fb) {
                    /* fb_e was updated to include the comma unless the
                       fallback was empty; recompute cleanly below. */
                    fb_e = close;
                }
                char buf[CSS_VAR_VAL];
                int vl = name_len > 0 ? var_find(in + ns, name_len, buf,
                                                 sizeof(buf)) : -1;
                if (vl >= 0) {
                    if (!expand_vars_rec(buf, vl, out + o, max - o, depth + 1))
                        return 0;
                    o = (int)strlen(out);
                } else if (has_fb) {
                    int fs = fb_s;
                    int fe = fb_e;
                    while (fs < fe && is_space(in[fs])) fs++;
                    while (fe > fs && is_space(in[fe - 1])) fe--;
                    if (fs < fe) {
                        char tmp[CSS_VAR_VAL];
                        int tl = fe - fs;
                        if (tl > (int)sizeof(tmp) - 1) tl = (int)sizeof(tmp) - 1;
                        for (int q = 0; q < tl; q++) tmp[q] = in[fs + q];
                        tmp[tl] = 0;
                        char exp[CSS_VAR_VAL];
                        if (!expand_vars_rec(tmp, tl, exp, sizeof(exp),
                                             depth + 1))
                            return 0;
                        int el = (int)strlen(exp);
                        for (int q = 0; q < el && o < max - 1; q++)
                            out[o++] = exp[q];
                    }
                } else {
                    return 0;
                }
                i = close < n ? close + 1 : n;
                continue;
            }
        }
        if (o < max - 1)
            out[o++] = in[i];
        i++;
    }
    out[o] = 0;
    return 1;
}

static int expand_vars(const char *in, int n, char *out, int max)
{
    return expand_vars_rec(in, n, out, max, 0);
}

/* ------------------------------------------------------------------------- */
/*  CSS rules                                                                 */
/* ------------------------------------------------------------------------- */
typedef struct {
    char sel[CSS_SEL_MAX];
    char decl[CSS_DECL_MAX];
    u16 slen, dlen;
    u16 spec;
    u8  important;
} CssRule;

static CssRule css_rules[CSS_RULE_MAX];
static int css_count;

static char css_src[CSS_SRC_MAX];
static int css_src_len;

static int size_to_font(int px)
{
    if (px >= 20) return HTML_FONT_TITLE;
    if (px >= 15) return HTML_FONT_LARGE;
    return HTML_FONT_BODY;
}

/* ------------------------------------------------------------------------- */
/*  Length expressions: px/em/rem/%/vw/vh/pt, calc(), min(), max(), clamp()  */
/* ------------------------------------------------------------------------- */
#define LEN_SCALE 256
static int VW_REF = 800;
static int VH_REF = 720;

typedef struct {
    const char *s;
    int n;
    int i;
    int em;
    int pct;
    int ok;
    int depth;
} LenP;

static void lp_skip(LenP *p)
{
    while (p->i < p->n && is_space(p->s[p->i]))
        p->i++;
}

static i64 lp_expr(LenP *p);

static int parse_len_fixed(const char *v, int n, int em, int pct, i64 *out);

static i64 lp_number(LenP *p, int *is_num)
{
    int s = p->i;
    while (p->i < p->n && is_digit(p->s[p->i])) p->i++;
    i64 whole = 0;
    for (int i = s; i < p->i; i++)
        whole = whole * 10 + (p->s[i] - '0');
    i64 frac = 0, fdiv = 1;
    if (p->i < p->n && p->s[p->i] == '.') {
        p->i++;
        while (p->i < p->n && is_digit(p->s[p->i])) {
            if (fdiv < 10000) {
                frac = frac * 10 + (p->s[p->i] - '0');
                fdiv *= 10;
            }
            p->i++;
        }
    }
    *is_num = p->i > s || (p->i > s && p->s[s] == '.');
    if (p->i == s)
        return 0;
    return whole * LEN_SCALE + frac * LEN_SCALE / fdiv;
}

static i64 lp_value_after_number(LenP *p, i64 raw)
{
    lp_skip(p);
    char unit[8];
    int un = 0;
    if (p->i < p->n && p->s[p->i] == '%') {
        p->i++;
        return raw * p->pct / 100;
    }
    while (p->i < p->n && ((lower_c(p->s[p->i]) >= 'a' &&
                            lower_c(p->s[p->i]) <= 'z') || un < 6)) {
        char c = lower_c(p->s[p->i]);
        if (c < 'a' || c > 'z')
            break;
        if (un < 7)
            unit[un++] = c;
        p->i++;
    }
    unit[un] = 0;
    if (un == 0)
        return raw;                      /* unitless number: scaled by 256 */
    if (str_eq(unit, "px"))
        return raw;
    if (str_eq(unit, "em"))
        return raw * p->em;
    if (str_eq(unit, "rem"))
        return raw * 16;
    if (str_eq(unit, "pt"))
        return raw * 4 / 3;
    if (str_eq(unit, "pc"))
        return raw * 16;
    if (str_eq(unit, "in"))
        return raw * 96;
    if (str_eq(unit, "cm"))
        return raw * 9600 / 254;
    if (str_eq(unit, "mm"))
        return raw * 960 / 254;
    if (str_eq(unit, "q"))
        return raw * 240 / 254;
    if (str_eq(unit, "vw") || str_eq(unit, "svw") ||
        str_eq(unit, "lvw") || str_eq(unit, "dvw"))
        return raw * VW_REF / 100;
    if (str_eq(unit, "vh") || str_eq(unit, "svh") ||
        str_eq(unit, "lvh") || str_eq(unit, "dvh"))
        return raw * VH_REF / 100;
    if (str_eq(unit, "vmin"))
        return raw * (VW_REF < VH_REF ? VW_REF : VH_REF) / 100;
    if (str_eq(unit, "vmax"))
        return raw * (VW_REF > VH_REF ? VW_REF : VH_REF) / 100;
    if (str_eq(unit, "ch") || str_eq(unit, "ex"))
        return raw * p->em / 2;
    p->ok = 0;
    return 0;
}

static i64 lp_atom(LenP *p)
{
    lp_skip(p);
    if (p->i >= p->n) {
        p->ok = 0;
        return 0;
    }
    char c = p->s[p->i];
    if (c == '(') {
        p->i++;
        i64 v = lp_expr(p);
        lp_skip(p);
        if (p->i < p->n && p->s[p->i] == ')') p->i++;
        else p->ok = 0;
        return v;
    }
    if (c == '+' || c == '-') {
        p->i++;
        i64 v = lp_atom(p);
        return c == '-' ? -v : v;
    }
    if (is_digit(c) || c == '.') {
        int is_num = 0;
        i64 raw = lp_number(p, &is_num);
        if (!is_num) {
            p->ok = 0;
            return 0;
        }
        return lp_value_after_number(p, raw);
    }
    if ((lower_c(c) >= 'a' && lower_c(c) <= 'z') || c == '_') {
        int ns = p->i;
        while (p->i < p->n &&
               ((lower_c(p->s[p->i]) >= 'a' && lower_c(p->s[p->i]) <= 'z') ||
                is_digit(p->s[p->i]) || p->s[p->i] == '-'))
            p->i++;
        char name[24];
        int nl = p->i - ns;
        if (nl > 23) nl = 23;
        for (int i = 0; i < nl; i++) name[i] = lower_c(p->s[ns + i]);
        name[nl] = 0;
        lp_skip(p);
        if (p->i >= p->n || p->s[p->i] != '(') {
            p->ok = 0;                   /* auto, none, inherit... */
            return 0;
        }
        p->i++;
        if (p->depth > 12) {
            p->ok = 0;
            return 0;
        }
        p->depth++;
        if (str_eq(name, "calc")) {
            i64 v = lp_expr(p);
            lp_skip(p);
            if (p->i < p->n && p->s[p->i] == ')') p->i++;
            else p->ok = 0;
            p->depth--;
            return v;
        }
        if (str_eq(name, "min") || str_eq(name, "max")) {
            i64 v = lp_expr(p);
            int is_max = name[1] == 'a';
            while (p->ok) {
                lp_skip(p);
                if (p->i < p->n && p->s[p->i] == ',') {
                    p->i++;
                    i64 w = lp_expr(p);
                    if (is_max ? (w > v) : (w < v)) v = w;
                } else {
                    break;
                }
            }
            lp_skip(p);
            if (p->i < p->n && p->s[p->i] == ')') p->i++;
            else p->ok = 0;
            p->depth--;
            return v;
        }
        if (str_eq(name, "clamp")) {
            i64 lo = lp_expr(p);
            lp_skip(p);
            if (p->i < p->n && p->s[p->i] == ',') p->i++; else p->ok = 0;
            i64 v = lp_expr(p);
            lp_skip(p);
            if (p->i < p->n && p->s[p->i] == ',') p->i++; else p->ok = 0;
            i64 hi = lp_expr(p);
            if (v < lo) v = lo;
            if (v > hi) v = hi;
            lp_skip(p);
            if (p->i < p->n && p->s[p->i] == ')') p->i++;
            else p->ok = 0;
            p->depth--;
            return v;
        }
        if (str_eq(name, "env")) {
            /* Consume the whole argument; the safe-area fallback (if any)
               is used, and without one the inset is zero. */
            int arg_s = p->i;
            int d = 1;
            int comma = -1;
            while (p->i < p->n && d > 0) {
                if (p->s[p->i] == '(') d++;
                else if (p->s[p->i] == ')') {
                    d--;
                    if (d == 0) break;
                } else if (p->s[p->i] == ',' && d == 1 && comma < 0) {
                    comma = p->i;
                }
                p->i++;
            }
            int arg_e = p->i;
            if (p->i < p->n) p->i++;
            p->depth--;
            if (comma >= 0 && comma + 1 < arg_e) {
                i64 v = 0;
                if (parse_len_fixed(p->s + comma + 1, arg_e - comma - 1,
                                    p->em, p->pct, &v))
                    return v;
            }
            (void)arg_s;
            return 0;
        }
        /* An unknown function is not a length. */
        p->ok = 0;
        p->depth--;
        return 0;
    }
    p->ok = 0;
    return 0;
}

static i64 lp_term(LenP *p)
{
    i64 v = lp_atom(p);
    for (;;) {
        lp_skip(p);
        if (p->i >= p->n)
            break;
        char c = p->s[p->i];
        if (c != '*' && c != '/')
            break;
        p->i++;
        i64 r = lp_atom(p);
        if (c == '*')
            v = v * r / LEN_SCALE;
        else {
            if (r == 0) { p->ok = 0; break; }
            v = v * LEN_SCALE / r;
        }
    }
    return v;
}

static i64 lp_expr(LenP *p)
{
    i64 v = lp_term(p);
    for (;;) {
        lp_skip(p);
        if (p->i >= p->n)
            break;
        char c = p->s[p->i];
        if (c != '+' && c != '-')
            break;
        p->i++;
        i64 r = lp_term(p);
        if (c == '+') v += r;
        else v -= r;
    }
    return v;
}

static int parse_len_fixed(const char *v, int n, int em, int pct, i64 *out)
{
    LenP p;
    p.s = v;
    p.n = n;
    p.i = 0;
    p.em = em > 0 ? em : 13;
    p.pct = pct;
    p.ok = 1;
    p.depth = 0;
    lp_skip(&p);
    if (p.i >= p.n)
        return 0;
    i64 val = lp_expr(&p);
    lp_skip(&p);
    if (!p.ok || p.i < p.n)
        return 0;
    *out = val;
    return 1;
}

static int parse_len_ctx(const char *v, int n, int em, int pct, int *out)
{
    i64 fixed;
    if (!parse_len_fixed(v, n, em, pct, &fixed))
        return 0;
    i64 px = fixed >= 0 ? (fixed + LEN_SCALE / 2) / LEN_SCALE
                        : (fixed - LEN_SCALE / 2) / LEN_SCALE;
    if (px > 100000) px = 100000;
    if (px < -100000) px = -100000;
    *out = (int)px;
    return 1;
}

/* Parse up to four lengths (the CSS margin/padding shorthand), keeping
   parenthesised expressions such as calc(100% - 8px) together. */
static int parse_lens_ctx(const char *v, int n, int em, int pct, int *out,
                          int maxn)
{
    int i = 0, c = 0;
    while (i < n && c < maxn) {
        while (i < n && (is_space(v[i]) || v[i] == ',')) i++;
        if (i >= n)
            break;
        int s0 = i;
        int depth = 0;
        while (i < n) {
            char ch = v[i];
            if (ch == '(') depth++;
            else if (ch == ')' && depth > 0) depth--;
            else if (depth == 0 && (is_space(ch) || ch == ','))
                break;
            i++;
        }
        int px;
        if (parse_len_ctx(v + s0, i - s0, em, pct, &px))
            out[c++] = px;
    }
    return c;
}

static int ends_ci(const char *s, int n, const char *tail)
{
    int tl = (int)strlen(tail);
    if (n < tl)
        return 0;
    for (int i = 0; i < tl; i++)
        if (lower_c(s[n - tl + i]) != lower_c(tail[i]))
            return 0;
    return 1;
}

/* Pull the first url(...) out of a declaration.  Vector art is skipped: the
   decoders are raster, and rules that offer a PNG first keep it. */
static int url_scan(const char *v, int n, char *out, int max)
{
    for (int i = 0; i + 4 < n; i++) {
        if (lower_c(v[i]) != 'u' || lower_c(v[i + 1]) != 'r' ||
            lower_c(v[i + 2]) != 'l' || v[i + 3] != '(')
            continue;
        int j = i + 4;
        while (j < n && is_space(v[j]))
            j++;
        int q = 0;
        if (j < n && (v[j] == '"' || v[j] == '\'')) {
            q = v[j];
            j++;
        }
        int s0 = j;
        while (j < n && (q ? v[j] != q
                            : (v[j] != ')' && !is_space(v[j]))))
            j++;
        int len = j - s0;
        if (len <= 0)
            continue;
        if (ends_ci(v + s0, len, ".svg") || ends_ci(v + s0, len, ".woff") ||
            ends_ci(v + s0, len, ".woff2") || ends_ci(v + s0, len, ".ttf"))
            continue;
        if (len > max - 1)
            len = max - 1;
        for (int k = 0; k < len; k++)
            out[k] = v[s0 + k];
        out[len] = 0;
        return 1;
    }
    return 0;
}

static void bg_image_from(Style *st, const char *v, int n)
{
    char u[HTML_URL_MAX];
    if (!url_scan(v, n, u, sizeof(u)))
        return;
    char full[HTML_URL_MAX];
    res_join(g_css_base[0] ? g_css_base : g_base, u, full, sizeof(full));
    int ix = res_image_index(full);
    if (ix >= 0)
        st->bg_img = (u16)(ix + 1);
}

static int clamp_u16(int v)
{
    if (v < 0) return 0;
    if (v > 65000) return 65000;
    return v;
}

static void prop_apply(Style *st, const char *p, int pn,
                       const char *v, int vn)
{
    while (pn > 0 && is_space(p[0])) { p++; pn--; }
    while (pn > 0 && is_space(p[pn - 1])) pn--;
    while (vn > 0 && is_space(v[0])) { v++; vn--; }
    while (vn > 0 && is_space(v[vn - 1])) vn--;
    if (pn <= 0 || vn <= 0)
        return;

    /* Strip a trailing !important token from the value. */
    for (int k = 0; k < vn; k++) {
        if (v[k] == '!' && k + 1 < vn) {
            int q = k + 1;
            while (q < vn && is_space(v[q])) q++;
            if (q + 9 <= vn && ci_eqn(v + q, 9, "important")) {
                vn = k;
                while (vn > 0 && is_space(v[vn - 1])) vn--;
                break;
            }
        }
    }
    if (vn <= 0)
        return;

    int fpx = st->font_px > 0 ? st->font_px : 13;

    if (ci_eqn(p, pn, "color")) {
        u32 c;
        if (color_parse(v, vn, &c))
            st->color = c;
    } else if (ci_eqn(p, pn, "background") ||
               ci_eqn(p, pn, "background-color") ||
               ci_eqn(p, pn, "bgcolor")) {
        u32 c;
        if (color_parse(v, vn, &c)) {
            st->bg = c;
            st->has_bg = 1;
            st->inline_bg = 1;
        }
        bg_image_from(st, v, vn);
    } else if (ci_eqn(p, pn, "background-image")) {
        bg_image_from(st, v, vn);
    } else if (ci_eqn(p, pn, "font-size") || ci_eqn(p, pn, "size")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, fpx, &px)) {
            if (px <= 0)
                st->hide_text = 1;    /* the classic screen-reader trick */
            else {
                st->font = (u8)size_to_font(px);
                st->font_px = (u16)(px > 2000 ? 2000 : px);
            }
        }
    } else if (ci_eqn(p, pn, "text-indent")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px <= -1000)
            st->hide_text = 1;        /* text pushed off the box */
    } else if (ci_eqn(p, pn, "font-family")) {
        /* The first family in the list that is actually loaded wins. */
        int i = 0;
        while (i < vn) {
            int s0 = i;
            while (i < vn && v[i] != ',') i++;
            int len = i - s0;
            int id = font_family_id(v + s0, len);
            if (id) {
                st->family = (u8)id;
                break;
            }
            if (i < vn)
                i++;
        }
    } else if (ci_eqn(p, pn, "font-weight")) {
        if (ci_has(v, vn, "bold") || ci_has(v, vn, "600") ||
            ci_has(v, vn, "700") || ci_has(v, vn, "800") ||
            ci_has(v, vn, "900"))
            st->bold = 1;
        else if (ci_has(v, vn, "normal") || ci_has(v, vn, "400"))
            st->bold = 0;
    } else if (ci_eqn(p, pn, "text-align")) {
        if (ci_has(v, vn, "center"))
            st->align = HTML_ALIGN_CENTER;
        else if (ci_has(v, vn, "right"))
            st->align = HTML_ALIGN_RIGHT;
        else if (ci_has(v, vn, "left") || ci_has(v, vn, "justify"))
            st->align = HTML_ALIGN_LEFT;
    } else if (ci_eqn(p, pn, "text-decoration")) {
        if (ci_has(v, vn, "underline"))
            st->underline = 1;
        else if (ci_has(v, vn, "none"))
            st->underline = 0;
    } else if (ci_eqn(p, pn, "text-transform")) {
        if (ci_has(v, vn, "uppercase")) st->transform = 1;
        else if (ci_has(v, vn, "lowercase")) st->transform = 2;
        else if (ci_has(v, vn, "capitalize")) st->transform = 3;
        else if (ci_has(v, vn, "none")) st->transform = 0;
    } else if (ci_eqn(p, pn, "margin")) {
        int m[4];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 4);
        if (c > 0) {
            int top = m[0];
            int right = c >= 2 ? m[1] : m[0];
            int bot = c >= 3 ? m[2] : m[0];
            int left = c >= 4 ? m[3] : (c >= 2 ? m[1] : m[0]);
            st->margin_top = (u16)clamp_u16(top);
            st->margin_bottom = (u16)clamp_u16(bot);
            st->margin_r = (u16)clamp_u16(right);
            st->margin_l = (u16)clamp_u16(left);
        }
        if (ci_has(v, vn, "auto"))
            st->center = 1;
    } else if (ci_eqn(p, pn, "margin-inline")) {
        int m[2];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 2);
        if (c > 0) {
            st->margin_l = (u16)clamp_u16(m[0]);
            st->margin_r = (u16)clamp_u16(c >= 2 ? m[1] : m[0]);
        }
        if (ci_has(v, vn, "auto"))
            st->center = 1;
    } else if (ci_eqn(p, pn, "margin-block")) {
        int m[2];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 2);
        if (c > 0) {
            st->margin_top = (u16)clamp_u16(m[0]);
            st->margin_bottom = (u16)clamp_u16(c >= 2 ? m[1] : m[0]);
        }
    } else if (ci_eqn(p, pn, "margin-left") ||
               ci_eqn(p, pn, "margin-right") ||
               ci_eqn(p, pn, "margin-inline-start") ||
               ci_eqn(p, pn, "margin-inline-end")) {
        if (ci_has(v, vn, "auto"))
            st->center = 1;
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px)) {
            if (ci_eqn(p, pn, "margin-left") ||
                ci_eqn(p, pn, "margin-inline-start"))
                st->margin_l = (u16)clamp_u16(px);
            else
                st->margin_r = (u16)clamp_u16(px);
        }
    } else if (ci_eqn(p, pn, "margin-top")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->margin_top = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "margin-bottom")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->margin_bottom = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "padding")) {
        int m[4];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 4);
        if (c > 0) {
            int top = m[0];
            int right = c >= 2 ? m[1] : m[0];
            int bot = c >= 3 ? m[2] : m[0];
            int left = c >= 4 ? m[3] : (c >= 2 ? m[1] : m[0]);
            st->pad_t = (u16)clamp_u16(top);
            st->pad_b = (u16)clamp_u16(bot);
            st->pad_r = (u16)clamp_u16(right);
            st->pad_l = (u16)clamp_u16(left);
        }
    } else if (ci_eqn(p, pn, "padding-inline")) {
        int m[2];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 2);
        if (c > 0) {
            st->pad_l = (u16)clamp_u16(m[0]);
            st->pad_r = (u16)clamp_u16(c >= 2 ? m[1] : m[0]);
        }
    } else if (ci_eqn(p, pn, "padding-block")) {
        int m[2];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 2);
        if (c > 0) {
            st->pad_t = (u16)clamp_u16(m[0]);
            st->pad_b = (u16)clamp_u16(c >= 2 ? m[1] : m[0]);
        }
    } else if (ci_eqn(p, pn, "padding-left")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_l = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "padding-right")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_r = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "padding-top")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_t = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "padding-bottom")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_b = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "border") || ci_eqn(p, pn, "border-width") ||
               ci_eqn(p, pn, "border-style") || ci_eqn(p, pn, "border-top") ||
               ci_eqn(p, pn, "border-bottom") || ci_eqn(p, pn, "border-left") ||
               ci_eqn(p, pn, "border-right")) {
        int side = 15;
        if (ci_eqn(p, pn, "border-top")) side = 1;
        else if (ci_eqn(p, pn, "border-bottom")) side = 2;
        else if (ci_eqn(p, pn, "border-left")) side = 4;
        else if (ci_eqn(p, pn, "border-right")) side = 8;
        /* "none", "0", "0px": no border.  A width such as "1px" must not be
           mistaken for zero just because its colour has a 0 in it. */
        int none = ci_eqn(v, vn, "none") || ci_eqn(v, vn, "hidden");
        int zero = 0;
        {
            int k = 0;
            while (k < vn && is_space(v[k])) k++;
            if (k < vn && v[k] == '0') {
                zero = 1;
                for (int t = k + 1; t < vn; t++) {
                    char c = lower_c(v[t]);
                    if (c != 'p' && c != 'x' && c != 'e' && c != 'm' &&
                        c != 'r' && c != ' ' && c != '0' && c != '.')
                        zero = 0;
                }
            }
        }
        if (none || zero) {
            st->bsides &= (u8)~side;
        } else {
            st->bsides |= (u8)side;
            u32 c;
            if (color_parse(v, vn, &c))
                st->border = c;
        }
        st->has_border = st->bsides != 0;
    } else if (ci_eqn(p, pn, "border-color")) {
        u32 c;
        if (color_parse(v, vn, &c))
            st->border = c;
    } else if (ci_eqn(p, pn, "border-radius")) {
        int m[4];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 4);
        if (c > 0) {
            st->radius = (u16)clamp_u16(m[0] > 4000 ? 4000 : m[0]);
        } else {
            /* A percentage radius (50% pills) is resolved when painting. */
            int k = 0;
            while (k < vn && (is_space(v[k]) || v[k] == '0' ||
                              v[k] == '.' || v[k] == '%'))
                k++;
            int pct = 0;
            for (int q = 0; q < vn; q++)
                if (v[q] == '%') pct = 1;
            if (pct) st->radius = 0xFFFF;
        }
    } else if (ci_eqn(p, pn, "border-top-left-radius") ||
               ci_eqn(p, pn, "border-top-right-radius") ||
               ci_eqn(p, pn, "border-bottom-left-radius") ||
               ci_eqn(p, pn, "border-bottom-right-radius")) {
        int px;
        if (st->radius == 0) {
            if (parse_len_ctx(v, vn, fpx, W_REF, &px))
                st->radius = (u16)clamp_u16(px > 4000 ? 4000 : px);
            else if (ci_has(v, vn, "%")) {
                int k = 0;
                while (k < vn && !(v[k] >= '0' && v[k] <= '9')) k++;
                if (k < vn && v[k] != '0') st->radius = 0xFFFF;
            }
        }
    } else if (ci_eqn(p, pn, "line-height")) {
        int px = 0;
        int got = 0, rel_set = 0;
        int digit = 0, pct = 0, alpha = 0;
        for (int q = 0; q < vn; q++) {
            char c = lower_c(v[q]);
            if (is_digit(c)) digit = 1;
            else if (c == '%') pct = 1;
            else if (c != ' ' && c != '\t' && c != '.') alpha = 1;
        }
        if (digit && !alpha && !pct) {
            /* Unitless line-height: a multiple of this element's font size,
               resolved when a line begins so font-size order does not matter. */
            i64 fixed = 0;
            if (parse_len_fixed(v, vn, fpx, fpx, &fixed) && fixed > 0) {
                /* parse_len_fixed returns the number scaled by 256. */
                st->line_h_mul = (u16)(fixed > 65000 ? 65000 : fixed);
                st->line_h_pct = 0;
                st->line_h = 0;
                rel_set = 1;
            }
        } else if (digit && !alpha && pct) {
            char num[24];
            int nl = 0;
            for (int q = 0; q < vn && nl < 23; q++)
                if (is_digit(v[q]) || v[q] == '.')
                    num[nl++] = v[q];
            num[nl] = 0;
            i64 fixed = 0;
            if (nl > 0 && parse_len_fixed(num, nl, fpx, 100, &fixed) &&
                fixed > 0) {
                st->line_h_mul = (u16)(fixed > 65000 ? 65000 : fixed);
                st->line_h_pct = 1;
                st->line_h = 0;
                rel_set = 1;
            }
        } else if (parse_len_ctx(v, vn, fpx, fpx, &px)) {
            got = 1;
        }
        if (got && px > 5) {
            if (px > 240) px = 240;
            st->line_h = (u16)px;
            st->line_h_mul = 0;
        } else if (!rel_set && (px == 0 || ci_eqn(v, vn, "normal"))) {
            st->line_h = 0;
            st->line_h_mul = 0;
        }
    } else if (ci_eqn(p, pn, "width")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px > 0) {
            if (px > 65000) px = 65000;
            st->w = (u16)px;
            st->max_w = (u16)px;
        }
    } else if (ci_eqn(p, pn, "max-width")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px > 0) {
            if (px > 65000) px = 65000;
            st->max_w = (u16)px;
        } else if (ci_eqn(v, vn, "none")) {
            st->max_w = 0;
        }
    } else if (ci_eqn(p, pn, "min-width")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px > 0)
            st->min_w = (u16)(px > 65000 ? 65000 : px);
    } else if (ci_eqn(p, pn, "height")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px) && px > 0 && px < 4096)
            st->h = (u16)px;
    } else if (ci_eqn(p, pn, "min-height")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px) && px > 0 && px < 4096)
            st->min_h = (u16)px;
    } else if (ci_eqn(p, pn, "max-height")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px) && px > 0 && px < 4096)
            st->max_h = (u16)px;
        else if (ci_eqn(v, vn, "none"))
            st->max_h = 0;
    } else if (ci_eqn(p, pn, "box-sizing")) {
        st->border_box = ci_has(v, vn, "border-box") ? 1 : 0;
    } else if (ci_eqn(p, pn, "display")) {
        if (ci_has(v, vn, "none")) {
            st->hidden = 1;
        } else if (ci_has(v, vn, "flex")) {
            st->row = 1;
            st->hidden = 0;
            if (ci_has(v, vn, "inline"))
                st->iblock = 1;
        } else if (ci_has(v, vn, "grid")) {
            st->row = 1;
            st->hidden = 0;
            if (ci_has(v, vn, "inline"))
                st->iblock = 1;
        } else if (ci_has(v, vn, "block")) {
            st->blockify = 1;
            st->hidden = 0;
        } else if (ci_has(v, vn, "inline") ||
                   ci_has(v, vn, "table-cell")) {
            st->iblock = 1;
            st->hidden = 0;
        }
    } else if (ci_eqn(p, pn, "position")) {
        if (ci_has(v, vn, "absolute") || ci_has(v, vn, "fixed") ||
            ci_has(v, vn, "sticky"))
            st->abs = 1;
    } else if (ci_eqn(p, pn, "white-space")) {
        if (ci_has(v, vn, "pre"))
            st->pre = 1;
        else if (ci_has(v, vn, "nowrap"))
            st->nowrap = 1;
        else if (ci_has(v, vn, "normal"))
            st->nowrap = 0;
    } else if (ci_eqn(p, pn, "visibility")) {
        if (ci_has(v, vn, "hidden"))
            st->hide_text = 1;
    } else if (ci_eqn(p, pn, "content")) {
        /* generated content is not rendered */
    } else if (ci_eqn(p, pn, "outline") || ci_eqn(p, pn, "box-shadow") ||
               ci_eqn(p, pn, "transition") || ci_eqn(p, pn, "animation") ||
               ci_eqn(p, pn, "transform") || ci_eqn(p, pn, "cursor") ||
               ci_eqn(p, pn, "pointer-events")) {
        /* ignored */
    }
}

static void decls_apply(Style *st, const char *d, int n)
{
    int i = 0;
    while (i < n) {
        while (i < n && (is_space(d[i]) || d[i] == ';')) i++;
        int ps = i;
        while (i < n && d[i] != ':' && d[i] != ';') i++;
        if (i >= n)
            break;
        if (d[i] == ';') { i++; continue; }
        int pe = i;
        i++;
        int vs = i;
        while (i < n && d[i] != ';') i++;
        int ve = i;
        if (i < n) i++;

        while (ps < pe && is_space(d[ps])) ps++;
        while (pe > ps && is_space(d[pe - 1])) pe--;
        while (vs < ve && is_space(d[vs])) vs++;
        while (ve > vs && is_space(d[ve - 1])) ve--;
        if (pe <= ps)
            continue;

        if (pe - ps >= 2 && d[ps] == '-' && d[ps + 1] == '-') {
            /* Custom property: keep its text as written; var() references
               inside it resolve when the property is used. */
            var_set(d + ps, pe - ps, d + vs, ve - vs);
            continue;
        }

        char buf[CSS_VAR_VAL + 64];
        int bl = 0;
        int ok = 1;
        const char *vp = d + vs;
        int vlen = ve - vs;
        for (int q = 0; q < vlen; q++) {
            if (q + 3 < vlen && lower_c(vp[q]) == 'v' &&
                lower_c(vp[q + 1]) == 'a' && lower_c(vp[q + 2]) == 'r' &&
                q + 3 < vlen && (vp[q + 3] == '(' || is_space(vp[q + 3]))) {
                char tmp[CSS_VAR_VAL + 64];
                int tl = vlen > (int)sizeof(tmp) - 1 ? (int)sizeof(tmp) - 1 : vlen;
                for (int t = 0; t < tl; t++) tmp[t] = vp[t];
                tmp[tl] = 0;
                char exp[CSS_VAR_VAL + 64];
                if (!expand_vars(tmp, tl, exp, sizeof(exp))) {
                    ok = 0;
                    break;
                }
                bl = (int)strlen(exp);
                if (bl > (int)sizeof(buf) - 1) bl = (int)sizeof(buf) - 1;
                for (int t = 0; t < bl; t++) buf[t] = exp[t];
                buf[bl] = 0;
                vp = buf;
                vlen = bl;
                break;
            }
        }
        if (!ok)
            continue;
        if (vp != buf) {
            if (vlen > (int)sizeof(buf) - 1) vlen = (int)sizeof(buf) - 1;
            for (int t = 0; t < vlen; t++) buf[t] = vp[t];
            buf[vlen] = 0;
            vp = buf;
        }
        prop_apply(st, d + ps, pe - ps, vp, vlen);
    }
}

static int class_has(const char *cls, const char *name, int n)
{
    int i = 0;
    while (cls[i]) {
        while (cls[i] && is_space(cls[i])) i++;
        int s = i;
        while (cls[i] && !is_space(cls[i])) i++;
        if (i - s == n) {
            int k = 0;
            while (k < n && cls[s + k] == name[k]) k++;
            if (k == n)
                return 1;
        }
    }
    return 0;
}

static int strn_eq(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
        if (a[i] != b[i] || !a[i] || !b[i])
            return 0;
    return a[n] == 0 && b[n] == 0;
}

static int strn_eq_ci(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
        if (lower_c(a[i]) != lower_c(b[i]) || !a[i] || !b[i])
            return 0;
    return a[n] == 0 && b[n] == 0;
}

static int attr_get(const char *t, int n, const char *name,
                    char *out, int max);

static int attr_test(const char *at, int an, const char *spec, int n)
{
    if (!at || an <= 0)
        return 0;
    int i = 0;
    while (i < n && is_space(spec[i])) i++;
    int ns = i;
    while (i < n && ((lower_c(spec[i]) >= 'a' && lower_c(spec[i]) <= 'z') ||
                     is_digit(spec[i]) || spec[i] == '-' || spec[i] == '_' ||
                     spec[i] == ':'))
        i++;
    int nl = i - ns;
    if (nl <= 0 || nl >= 40)
        return 0;
    char name[40];
    for (int k = 0; k < nl; k++) name[k] = lower_c(spec[ns + k]);
    name[nl] = 0;
    while (i < n && is_space(spec[i])) i++;
    char av[160];
    if (!attr_get(at, an, name, av, sizeof(av)))
        return 0;
    if (i >= n)
        return 1;
    char op = '=';
    if (spec[i] == '~' || spec[i] == '|' || spec[i] == '^' ||
        spec[i] == '$' || spec[i] == '*') {
        op = spec[i];
        i++;
        if (i >= n || spec[i] != '=')
            return 0;
        i++;
    } else if (spec[i] == '=') {
        i++;
    } else {
        return 0;
    }
    while (i < n && is_space(spec[i])) i++;
    char val[160];
    int vl = 0;
    if (i < n && (spec[i] == '"' || spec[i] == '\'')) {
        char q = spec[i++];
        while (i < n && spec[i] != q && vl < 159) val[vl++] = spec[i++];
        if (i < n && spec[i] == q) i++;
    } else {
        while (i < n && !is_space(spec[i]) && vl < 159) val[vl++] = spec[i++];
    }
    val[vl] = 0;
    int fold = 0;
    while (i < n && is_space(spec[i])) i++;
    if (i < n && (lower_c(spec[i]) == 'i')) fold = 1;

    int al = (int)strlen(av);
    if (op == '=') {
        if (al != vl)
            return 0;
        return fold ? strn_eq_ci(av, val, vl) : strn_eq(av, val, vl);
    }
    if (op == '~') {
        int q = 0;
        while (q < al) {
            while (q < al && is_space(av[q])) q++;
            int s = q;
            while (q < al && !is_space(av[q])) q++;
            if (q - s == vl &&
                (fold ? strn_eq_ci(av + s, val, vl)
                      : strn_eq(av + s, val, vl)))
                return 1;
        }
        return 0;
    }
    if (op == '|') {
        if (al == vl && (fold ? strn_eq_ci(av, val, vl)
                              : strn_eq(av, val, vl)))
            return 1;
        return al > vl && av[vl] == '-' &&
               (fold ? strn_eq_ci(av + vl + 1, val, vl)
                     : strn_eq(av + vl + 1, val, vl));
    }
    if (op == '^') {
        if (al < vl)
            return 0;
        for (int k = 0; k < vl; k++)
            if (fold ? lower_c(av[k]) != lower_c(val[k]) : av[k] != val[k])
                return 0;
        return 1;
    }
    if (op == '$') {
        if (al < vl)
            return 0;
        for (int k = 0; k < vl; k++)
            if (fold ? lower_c(av[al - vl + k]) != lower_c(val[k])
                     : av[al - vl + k] != val[k])
                return 0;
        return 1;
    }
    if (op == '*') {
        for (int s = 0; s + vl <= al; s++) {
            int ok = 1;
            for (int k = 0; k < vl; k++)
                if (fold ? lower_c(av[s + k]) != lower_c(val[k])
                         : av[s + k] != val[k]) {
                    ok = 0;
                    break;
                }
            if (ok)
                return 1;
        }
        return 0;
    }
    return 0;
}

static int nth_match(const char *s, int n, int idx)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    while (n > 0 && is_space(s[n - 1])) n--;
    if (n == 3 && ci_eqn(s, n, "odd"))
        return idx % 2 == 1;
    if (n == 4 && ci_eqn(s, n, "even"))
        return idx % 2 == 0;
    int i = 0;
    int sign = 1;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        if (s[i] == '-') sign = -1;
        i++;
    }
    int a = 0, has_a = 0;
    while (i < n && is_digit(s[i])) {
        a = a * 10 + (s[i++] - '0');
        has_a = 1;
    }
    int has_n = 0;
    if (i < n && lower_c(s[i]) == 'n') {
        has_n = 1;
        i++;
    }
    if (!has_n) {
        if (!has_a)
            return 0;
        return idx == sign * a;
    }
    a = has_a ? sign * a : sign;
    int b = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        int bs = s[i] == '-' ? -1 : 1;
        i++;
        while (i < n && is_digit(s[i]))
            b = b * 10 + (s[i++] - '0');
        b *= bs;
    }
    if (a == 0)
        return idx == b;
    int d = idx - b;
    if (d % a != 0)
        return 0;
    return d / a >= 0;
}

static int compound_match(const char *sel, int n, const char *tag,
                          const char *cls, const char *id,
                          const char *at, int an, int child_idx);

static int sel_list_matches(const char *sel, int n, const char *tag,
                            const char *cls, const char *id,
                            const char *at, int an, int child_idx)
{
    int s = 0;
    int depth = 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (sel[i] == '(' || sel[i] == '[') depth++;
            else if ((sel[i] == ')' || sel[i] == ']') && depth > 0) depth--;
        }
        if (i == n || (sel[i] == ',' && depth == 0)) {
            int a = s, b = i;
            while (a < b && is_space(sel[a])) a++;
            while (b > a && is_space(sel[b - 1])) b--;
            if (b > a && compound_match(sel + a, b - a, tag, cls, id, at,
                                        an, child_idx))
                return 1;
            s = i + 1;
        }
    }
    return 0;
}

static int is_name_char(char c)
{
    return (lower_c(c) >= 'a' && lower_c(c) <= 'z') || is_digit(c) ||
           c == '-' || c == '_';
}

/* Match one compound selector (tag, .class, #id, [attr], :pseudo) against
   one element. */
static int compound_match(const char *sel, int n, const char *tag,
                          const char *cls, const char *id,
                          const char *at, int an, int child_idx)
{
    int i = 0;
    while (i < n && is_space(sel[i])) i++;
    while (n > i && is_space(sel[n - 1])) n--;
    if (i >= n)
        return 0;

    if (sel[i] == '*') {
        i++;
    } else if (sel[i] == '.' || sel[i] == '#' || sel[i] == '[' ||
               sel[i] == ':' || sel[i] == '&') {
        /* no tag part */
    } else {
        int s = i;
        while (i < n && sel[i] != '.' && sel[i] != '#' && sel[i] != '[' &&
               sel[i] != ':' && sel[i] != ' ')
            i++;
        if (i - s != (int)strlen(tag))
            return 0;
        for (int k = 0; k < i - s; k++)
            if (lower_c(sel[s + k]) != lower_c(tag[k]))
                return 0;
    }

    while (i < n) {
        char kind = sel[i];
        if (kind == '.' || kind == '#') {
            i++;
            int s = i;
            while (i < n && is_name_char(sel[i])) i++;
            int len = i - s;
            if (len <= 0)
                return 0;
            if (kind == '.') {
                if (!class_has(cls, sel + s, len))
                    return 0;
            } else {
                if ((int)strlen(id) != len)
                    return 0;
                for (int k = 0; k < len; k++)
                    if (id[k] != sel[s + k])
                        return 0;
            }
        } else if (kind == '[') {
            int j = i + 1;
            char q = 0;
            while (j < n) {
                char c = sel[j];
                if (q) {
                    if (c == q) q = 0;
                } else if (c == '"' || c == '\'') {
                    q = c;
                } else if (c == ']') {
                    break;
                }
                j++;
            }
            if (j >= n)
                return 0;
            if (!attr_test(at, an, sel + i + 1, j - i - 1))
                return 0;
            i = j + 1;
        } else if (kind == ':') {
            if (i + 1 < n && sel[i + 1] == ':')
                return 0;                 /* ::before / ::after */
            i++;
            int s = i;
            while (i < n && is_name_char(sel[i])) i++;
            int len = i - s;
            if (len <= 0)
                return 0;
            char pname[24];
            int pl = len > 23 ? 23 : len;
            for (int k = 0; k < pl; k++) pname[k] = lower_c(sel[s + k]);
            pname[pl] = 0;
            int has_arg = 0, as = 0, ae = 0;
            if (i < n && sel[i] == '(') {
                has_arg = 1;
                int d = 1;
                int j = i + 1;
                as = j;
                while (j < n && d > 0) {
                    if (sel[j] == '(') d++;
                    else if (sel[j] == ')') {
                        d--;
                        if (d == 0) break;
                    }
                    j++;
                }
                ae = j;
                if (j >= n)
                    return 0;
                i = j + 1;
            }
            if (has_arg) {
                if (str_eq(pname, "is") || str_eq(pname, "where")) {
                    if (!sel_list_matches(sel + as, ae - as, tag, cls, id,
                                          at, an, child_idx))
                        return 0;
                } else if (str_eq(pname, "not")) {
                    if (sel_list_matches(sel + as, ae - as, tag, cls, id,
                                         at, an, child_idx))
                        return 0;
                } else if (str_eq(pname, "nth-child") ||
                           str_eq(pname, "nth-last-child") ||
                           str_eq(pname, "nth-of-type") ||
                           str_eq(pname, "nth-last-of-type")) {
                    if (str_eq(pname, "nth-last-child") ||
                        str_eq(pname, "nth-last-of-type"))
                        return 0;      /* future siblings are not known */
                    if (!nth_match(sel + as, ae - as, child_idx))
                        return 0;
                } else if (str_eq(pname, "lang") || str_eq(pname, "dir")) {
                    return 0;
                } else {
                    return 0;
                }
            } else {
                if (str_eq(pname, "root")) {
                    if (!str_eq(tag, "html"))
                        return 0;
                } else if (str_eq(pname, "first-child") ||
                           str_eq(pname, "first-of-type")) {
                    if (child_idx != 1)
                        return 0;
                } else if (str_eq(pname, "last-child") ||
                           str_eq(pname, "last-of-type") ||
                           str_eq(pname, "only-child") ||
                           str_eq(pname, "only-of-type") ||
                           str_eq(pname, "empty")) {
                    return 0;
                } else if (str_eq(pname, "link") ||
                           str_eq(pname, "any-link")) {
                    char hv[16];
                    if (!str_eq(tag, "a") || !at ||
                        !attr_get(at, an, "href", hv, sizeof(hv)))
                        return 0;
                } else if (str_eq(pname, "disabled") ||
                           str_eq(pname, "checked") ||
                           str_eq(pname, "required") ||
                           str_eq(pname, "readonly")) {
                    char hv[8];
                    const char *aname = str_eq(pname, "disabled") ? "disabled" :
                                        str_eq(pname, "checked") ? "checked" :
                                        str_eq(pname, "required") ? "required" :
                                        "readonly";
                    if (!at || !attr_get(at, an, aname, hv, sizeof(hv)))
                        return 0;
                } else {
                    /* hover/focus/active/visited/... and pseudo-elements. */
                    return 0;
                }
            }
        } else if (is_space(sel[i])) {
            break;
        } else {
            return 0;
        }
    }
    return 1;
}

/* Match a full selector (descendant and child combinators) against the
   element being opened and the tags already on the stack. */
static int sel_match_one(const char *sel, int n, const char *tag,
                         const char *cls, const char *id,
                         const char *at, int an, int child_idx)
{
    int cs[8], cl[8], nc = 0, i = 0;
    char comb[8];       /* relation of this token to the previous token */
    while (i < n && nc < 8) {
        int had_space = 0;
        while (i < n && is_space(sel[i])) { i++; had_space = 1; }
        if (i >= n)
            break;
        char c = 0;
        if (nc > 0) {
            if (sel[i] == '>' || sel[i] == '+' || sel[i] == '~') {
                c = sel[i++];
                while (i < n && is_space(sel[i])) i++;
            } else {
                c = had_space ? ' ' : 0;
            }
        }
        if (i >= n)
            break;
        int s0 = i;
        int depth = 0;
        char q = 0;
        while (i < n) {
            char ch = sel[i];
            if (q) {
                if (ch == q) q = 0;
                i++;
                continue;
            }
            if (ch == '"' || ch == '\'') {
                q = ch;
                i++;
                continue;
            }
            if (ch == '[' || ch == '(') {
                depth++;
                i++;
                continue;
            }
            if ((ch == ']' || ch == ')') && depth > 0) {
                depth--;
                i++;
                continue;
            }
            if (depth == 0 && (is_space(ch) || ch == '>' || ch == '+' ||
                               ch == '~'))
                break;
            i++;
        }
        comb[nc] = c;
        cs[nc] = s0;
        cl[nc] = i - s0;
        nc++;
    }
    if (nc == 0)
        return 0;
    if (!compound_match(sel + cs[nc - 1], cl[nc - 1], tag, cls, id, at, an,
                        child_idx))
        return 0;

    int a = sp - 1;             /* the element itself is not pushed yet */
    for (int k = nc - 2; k >= 0; k--) {
        char rel = comb[k + 1];
        if (rel == '>') {
            if (a < 1)
                return 0;
            TagEnt *e = &stack[a];
            if (!compound_match(sel + cs[k], cl[k], e->name, e->cls, e->id,
                                e->attr_off >= 0 ? g_src + e->attr_off : 0,
                                e->attr_len, 1))
                return 0;
            a--;
            continue;
        }
        int found = 0;
        for (; a >= 1; a--) {
            TagEnt *e = &stack[a];
            if (compound_match(sel + cs[k], cl[k], e->name, e->cls, e->id,
                               e->attr_off >= 0 ? g_src + e->attr_off : 0,
                               e->attr_len, 1)) {
                found = 1;
                a--;
                break;
            }
        }
        if (!found)
            return 0;
    }
    return 1;
}

static int sel_match(const char *sel, const char *tag, const char *cls,
                     const char *id, const char *at, int an, int child_idx)
{
    int n = (int)strlen(sel);
    int s = 0;
    int depth = 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (sel[i] == '(' || sel[i] == '[') depth++;
            else if ((sel[i] == ')' || sel[i] == ']') && depth > 0) depth--;
        }
        if (i == n || (sel[i] == ',' && depth == 0)) {
            if (sel_match_one(sel + s, i - s, tag, cls, id, at, an, child_idx))
                return 1;
            s = i + 1;
        }
    }
    return 0;
}

static int sel_part_spec(const char *p, int n)
{
    int score = 0;
    for (int i = 0; i < n; i++) {
        char c = p[i];
        if (c == '[') {
            score += 100;
            int j = i + 1;
            char q = 0;
            while (j < n) {
                if (q) { if (p[j] == q) q = 0; }
                else if (p[j] == '"' || p[j] == '\'') q = p[j];
                else if (p[j] == ']') break;
                j++;
            }
            i = j;
        } else if (c == '#') {
            score += 10000;
        } else if (c == '.') {
            score += 100;
        } else if (c == ':') {
            if (i + 6 < n && ci_eqn(p + i, 6, "::before")) { i += 6; continue; }
            if (i + 5 < n && ci_eqn(p + i, 5, "::after")) { i += 5; continue; }
            if (i + 2 < n && p[i + 1] == ':') { i += 2; continue; }
            /* :where() and :is()/ :not() are close to zero/argument
               specificity; counting a pseudo class is a good approximation. */
            if (i + 6 < n && ci_eqn(p + i, 6, ":where")) {
                int j = i + 6;
                int d = 0;
                while (j < n) {
                    if (p[j] == '(') d++;
                    else if (p[j] == ')') { d--; if (d == 0) break; }
                    j++;
                }
                i = j;
                continue;
            }
            score += 100;
        } else if (lower_c(c) >= 'a' && lower_c(c) <= 'z') {
            int j = i;
            while (j < n && is_name_char(p[j])) j++;
            if (i == 0 || p[i - 1] == ' ' || p[i - 1] == '>' ||
                p[i - 1] == '+' || p[i - 1] == '~')
                score += 1;
            i = j - 1;
        }
    }
    return score;
}

static int sel_specificity(const char *sel, int n)
{
    int best = 0;
    int s = 0, depth = 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (sel[i] == '(' || sel[i] == '[') depth++;
            else if ((sel[i] == ')' || sel[i] == ']') && depth > 0) depth--;
        }
        if (i == n || (sel[i] == ',' && depth == 0)) {
            int sc = sel_part_spec(sel + s, i - s);
            if (sc > best) best = sc;
            s = i + 1;
        }
    }
    return best;
}

static void css_add_rule(const char *sel, int sl, const char *d, int dl)
{
    if (css_count >= CSS_RULE_MAX || sl <= 0 || dl <= 0)
        return;
    while (sl > 0 && is_space(sel[0])) { sel++; sl--; }
    while (sl > 0 && is_space(sel[sl - 1])) sl--;
    while (dl > 0 && is_space(d[0])) { d++; dl--; }
    while (dl > 0 && is_space(d[dl - 1])) dl--;
    if (sl <= 0 || dl <= 0)
        return;
    /* Keep every rule: elements created by script later do not appear in
       the static HTML the relevance Bloom filter was built from.  The rule
       table itself is bounded, so a large sheet still cannot overrun it. */
    CssRule *r = &css_rules[css_count];
    int k = 0;
    while (k < sl && k < CSS_SEL_MAX - 1) { r->sel[k] = sel[k]; k++; }
    r->slen = (u16)k;
    r->sel[k] = 0;
    k = 0;
    while (k < dl && k < CSS_DECL_MAX - 1) { r->decl[k] = d[k]; k++; }
    r->dlen = (u16)k;
    r->decl[k] = 0;
    int spc = sel_specificity(r->sel, r->slen);
    if (spc > 60000) spc = 60000;
    r->spec = (u16)spc;
    int imp = 0;
    for (int q = 0; q + 9 < r->dlen; q++) {
        if (r->decl[q] == '!' &&
            (q == 0 || is_space(r->decl[q - 1])) &&
            ci_eqn(r->decl + q + 1, 9, "important"))
            imp = 1;
    }
    r->important = (u8)imp;
    css_count++;
}

static int media_len(const char *s, int n)
{
    int px = 0;
    parse_len_ctx(s, n, 16, 0, &px);
    return px;
}

static int media_feature(const char *s, int n)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    while (n > 0 && is_space(s[n - 1])) n--;
    if (n <= 0)
        return 1;
    int colon = -1;
    for (int i = 0; i < n; i++)
        if (s[i] == ':') { colon = i; break; }
    char feat[48];
    int fl = colon >= 0 ? colon : n;
    while (fl > 0 && is_space(s[fl - 1])) fl--;
    if (fl > 47) fl = 47;
    for (int i = 0; i < fl; i++) feat[i] = lower_c(s[i]);
    feat[fl] = 0;
    if (colon < 0) {
        if (str_eq(feat, "hover") || str_eq(feat, "pointer") ||
            str_eq(feat, "color") || str_eq(feat, "grid"))
            return 1;
        return 0;
    }
    const char *val = s + colon + 1;
    int vl = n - colon - 1;
    while (vl > 0 && is_space(val[0])) { val++; vl--; }
    while (vl > 0 && is_space(val[vl - 1])) vl--;
    if (str_eq(feat, "max-width")) {
        int lim = media_len(val, vl);
        return VW_REF <= lim;
    }
    if (str_eq(feat, "min-width")) {
        int lim = media_len(val, vl);
        return VW_REF >= lim;
    }
    if (str_eq(feat, "width")) {
        int lim = media_len(val, vl);
        return VW_REF == lim;
    }
    if (str_eq(feat, "max-height")) {
        int lim = media_len(val, vl);
        return VH_REF <= lim;
    }
    if (str_eq(feat, "min-height")) {
        int lim = media_len(val, vl);
        return VH_REF >= lim;
    }
    if (str_eq(feat, "prefers-color-scheme"))
        return ci_eqn(val, vl, "light") || ci_eqn(val, vl, "no-preference");
    if (str_eq(feat, "prefers-reduced-motion"))
        return ci_eqn(val, vl, "no-preference");
    if (str_eq(feat, "hover") || str_eq(feat, "any-hover"))
        return ci_eqn(val, vl, "hover");
    if (str_eq(feat, "pointer") || str_eq(feat, "any-pointer"))
        return ci_eqn(val, vl, "fine");
    if (str_eq(feat, "orientation"))
        return (VW_REF < VH_REF) ? ci_eqn(val, vl, "portrait")
                                  : ci_eqn(val, vl, "landscape");
    if (str_eq(feat, "min-resolution") || str_eq(feat, "max-resolution") ||
        str_eq(feat, "aspect-ratio") || str_eq(feat, "min-aspect-ratio") ||
        str_eq(feat, "max-aspect-ratio"))
        return 1;
    return 0;
}

static int media_eval(const char *s, int n)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    while (n > 0 && is_space(s[n - 1])) n--;
    if (n <= 0)
        return 1;
    /* Comma-separated list: any query matching wins. */
    int start = 0, depth = 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (s[i] == '(') depth++;
            else if (s[i] == ')' && depth > 0) depth--;
        }
        if (i == n || (s[i] == ',' && depth == 0)) {
            int qs = start, qe = i;
            start = i + 1;
            while (qs < qe && is_space(s[qs])) qs++;
            while (qe > qs && is_space(s[qe - 1])) qe--;
            if (qe <= qs)
                return 1;
            int neg = 0;
            if (qe - qs > 4 && ci_eqn(s + qs, 3, "not") &&
                is_space(s[qs + 3])) {
                neg = 1;
                qs += 4;
                while (qs < qe && is_space(s[qs])) qs++;
            } else if (qe - qs > 5 && ci_eqn(s + qs, 4, "only") &&
                       is_space(s[qs + 4])) {
                qs += 5;
                while (qs < qe && is_space(s[qs])) qs++;
            }
            int k = qs;
            /* media type */
            while (k < qe && !is_space(s[k]) && s[k] != '(') k++;
            int type_ok = 1;
            if (k > qs) {
                char mt[16];
                int ml = k - qs;
                if (ml > 15) ml = 15;
                for (int t = 0; t < ml; t++) mt[t] = lower_c(s[qs + t]);
                mt[ml] = 0;
                if (str_eq(mt, "print"))
                    type_ok = 0;
                else if (str_eq(mt, "screen") || str_eq(mt, "all") ||
                         mt[0] == 0)
                    type_ok = 1;
                else
                    type_ok = 0;
            }
            int ok = type_ok;
            while (ok && k < qe) {
                while (k < qe && is_space(s[k])) k++;
                if (k < qe && s[k] == '(') {
                    int d = 1;
                    int fs = ++k;
                    while (k < qe && d > 0) {
                        if (s[k] == '(') d++;
                        else if (s[k] == ')') {
                            d--;
                            if (d == 0) break;
                        }
                        k++;
                    }
                    if (!media_feature(s + fs, k - fs))
                        ok = 0;
                    if (k < qe) k++;
                } else if (k + 3 < qe && ci_eqn(s + k, 3, "and")) {
                    k += 3;
                } else if (k + 2 <= qe && ci_eqn(s + k, 2, "or")) {
                    k += 2;
                } else {
                    k++;
                }
            }
            if (neg ? !ok : ok)
                return 1;
        }
    }
    return 0;
}

static int supports_eval(const char *s, int n)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    if (n > 3 && ci_eqn(s, 3, "not") && is_space(s[3]))
        return 0;
    return 1;
}

/* Find the end of a CSS block whose '{' was just consumed: returns the
   index of its matching '}', or n when unbalanced. */
static int block_end(const char *s, int n, int from)
{
    int depth = 1;
    char q = 0;
    int i = from;
    while (i < n) {
        char c = s[i];
        if (q) {
            if (c == '\\' && i + 1 < n) { i += 2; continue; }
            if (c == q) q = 0;
            i++;
            continue;
        }
        if (c == '"' || c == '\'') { q = c; i++; continue; }
        if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i += 2;
            continue;
        }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) return i;
        }
        i++;
    }
    return n;
}

static void css_parse(const char *s, int n)
{
    int i = 0;
    while (i < n && css_count < CSS_RULE_MAX) {
        while (i < n && (is_space(s[i]) || s[i] == '}')) i++;
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i += 2;
            continue;
        }
        if (i >= n)
            break;
        int s0 = i;
        char q = 0;
        int paren = 0, brack = 0;
        while (i < n) {
            char c = s[i];
            if (q) {
                if (c == '\\' && i + 1 < n) { i += 2; continue; }
                if (c == q) q = 0;
                i++;
                continue;
            }
            if (c == '"' || c == '\'') { q = c; i++; continue; }
            if (c == '/' && i + 1 < n && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
                i += 2;
                continue;
            }
            if (c == '(') paren++;
            else if (c == ')' && paren > 0) paren--;
            else if (c == '[') brack++;
            else if (c == ']' && brack > 0) brack--;
            if (paren == 0 && brack == 0 &&
                (c == '{' || c == ';' || c == '}'))
                break;
            i++;
        }
        if (i >= n)
            break;
        char term = s[i];
        int sl = i - s0;
        if (term == ';') { i++; continue; }
        if (term == '}') { i++; continue; }
        /* An at-rule sits before '{' with no selector. */
        int at = 0;
        if (sl > 0 && s[s0] == '@') {
            int k = s0;
            while (k < i && is_space(s[k])) k++;
            if (k < i && s[k] == '@') at = 1;
        }
        if (at) {
            int name_s = s0;
            while (name_s < i && is_space(s[name_s])) name_s++;
            name_s++;
            int name_e = name_s;
            while (name_e < i && is_name_char(s[name_e])) name_e++;
            char aname[24];
            int al = name_e - name_s;
            if (al > 23) al = 23;
            for (int k = 0; k < al; k++) aname[k] = lower_c(s[name_s + k]);
            aname[al] = 0;
            int pre_s = name_e;
            while (pre_s < i && is_space(s[pre_s])) pre_s++;
            int pre_e = i;
            while (pre_e > pre_s && is_space(s[pre_e - 1])) pre_e--;
            i++;
            int end = block_end(s, n, i);
            int inner_s = i, inner_n = end - i;
            if (str_eq(aname, "media")) {
                if (media_eval(s + pre_s, pre_e - pre_s))
                    css_parse(s + inner_s, inner_n);
            } else if (str_eq(aname, "supports")) {
                if (supports_eval(s + pre_s, pre_e - pre_s))
                    css_parse(s + inner_s, inner_n);
            } else if (str_eq(aname, "layer") || str_eq(aname, "scope") ||
                       str_eq(aname, "container")) {
                css_parse(s + inner_s, inner_n);
            } else if (str_eq(aname, "document")) {
                /* @-moz-document url-prefix() wrappers carry normal rules */
                css_parse(s + inner_s, inner_n);
            }
            i = end < n ? end + 1 : n;
            continue;
        }
        i++;                            /* consume '{' */
        int d0 = i;
        int end = block_end(s, n, i);
        int dl = end - d0;
        if (end < n)
            i = end + 1;
        else
            i = n;
        css_add_rule(s + s0, sl, s + d0, dl);
    }
}

/* ------------------------------------------------------------------------- */
/*  Cascade                                                                   */
/* ------------------------------------------------------------------------- */
typedef struct {
    u16 index;
    u32 key;
} MatchEnt;

#define CSS_MATCH_MAX 192
static MatchEnt css_matches[CSS_MATCH_MAX];

static void css_apply(const char *tag, const char *cls, const char *id,
                      const char *at, int an, int child_idx, Style *st)
{
    int mc = 0;
    for (int i = 0; i < css_count; i++) {
        CssRule *r = &css_rules[i];
        if (!sel_match(r->sel, tag, cls, id, at, an, child_idx))
            continue;
        if (mc >= CSS_MATCH_MAX)
            continue;
        u32 key = (u32)r->spec;
        if (r->important)
            key |= 0x01000000u;
        int j = mc;
        while (j > 0 && css_matches[j - 1].key > key) {
            css_matches[j] = css_matches[j - 1];
            j--;
        }
        css_matches[j].index = (u16)i;
        css_matches[j].key = key;
        mc++;
    }
    for (int k = 0; k < mc; k++) {
        CssRule *r = &css_rules[css_matches[k].index];
        decls_apply(st, r->decl, r->dlen);
    }
}
/* ------------------------------------------------------------------------- */
/*  Document state                                                            */
/* ------------------------------------------------------------------------- */
static int g_len;

static const char *ext_css;
static int ext_css_len;

/* Background images named by a stylesheet resolve against the stylesheet's
   own URL, which is often a different host from the page. */
void html_set_css_base(const char *url)
{
    int k = 0;
    while (url && url[k] && k < HTML_URL_MAX - 1) {
        g_css_base[k] = url[k];
        k++;
    }
    g_css_base[k] = 0;
}

void html_set_base(const char *url)
{
    int k = 0;
    while (url && url[k] && k < HTML_URL_MAX - 1) {
        g_base[k] = url[k];
        k++;
    }
    g_base[k] = 0;
}

void html_set_external_css(const char *css, int len)
{
    ext_css = css;
    ext_css_len = len;
}
static int g_skip_to;             /* jump target set by <style>/<script> */
static int g_in_head;
static int hidden_depth;          /* open elements with display:none */

static int cur_y;
static int pending_gap;
static int cur_block;

static char word_buf[WORD_MAX + 1];
static int word_len;
static int pending_space;
static int pending_row_gap;

static int line_first, line_runs, line_w, line_h, line_ascent;
static int line_y, line_avail, line_x0, line_align, line_block;
static int overflow;

static Style *cur_style(void)
{
    return &stack[sp - 1].st;
}

static int style_avail(const Style *st)
{
    int a = W_REF;
    if (st->max_w && a > (int)st->max_w)
        a = st->max_w;
    if (a < 32)
        a = 32;
    return a;
}

static void ensure_gap(void)
{
    if (pending_gap) {
        cur_y += pending_gap;
        pending_gap = 0;
    }
}

static int text_append(const char *s, int n)
{
    if (html_page.text_len + n + 1 >= HTML_TEXT_MAX)
        return -1;
    int off = html_page.text_len;
    for (int i = 0; i < n; i++)
        html_page.text[off + i] = s[i];
    html_page.text[off + n] = 0;
    html_page.text_len = off + n + 1;
    return off;
}

static void begin_line(const Style *st)
{
    int f = eff_font(st);
    line_first = html_page.run_count;
    line_runs = 0;
    line_w = 0;
    int fh = html_font_height(f);
    if (st->line_h_mul) {
        int sx = st->font_px ? (int)st->font_px : 13;
        if (st->line_h_pct)
            line_h = (int)((long long)st->line_h_mul * sx / (100 * LEN_SCALE));
        else
            line_h = (int)((long long)st->line_h_mul * sx / LEN_SCALE);
        if (line_h < 1)
            line_h = 1;
        if (line_h > 240)
            line_h = 240;
    } else {
        line_h = st->line_h ? (int)st->line_h : fh;
    }
    line_ascent = html_font_ascent(f);
    if (line_h > fh)
        line_ascent += (line_h - fh) / 2;
    line_y = cur_y + pending_gap;
    pending_gap = 0;
    line_avail = style_avail(st);
    line_x0 = (int)st->indent + (int)st->shift;
    line_align = st->align;
    line_block = cur_block;
}

static void finish_line(void)
{
    if (line_runs <= 0)
        return;
    if (html_page.line_count >= HTML_LINES_MAX) {
        line_runs = 0;
        overflow = 1;
        return;
    }
    HtmlLine *l = &html_page.lines[html_page.line_count++];
    int off = 0;
    if (line_align == HTML_ALIGN_CENTER)
        off = (line_avail - line_w) / 2;
    else if (line_align == HTML_ALIGN_RIGHT)
        off = line_avail - line_w;
    if (off < 0)
        off = 0;
    l->first = (u16)line_first;
    l->count = (u16)line_runs;
    l->x = (u16)(line_x0 + off);
    l->y = line_y;
    l->w = (u16)line_w;
    l->h = (u8)line_h;
    l->ascent = (u8)line_ascent;
    l->block = (u8)line_block;
    l->align = (u8)line_align;
    l->rule = 0;
    cur_y = line_y + line_h;
    line_runs = 0;
    line_w = 0;
}

static void append_run(const Style *st, const char *s, int n)
{
    if (n <= 0)
        return;
    if (html_page.run_count >= HTML_RUNS_MAX) {
        overflow = 1;
        return;
    }
    if (line_runs == 0)
        begin_line(st);

    /* Adjacent links with no whitespace between them (a very common footer
       pattern) would otherwise run together. */
    char joined[WORD_MAX + 2];
    int pad = 0;
    if (line_runs > 0 && (st->link || st->box)) {
        HtmlRun *prev = &html_page.runs[html_page.run_count - 1];
        if ((prev->bits & (2 | 4)) && s[0] != ' ')
            pad = 1;
    }
    const char *src = s;
    int sn = n;
    if (pad) {
        joined[0] = ' ';
        for (int i = 0; i < n && i < WORD_MAX; i++)
            joined[i + 1] = s[i];
        src = joined;
        sn = n + 1;
    }

    int off = text_append(src, sn);
    if (off < 0) {
        overflow = 1;
        return;
    }
    HtmlRun *r = &html_page.runs[html_page.run_count++];
    r->off = (u16)off;
    r->len = (u16)sn;
    r->font = (u8)eff_font(st);
    r->bits = (u8)((st->underline ? 1 : 0) | (st->link ? 2 : 0) |
                   (st->box ? 4 : 0) | ((st->inline_bg && st->bg != 0xFFFFFFFFu) ? 8 : 0));
    r->link = st->link;
    r->color = st->color;
    r->bg = st->bg;

    line_w += text_w(r->font, src);
    line_runs++;
    int fh = html_font_height(r->font);
    if (fh > line_h) line_h = fh;
    int fa = html_font_ascent(r->font);
    if (fa > line_ascent) line_ascent = fa;
}

static void place_text(const Style *st, const char *s, int n)
{
    if (st->hide_text)
        return;
    int font = eff_font(st);
    int guard = 0;
    int pos = 0;
    while (pos < n && guard++ < 400) {
        int w = measure_n(font, s + pos, n - pos);
        /* No line has started yet, so ask the style for the width it will
           get rather than trusting the previous line's. */
        int avail = line_runs > 0 ? line_avail : style_avail(st);
        if (!st->nowrap && line_runs > 0 && line_w + w > avail) {
            finish_line();
            if (s[pos] == ' ')
                pos++;
            continue;
        }
        if (!st->nowrap && line_runs == 0 && w > avail) {
            int cut = fit_prefix(font, s + pos, n - pos, avail);
            append_run(st, s + pos, cut);
            finish_line();
            pos += cut;
            continue;
        }
        append_run(st, s + pos, n - pos);
        break;
    }
}

static void flush_word(void)
{
    if (!word_len)
        return;
    Style *st = cur_style();
    char tmp[WORD_MAX + 4];
    int tn = 0;
    if (line_runs > 0 && pending_row_gap)
        tmp[tn++] = ' ';
    else if (line_runs > 0 && pending_space && !st->pre)
        tmp[tn++] = ' ';
    pending_row_gap = 0;
    for (int i = 0; i < word_len; i++)
        tmp[tn++] = word_buf[i];
    tmp[tn] = 0;
    word_len = 0;
    pending_space = 0;
    if (st->transform) {
        int first = 1;
        for (int i = 0; i < tn; i++) {
            char c = tmp[i];
            if (is_space(c)) {
                first = 1;
                continue;
            }
            if (st->transform == 1)
                tmp[i] = upper_c(c);
            else if (st->transform == 2)
                tmp[i] = lower_c(c);
            else if (st->transform == 3 && first)
                tmp[i] = upper_c(c);
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                first = 0;
        }
    }
    place_text(st, tmp, tn);
}

static void break_line(void)
{
    flush_word();
    if (line_runs) {
        finish_line();
    } else {
        ensure_gap();
        cur_y += html_font_height(eff_font(cur_style()));
    }
}

static void word_push(char c)
{
    if (word_len >= WORD_MAX) {
        flush_word();
        pending_space = 0;
    }
    word_buf[word_len++] = c;
}

/* ------------------------------------------------------------------------- */
/*  Block boxes                                                               */
/* ------------------------------------------------------------------------- */
/* The box a block occupies: the parent offers ``W_REF - indent`` pixels,
   which a max-width, an explicit width and margin:auto reshape. */
static void block_metrics(const Style *st, int *off, int *out_w)
{
    int avail = W_REF - (int)st->indent - (int)st->margin_l -
                (int)st->margin_r;
    if (avail < 32) avail = 32;
    int w = avail;
    int extra = st->border_box ? 0 : (int)st->pad_l + (int)st->pad_r;
    int lim = st->max_w ? (int)st->max_w + extra : 0;
    if (lim && lim < w) w = lim;
    if (st->w) {
        int ww = (int)st->w + extra;
        if (ww < w) w = ww;
    }
    int minw = (int)st->min_w + extra;
    if (minw && w < minw) {
        w = minw;
        if (w > avail) w = avail;
    }
    if (w < 32) w = 32;
    int o = (int)st->margin_l + (st->center ? (avail - w) / 2 : 0);
    *off = o < 0 ? 0 : o;
    *out_w = w;
}

static int block_new(const Style *st, int off, int w)
{
    if (html_page.block_count >= HTML_BLOCKS_MAX)
        return 0;
    HtmlBlock *b = &html_page.blocks[html_page.block_count++];
    b->y = cur_y;
    b->h = 0;
    b->x = (u16)(st->indent + st->shift + off);
    b->w = (u16)w;
    b->bg = st->bg;
    b->border = st->border;
    b->pad_l = st->pad_l;
    b->pad_r = st->pad_r;
    b->has_bg = st->has_bg;
    b->has_border = st->has_border;
    b->bsides = st->bsides;
    b->radius = st->radius;
    /* A background image on an auto-height container would be stretched
       over all of its content; only a box that sizes itself gets one. */
    b->bg_img = st->h ? st->bg_img : 0;
    return html_page.block_count;   /* 1-based */
}

static void form_pop(void);

static void pop_tag(void)
{
    if (sp <= 1)
        return;
    TagEnt *e = &stack[sp - 1];
    if (str_eq(e->name, "form"))
        form_pop();
    if (e->st.hidden && hidden_depth > 0)
        hidden_depth--;
    if (e->is_block) {
        flush_word();
        finish_line();
        if (e->st.pad_b)
            cur_y += e->st.pad_b;
        if (e->block_id) {
            HtmlBlock *b = &html_page.blocks[e->block_id - 1];
            b->h = cur_y - b->y;
            int vpad = e->st.border_box ? 0 :
                       (int)e->st.pad_t + (int)e->st.pad_b;
            /* a fixed height wins when the content is shorter */
            int fixed_h = e->st.h ? (int)e->st.h + vpad : 0;
            if (b->h < fixed_h) {
                b->h = fixed_h;
                if (cur_y < b->y + b->h)
                    cur_y = b->y + b->h;
            }
            if (e->st.max_h && b->h > (int)e->st.max_h + vpad)
                b->h = (int)e->st.max_h + vpad;
            int min_h = e->st.min_h ? (int)e->st.min_h + vpad : 0;
            if (min_h && b->h < min_h) {
                b->h = min_h;
                if (cur_y < b->y + b->h)
                    cur_y = b->y + b->h;
            }
            if (b->h < 0) b->h = 0;
        }
        W_REF = e->w_ref;
        if (e->st.margin_bottom > pending_gap)
            pending_gap = e->st.margin_bottom;
    }
    if (css_var_count > (int)e->var_mark)
        css_var_count = e->var_mark;
    else if (css_var_count < 0)
        css_var_count = 0;
    sp--;
    cur_block = 0;
    for (int i = sp - 1; i >= 1; i--) {
        if (stack[i].block_id) {
            cur_block = stack[i].block_id;
            break;
        }
    }
}

static void push_tag(const char *name, const Style *st, int is_block,
                    const char *cls, const char *id)
{
    if (sp >= TAG_MAX)
        return;
    TagEnt *e = &stack[sp++];
    int k = 0;
    while (name[k] && k < 9) { e->name[k] = name[k]; k++; }
    e->name[k] = 0;
    k = 0;
    while (cls && cls[k] && k < 63) { e->cls[k] = cls[k]; k++; }
    e->cls[k] = 0;
    k = 0;
    while (id && id[k] && k < 31) { e->id[k] = id[k]; k++; }
    e->id[k] = 0;
    e->st = *st;
    e->w_ref = W_REF;
    e->is_block = (u8)is_block;
    e->row = st->row;
    e->list_kind = 0;
    e->list_i = 0;
    e->block_id = 0;
    e->var_mark = g_new_var_mark;
    e->child_count = 0;
    e->attr_off = g_new_attr_off;
    e->attr_len = g_new_attr_len;
}

/* ------------------------------------------------------------------------- */
/*  Entities                                                                  */
/* ------------------------------------------------------------------------- */
static const struct {
    const char *name;
    const char *text;
} entities[] = {
    { "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" },
    { "apos", "'" }, { "nbsp", " " }, { "copy", "(c)" }, { "reg", "(R)" },
    { "trade", "TM" }, { "hellip", "..." }, { "mdash", "-" },
    { "ndash", "-" }, { "rsquo", "'" }, { "lsquo", "'" },
    { "ldquo", "\"" }, { "rdquo", "\"" }, { "bull", "*" },
    { "middot", "." }, { "sect", "S" }, { "para", "P" },
    { "deg", "o" }, { "plusmn", "+/-" }, { "times", "x" },
    { "divide", "/" }, { "frac12", "1/2" }, { "euro", "EUR" },
    { "pound", "GBP" }, { "yen", "JPY" }, { "cent", "c" },
    { "laquo", "<<" }, { "raquo", ">>" }, { "szlig", "ss" },
    { "auml", "a" }, { "ouml", "o" }, { "uuml", "u" },
    { "Auml", "A" }, { "Ouml", "O" }, { "Uuml", "U" },
    { "szlig", "ss" }, { "shy", "" },
};

/* Decode an entity at s[0] == '&'.  Returns bytes consumed, fills dst. */
/* Fold the accented Latin range onto ASCII: the kernel font is a 96 glyph
   Latin-1 set, and a readable "Lodz" beats a row of question marks. */
static char latin_fold(int v)
{
    if (v >= 0xC0 && v <= 0xC5) return 'A';
    if (v == 0xC6) return 'A';
    if (v == 0xC7) return 'C';
    if (v >= 0xC8 && v <= 0xCB) return 'E';
    if (v >= 0xCC && v <= 0xCF) return 'I';
    if (v == 0xD0) return 'D';
    if (v == 0xD1) return 'N';
    if (v >= 0xD2 && v <= 0xD6) return 'O';
    if (v == 0xD8) return 'O';
    if (v >= 0xD9 && v <= 0xDC) return 'U';
    if (v == 0xDD) return 'Y';
    if (v == 0xDF) return 's';
    if (v >= 0xE0 && v <= 0xE5) return 'a';
    if (v == 0xE6) return 'a';
    if (v == 0xE7) return 'c';
    if (v >= 0xE8 && v <= 0xEB) return 'e';
    if (v >= 0xEC && v <= 0xEF) return 'i';
    if (v == 0xF0) return 'd';
    if (v == 0xF1) return 'n';
    if (v >= 0xF2 && v <= 0xF6) return 'o';
    if (v == 0xF8) return 'o';
    if (v >= 0xF9 && v <= 0xFC) return 'u';
    if (v == 0xFD || v == 0xFF) return 'y';
    switch (v) {
    case 0x104: case 0x105: return v == 0x104 ? 'A' : 'a';
    case 0x106: case 0x107: return v == 0x106 ? 'C' : 'c';
    case 0x10C: case 0x10D: return v == 0x10C ? 'C' : 'c';
    case 0x118: case 0x119: return v == 0x118 ? 'E' : 'e';
    case 0x11A: case 0x11B: return v == 0x11A ? 'E' : 'e';
    case 0x139: case 0x13A: return v == 0x139 ? 'L' : 'l';
    case 0x141: case 0x142: return v == 0x141 ? 'L' : 'l';
    case 0x143: case 0x144: return v == 0x143 ? 'N' : 'n';
    case 0x147: case 0x148: return v == 0x147 ? 'N' : 'n';
    case 0x154: case 0x155: return v == 0x154 ? 'R' : 'r';
    case 0x158: case 0x159: return v == 0x158 ? 'R' : 'r';
    case 0x15A: case 0x15B: return v == 0x15A ? 'S' : 's';
    case 0x15E: case 0x15F: return v == 0x15E ? 'S' : 's';
    case 0x162: case 0x163: return v == 0x162 ? 'T' : 't';
    case 0x16A: case 0x16B: return v == 0x16A ? 'U' : 'u';
    case 0x179: case 0x17A: return v == 0x179 ? 'Z' : 'z';
    case 0x17B: case 0x17C: return v == 0x17B ? 'Z' : 'z';
    default: break;
    }
    return '?';
}

static int entity_decode(const char *s, int avail, char *dst, int *dlen)
{
    int i = 1;
    if (i < avail && s[i] == '#') {
        i++;
        int v = 0, digits = 0;
        if (i < avail && (s[i] == 'x' || s[i] == 'X')) {
            i++;
            while (i < avail && hex_val(s[i]) >= 0) {
                v = v * 16 + hex_val(s[i]);
                i++;
                digits++;
            }
        } else {
            while (i < avail && is_digit(s[i])) {
                v = v * 10 + (s[i] - '0');
                i++;
                digits++;
            }
        }
        if (!digits || i >= avail || s[i] != ';')
            return 0;
        char c;
        if (v == 160) c = ' ';
        else if (v >= 32 && v < 127) c = (char)v;
        else if (v == 0x2018 || v == 0x2019) c = '\'';
        else if (v == 0x201C || v == 0x201D) c = '"';
        else if (v == 0x2013 || v == 0x2014) c = '-';
        else if (v == 0x2026) c = '.';
        else c = latin_fold(v);
        dst[0] = c;
        *dlen = 1;
        return i + 1;
    }
    int s0 = i;
    while (i < avail && i - s0 < 10 &&
           ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z') ||
            is_digit(s[i])))
        i++;
    if (i >= avail || s[i] != ';' || i == s0)
        return 0;
    int nl = i - s0;
    for (unsigned k = 0; k < sizeof(entities) / sizeof(entities[0]); k++) {
        int el = (int)strlen(entities[k].name);
        if (el != nl)
            continue;
        int m = 0;
        while (m < nl && entities[k].name[m] == s[s0 + m]) m++;
        if (m != nl)
            continue;
        int tn = (int)strlen(entities[k].text);
        if (tn > 7) tn = 7;
        for (int q = 0; q < tn; q++)
            dst[q] = entities[k].text[q];
        *dlen = tn;
        return i + 1;
    }
    return 0;
}

/* Decode entities inside an attribute value (URLs in particular). */
static void attr_decode(const char *src, int n, char *dst, int max)
{
    int i = 0, o = 0;
    while (i < n && o < max - 8) {
        if (src[i] == '&') {
            char eb[8];
            int el = 0;
            int used = entity_decode(src + i, n - i, eb, &el);
            if (used > 0) {
                for (int k = 0; k < el && o < max - 1; k++)
                    dst[o++] = eb[k];
                i += used;
                continue;
            }
        }
        dst[o++] = src[i++];
    }
    dst[o] = 0;
}

/* ------------------------------------------------------------------------- */
/*  Tag classification                                                        */
/* ------------------------------------------------------------------------- */
static int is_block_tag(const char *n)
{
    static const char *names[] = {
        "html", "body", "div", "p", "h1", "h2", "h3", "h4", "h5", "h6",
        "ul", "ol", "li", "dl", "dt", "dd", "table", "thead", "tbody",
        "tfoot", "tr", "section", "article", "header", "footer", "nav",
        "aside", "main", "form", "fieldset", "blockquote", "pre",
        "figure", "figcaption", "address", "center", "details", "summary",
        "hr", "head", "noscript", "title",
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (str_eq(n, names[i]))
            return 1;
    return 0;
}

static int is_void_tag(const char *n)
{
    static const char *names[] = {
        "br", "hr", "img", "input", "meta", "link", "base", "wbr",
        "source", "area", "col", "embed", "param", "track", "image",
        "path", "use", "circle", "rect", "stop", "animate",
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (str_eq(n, names[i]))
            return 1;
    return 0;
}

static void apply_defaults(const char *n, Style *st)
{
    if (str_eq(n, "h1")) {
        st->font = HTML_FONT_TITLE;
        st->font_px = 19;
        st->bold = 0;
        st->margin_top = 12; st->margin_bottom = 8;
    } else if (str_eq(n, "h2")) {
        st->font = HTML_FONT_LARGE;
        st->font_px = 15;
        st->bold = 1;
        st->margin_top = 10; st->margin_bottom = 6;
    } else if (str_eq(n, "h3") || str_eq(n, "h4") ||
               str_eq(n, "h5") || str_eq(n, "h6")) {
        st->bold = 1;
        st->margin_top = 8; st->margin_bottom = 5;
    } else if (str_eq(n, "p")) {
        st->margin_top = 5; st->margin_bottom = 5;
    } else if (str_eq(n, "ul") || str_eq(n, "ol")) {
        st->indent = (u16)(st->indent + 18);
        st->margin_top = 3; st->margin_bottom = 3;
    } else if (str_eq(n, "li")) {
        st->margin_top = 1; st->margin_bottom = 1;
    } else if (str_eq(n, "blockquote")) {
        st->indent = (u16)(st->indent + 20);
        st->margin_top = 6; st->margin_bottom = 6;
    } else if (str_eq(n, "pre")) {
        st->pre = 1;
        st->font = HTML_FONT_BODY;
        st->margin_top = 6; st->margin_bottom = 6;
    } else if (str_eq(n, "center")) {
        st->align = HTML_ALIGN_CENTER;
    } else if (str_eq(n, "table")) {
        st->margin_top = 4; st->margin_bottom = 4;
    } else if (str_eq(n, "tr")) {
        st->margin_top = 1; st->margin_bottom = 1;
    } else if (str_eq(n, "td") || str_eq(n, "th")) {
        st->iblock = 1;
    } else if (str_eq(n, "b") || str_eq(n, "strong") || str_eq(n, "th")) {
        st->bold = 1;
    } else if (str_eq(n, "a")) {
        st->color = DEFAULT_LINK;
        st->underline = 1;
    } else if (str_eq(n, "small")) {
        st->font = HTML_FONT_BODY;
    }
}

/* ------------------------------------------------------------------------- */
/*  Attributes                                                                */
/* ------------------------------------------------------------------------- */
static int attr_get(const char *t, int n, const char *name,
                    char *out, int max)
{
    int i = 0;
    while (i < n) {
        while (i < n && is_space(t[i])) i++;
        int ns = i;
        while (i < n && !is_space(t[i]) && t[i] != '=' && t[i] != '>') i++;
        int ne = i;
        while (i < n && is_space(t[i])) i++;
        int has_val = 0;
        if (i < n && t[i] == '=') {
            i++;
            has_val = 1;
            while (i < n && is_space(t[i])) i++;
        }
        int vs = i, ve = i;
        if (has_val) {
            if (i < n && (t[i] == '"' || t[i] == '\'')) {
                char q = t[i++];
                vs = i;
                while (i < n && t[i] != q) i++;
                ve = i;
                if (i < n) i++;
            } else {
                vs = i;
                while (i < n && !is_space(t[i]) && t[i] != '>') i++;
                ve = i;
            }
        }
        if (ne > ns && ci_eqn(t + ns, ne - ns, name)) {
            int k = 0;
            while (vs < ve && k < max - 1)
                out[k++] = t[vs++];
            out[k] = 0;
            return 1;
        }
        if (i <= ns)
            i = ns + 1;
    }
    return 0;
}

static void add_link(Style *st, const char *href)
{
    if (!href[0] || html_page.link_count >= HTML_LINKS_MAX) {
        st->link = 0;
        return;
    }
    char url[HTML_URL_MAX];
    attr_decode(href, (int)strlen(href), url, sizeof(url));
    if (!url[0]) {
        st->link = 0;
        return;
    }
    int k = 0;
    while (url[k] && k < HTML_URL_MAX - 1) {
        html_page.links[html_page.link_count][k] = url[k];
        k++;
    }
    html_page.links[html_page.link_count][k] = 0;
    st->link = (u8)(html_page.link_count + 1);
    html_page.link_count++;
}

/* ------------------------------------------------------------------------- */
/*  Tag handling                                                              */
/* ------------------------------------------------------------------------- */
static void style_from_attrs(Style *st, const char *at, int an,
                             const char *style_attr, const char *cls,
                             const char *id, const char *name,
                             int child_idx)
{
    char v[192];

    if (attr_get(at, an, "color", v, sizeof(v))) {
        u32 c;
        if (color_parse(v, (int)strlen(v), &c))
            st->color = c;
    }
    if (attr_get(at, an, "bgcolor", v, sizeof(v))) {
        u32 c;
        if (color_parse(v, (int)strlen(v), &c)) {
            st->bg = c;
            st->has_bg = 1;
        }
    }
    if (attr_get(at, an, "align", v, sizeof(v))) {
        if (ci_has(v, (int)strlen(v), "center"))
            st->align = HTML_ALIGN_CENTER;
        else if (ci_has(v, (int)strlen(v), "right"))
            st->align = HTML_ALIGN_RIGHT;
        else if (ci_has(v, (int)strlen(v), "left"))
            st->align = HTML_ALIGN_LEFT;
    }
    if (attr_get(at, an, "size", v, sizeof(v))) {
        int px = 0;
        for (int i = 0; v[i]; i++)
            if (is_digit(v[i])) px = px * 10 + (v[i] - '0');
        if (px >= 1 && px <= 7)
            st->font = (u8)size_to_font(px <= 2 ? 11 : px == 3 ? 13 :
                                        px == 4 ? 15 : px == 5 ? 19 : 24);
    }

    if (at && an > 0) {
        char hv[8];
        if (attr_get(at, an, "hidden", hv, sizeof(hv)))
            st->hidden = 1;
    }

    css_apply(name, cls, id, at, an, child_idx, st);

    if (style_attr[0])
        decls_apply(st, style_attr, (int)strlen(style_attr));
}

static void open_style_tag(void)
{
    int start = g_skip_to;
    int close = find_ci(g_src, start, g_len, "</style");
    int end = close < 0 ? g_len : close;
    int n = end - start;
    if (n > 0) {
        if (n > CSS_SRC_MAX - css_src_len)
            n = CSS_SRC_MAX - css_src_len;
        int old = css_src_len;
        for (int i = 0; i < n; i++)
            css_src[css_src_len + i] = g_src[start + i];
        css_src_len += n;
        css_src[css_src_len] = 0;
        css_parse(css_src + old, n);
    }
    if (close < 0) {
        g_skip_to = g_len;
    } else {
        int gt = find_tag_end(g_src, close + 7, g_len);
        g_skip_to = gt + 1;
    }
}

#define JS_SRC_MAX 24576
static char js_src[JS_SRC_MAX];
static int js_src_len;

const char *html_scripts(void) { return js_src; }
int html_script_len(void) { return js_src_len; }
void html_script_reset(void) { js_src_len = 0; if (JS_SRC_MAX) js_src[0] = 0; }

static void open_script_tag(void)
{
    int start = g_skip_to;
    int close = find_ci(g_src, start, g_len, "</script");
    if (close < 0) {
        g_skip_to = g_len;
    } else {
        int gt = find_tag_end(g_src, close + 8, g_len);
        g_skip_to = gt + 1;
    }

    /* Keep the body for the interpreter.  External scripts are skipped:
       fetching them needs another round trip through the network stack and
       the pages this browser opens put their code inline. */
    if (close > start) {
        int room = JS_SRC_MAX - 1 - js_src_len;
        int n = close - start;
        if (n > room)
            n = room;
        for (int i = 0; i < n; i++) {
            char c = g_src[start + i];
            js_src[js_src_len++] = c;
        }
        if (js_src_len < JS_SRC_MAX - 1)
            js_src[js_src_len++] = '\n';
        js_src[js_src_len] = 0;
    }
}

/* An empty text field still has to be visible: draw the box its CSS asks
   for, as a block, so it gets a background and a border like any other. */
static int field_block;          /* 1-based block of the last text field */

/* The form a field belongs to, so that Enter can submit it.  Forms do not
   nest in valid markup, but a stray close tag must not clear the wrong one,
   hence a small stack. */
static struct {
    char action[HTML_URL_MAX];
} form_stack[4];
static int form_sp;

static void form_push(const char *at, int an)
{
    if (form_sp >= 4)
        return;
    char v[HTML_URL_MAX];
    v[0] = 0;
    attr_get(at, an, "action", v, sizeof(v));
    char dec[HTML_URL_MAX];
    dec[0] = 0;
    if (v[0])
        attr_decode(v, (int)strlen(v), dec, sizeof(dec));
    int k = 0;
    while (dec[k] && k < HTML_URL_MAX - 1) {
        form_stack[form_sp].action[k] = dec[k];
        k++;
    }
    form_stack[form_sp].action[k] = 0;
    form_sp++;
}

static void form_pop(void)
{
    if (form_sp > 0)
        form_sp--;
}

/* Remember a text field so a click can put the caret in it. */
static void field_register(const Style *st, const char *at, int an,
                           int x, int y, int w, int h)
{
    if (html_page.field_count >= HTML_FIELDS_MAX)
        return;
    char name[64], value[96], type[24], id[32];
    name[0] = value[0] = type[0] = id[0] = 0;
    attr_get(at, an, "name", name, sizeof(name));
    attr_get(at, an, "id", id, sizeof(id));
    attr_get(at, an, "value", value, sizeof(value));
    attr_get(at, an, "type", type, sizeof(type));
    HtmlField *f = &html_page.fields[html_page.field_count++];
    memset(f, 0, sizeof(*f));
    {
        int q = 0;
        while (id[q] && q < (int)sizeof(f->id) - 1) {
            f->id[q] = id[q];
            q++;
        }
        f->id[q] = 0;
    }
    f->x = (u16)x;
    f->y = y;
    f->w = (u16)w;
    f->h = (u16)h;
    f->password = ci_has(type, (int)strlen(type), "password");
    int k = 0;
    char dec[96];
    if (name[0]) {
        attr_decode(name, (int)strlen(name), dec, sizeof(dec));
        for (k = 0; dec[k] && k < (int)sizeof(f->name) - 1; k++)
            f->name[k] = dec[k];
        f->name[k] = 0;
    }
    if (value[0]) {
        attr_decode(value, (int)strlen(value), dec, sizeof(dec));
        for (k = 0; dec[k] && k < (int)sizeof(f->value) - 1; k++)
            f->value[k] = dec[k];
        f->value[k] = 0;
        f->len = (u8)k;
    }
    if (form_sp > 0) {
        for (k = 0; form_stack[form_sp - 1].action[k] && k < HTML_URL_MAX - 1;
             k++)
            f->action[k] = form_stack[form_sp - 1].action[k];
        f->action[k] = 0;
    }
    (void)st;
}

static void input_field(const Style *st, const char *at, int an)
{
    flush_word();
    finish_line();
    ensure_gap();
    int avail = style_avail(st);
    int w = st->w ? (int)st->w : (avail > 240 ? 240 : avail);
    if (w > avail) w = avail;
    if (w < 32) w = 32;
    int h = st->h ? (int)st->h : 22;
    if (h < 18) h = 18;
    if (h > 64) h = 64;

    Style f = *st;
    f.bg = 0xFFFFFFFFu;
    f.has_bg = 1;
    f.inline_bg = 0;
    f.bg_img = 0;
    f.has_border = 1;
    f.bsides = 15;
    f.border = 0xFFC8D2E4u;
    /* A field inside a box that already has a background (the white pill of
       a search form) needs no box of its own: the container is the box. */
    if (cur_block && html_page.blocks[cur_block - 1].has_bg) {
        f.has_border = 0;
        f.bsides = 0;
    }
    f.w = (u16)w;
    f.h = (u16)h;

    int b = block_new(&f, 0, w);
    if (b) {
        HtmlBlock *bb = &html_page.blocks[b - 1];
        bb->h = h;
        cur_y = bb->y + h;
        field_block = b;
        field_register(st, at, an, bb->x, bb->y, bb->w, h);
    } else {
        cur_y += h;
        field_block = 0;
    }
    pending_gap = 0;
}

/* An absolutely positioned icon inside a field (the magnifier of a search
   box) is not part of the flow, but it is part of the picture: paint it at
   the field's right edge instead of dropping it. */
static int field_icon(const Style *st)
{
    if (!field_block || !st->bg_img)
        return 0;
    HtmlBlock *fb = &html_page.blocks[field_block - 1];
    if (cur_y != fb->y + fb->h)
        return 0;                     /* not the field we just drew */
    /* The icon belongs to the edge of the enclosing box when there is one:
       a search form reserves its right padding for the button. */
    HtmlBlock *edge = fb;
    if (cur_block && cur_block != field_block) {
        HtmlBlock *cb = &html_page.blocks[cur_block - 1];
        if (cb->w > fb->w && cb->y <= fb->y)
            edge = cb;
    }
    const Img *pic = res_image_get((int)st->bg_img - 1);
    if (!pic || pic->w <= 0 || pic->h <= 0)
        return 0;
    if (html_page.image_count >= HTML_IMAGES_MAX)
        return 0;
    int iw = pic->w, ih = pic->h;
    int room = (int)fb->h - 6;
    if (room < 8)
        room = 8;
    if (ih > room) {
        iw = iw * room / ih;
        ih = room;
    }
    if (iw > (int)fb->w / 2) {
        ih = ih * ((int)fb->w / 2) / iw;
        iw = (int)fb->w / 2;
    }
    if (iw < 1 || ih < 1)
        return 0;
    HtmlImage *hi = &html_page.images[html_page.image_count++];
    hi->x = (i32)edge->x + (i32)edge->w - iw - 4;
    hi->y = fb->y + (fb->h - ih) / 2;
    hi->w = (u16)iw;
    hi->h = (u16)ih;
    hi->img = (u16)(st->bg_img - 1);
    return 1;
}

static void input_label(Style *st, const char *at, int an)
{
    char v[96];
    char type[24];
    type[0] = 0;
    attr_get(at, an, "type", type, sizeof(type));
    if (ci_has(type, (int)strlen(type), "hidden"))
        return;

    /* A button's caption is its value; title and placeholder are tooltips
       and ghost text, and only stand in for a text field's content. */
    int tl = (int)strlen(type);
    int is_button = ci_has(type, tl, "submit") || ci_has(type, tl, "reset") ||
                    ci_has(type, tl, "button") || ci_has(type, tl, "image");

    const char *src = 0;
    if (attr_get(at, an, "value", v, sizeof(v)) && v[0])
        src = v;
    else if (!is_button) {
        if (attr_get(at, an, "placeholder", v, sizeof(v)) && v[0])
            src = v;
        else if (attr_get(at, an, "aria-label", v, sizeof(v)) && v[0])
            src = v;
    }
    /* A text-like field is a box with an editable value that the browser
       draws; checkboxes, radios and file pickers stay plain labels. */
    int is_text = !type[0] || ci_eqn(type, tl, "text") ||
                  ci_eqn(type, tl, "search") || ci_eqn(type, tl, "email") ||
                  ci_eqn(type, tl, "url") || ci_eqn(type, tl, "tel") ||
                  ci_eqn(type, tl, "number") || ci_eqn(type, tl, "password");
    if (!is_button && is_text) {
        input_field(st, at, an);
        return;
    }

    /* An icon-only submit button is a picture in CSS: the field alone reads
       correctly without a stray box beside it. */
    if (is_button && !src)
        return;

    if (!is_button) {
        input_field(st, at, an);
        return;
    }

    char label[120];
    int ln = 0;
    label[ln++] = ' ';
    if (src) {
        char dec[96];
        attr_decode(src, (int)strlen(src), dec, sizeof(dec));
        for (int i = 0; dec[i] && ln < 60; i++)
            label[ln++] = dec[i];
    } else {
        for (int i = 0; i < 24; i++)
            label[ln++] = ' ';
    }
    label[ln++] = ' ';
    label[ln] = 0;

    Style in = *st;
    in.box = 1;
    in.underline = 0;
    if (in.color == DEFAULT_LINK)
        in.color = DEFAULT_INK;
    place_text(&in, label, ln);
}

static void handle_open(const char *name, const char *at, int an)
{
    if (str_eq(name, "style")) {
        open_style_tag();
        return;
    }
    if (str_eq(name, "script")) {
        open_script_tag();
        return;
    }
    if (str_eq(name, "head")) {
        flush_word();
        g_in_head = 1;
        return;
    }
    if (str_eq(name, "title") && g_in_head)
        return;

    int is_block = is_block_tag(name);

    /* An open <p> or <li> is closed implicitly by the next block. */
    if (is_block && sp > 1 &&
        (str_eq(stack[sp - 1].name, "p") || str_eq(stack[sp - 1].name, "li")))
        pop_tag();

    int child_idx = stack[sp - 1].child_count + 1;
    stack[sp - 1].child_count++;
    g_new_child_idx = child_idx;
    g_new_attr_off = (int)(at - g_src);
    g_new_attr_len = an;
    int var_mark = css_var_count;
    g_new_var_mark = (u16)var_mark;

    Style st = *cur_style();
    st.abs = 0;                  /* positioning is not inherited */
    st.margin_l = 0;
    st.margin_r = 0;
    st.pad_l = 0;
    st.pad_r = 0;
    st.pad_t = 0;
    st.pad_b = 0;
    st.min_w = 0;
    st.min_h = 0;
    st.max_h = 0;
    st.radius = 0;
    st.border_box = 0;
    if (is_block)
        block_reset(&st);

    apply_defaults(name, &st);

    char cls[96], id[48], style_attr[256], href[HTML_URL_MAX];
    cls[0] = id[0] = style_attr[0] = href[0] = 0;
    attr_get(at, an, "class", cls, sizeof(cls));
    attr_get(at, an, "id", id, sizeof(id));
    attr_get(at, an, "style", style_attr, sizeof(style_attr));
    int has_href = attr_get(at, an, "href", href, sizeof(href));

    style_from_attrs(&st, at, an, style_attr, cls, id, name, child_idx);

    /* display:block on a tag that is inline by default: a logo link or a
       styled span is a box like any other. */
    if (!is_block && st.blockify) {
        is_block = 1;
        st.blockify = 0;
        st.margin_top = 0;
        st.margin_bottom = 0;
    }

    /* An absolutely positioned inline element is an overlay: the magnifier
       in a search field, a badge, a full-card link.  It does not take part
       in the flow, and stacking it anyway would push the page apart. */
    if (st.abs) {
        /* An icon inside the field we just drew is painted there; anything
           else absolutely positioned is laid out as if it flowed, which is
           closer to the truth than dropping a whole column of the page. */
        if (field_icon(&st) || !is_block)
            st.hidden = 1;
    }

    if (str_eq(name, "a") && has_href && href[0])
        add_link(&st, href);

    /* An element the stylesheet hides contributes nothing at all; it is
       still pushed so that its closing tag pops it, and so that unbalanced
       markup cannot leave the rest of the page hidden. */
    if (st.hidden) {
        if (!is_void_tag(name)) {
            push_tag(name, &st, 0, cls, id);
            hidden_depth++;
        } else if (css_var_count > var_mark) {
            css_var_count = var_mark;
        }
        return;
    }

    if (str_eq(name, "br")) {
        flush_word();
        break_line();
        pending_space = 0;
        if (css_var_count > var_mark) css_var_count = var_mark;
        return;
    }
    if (str_eq(name, "hr")) {
        flush_word();
        finish_line();
        ensure_gap();
        if (html_page.line_count < HTML_LINES_MAX) {
            HtmlLine *l = &html_page.lines[html_page.line_count++];
            l->first = 0;
            l->count = 0;
            l->x = st.indent;
            l->y = cur_y;
            l->w = (u16)style_avail(&st);
            l->h = 10;
            l->ascent = 0;
            l->block = 0;
            l->align = 0;
            l->rule = 1;
            cur_y += 10;
        }
        pending_gap = st.margin_bottom;
        if (css_var_count > var_mark) css_var_count = var_mark;
        return;
    }
    if (str_eq(name, "img")) {
        char src[HTML_URL_MAX], alt[96], wa[16], ha[16];
        src[0] = alt[0] = wa[0] = ha[0] = 0;
        attr_get(at, an, "src", src, sizeof(src));
        attr_get(at, an, "alt", alt, sizeof(alt));
        attr_get(at, an, "width", wa, sizeof(wa));
        attr_get(at, an, "height", ha, sizeof(ha));

        int idx = -1;
        if (src[0]) {
            char dec[HTML_URL_MAX], full[HTML_URL_MAX];
            attr_decode(src, (int)strlen(src), dec, sizeof(dec));
            if (!(dec[0] == 'd' && dec[1] == 'a' && dec[2] == 't' &&
                  dec[3] == 'a' && dec[4] == ':')) {
                res_join(g_base, dec, full, sizeof(full));
                idx = res_image_index(full);
            }
        }

        const Img *im = res_image_get(idx);
        if (im && im->w > 0 && im->h > 0) {
            flush_word();
            finish_line();
            ensure_gap();

            int avail = style_avail(&st);
            int w = im->w, h = im->h;
            int want_w = 0, want_h = 0;
            for (int i = 0; wa[i]; i++)
                if (wa[i] >= '0' && wa[i] <= '9')
                    want_w = want_w * 10 + (wa[i] - '0');
            for (int i = 0; ha[i]; i++)
                if (ha[i] >= '0' && ha[i] <= '9')
                    want_h = want_h * 10 + (ha[i] - '0');
            if (want_w > 0 && want_w < 4000) {
                w = want_w;
                h = want_h > 0 ? want_h : im->h * want_w / im->w;
            }
            if (w > avail) {
                h = h * avail / w;
                w = avail;
            }
            if (h > 640) {
                w = w * 640 / h;
                h = 640;
            }
            if (w < 1) w = 1;
            if (h < 1) h = 1;

            if (html_page.image_count < HTML_IMAGES_MAX) {
                HtmlImage *hi = &html_page.images[html_page.image_count++];
                int x = (int)st.indent + (int)st.pad_l;
                if (st.align == HTML_ALIGN_CENTER)
                    x += (avail - w) / 2;
                else if (st.align == HTML_ALIGN_RIGHT)
                    x += avail - w;
                hi->x = x;
                hi->y = cur_y;
                hi->w = (u16)w;
                hi->h = (u16)h;
                hi->img = (u16)idx;
            }
            cur_y += h + 4;
            pending_gap = 0;
            if (css_var_count > var_mark) css_var_count = var_mark;
            return;
        }

        if (alt[0]) {
            flush_word();
            for (int i = 0; alt[i] && i < 60; i++)
                word_push(alt[i]);
            flush_word();
        }
        if (css_var_count > var_mark) css_var_count = var_mark;
        return;
    }
    if (str_eq(name, "form"))
        form_push(at, an);
    if (str_eq(name, "input")) {
        flush_word();
        input_label(&st, at, an);
        flush_word();
        if (css_var_count > var_mark) css_var_count = var_mark;
        return;
    }
    int suppress_break = 0;
    if (str_eq(name, "li")) {
        flush_word();
        finish_line();
        suppress_break = 1;
        int kind = 0, idx = 1;
        for (int i = sp - 1; i >= 1; i--) {
            if (stack[i].list_kind) {
                kind = stack[i].list_kind;
                stack[i].list_i++;
                idx = stack[i].list_i;
                break;
            }
        }
        char mark[12];
        int mn = 0;
        if (kind == 2) {
            if (idx >= 10) mark[mn++] = (char)('0' + idx / 10);
            mark[mn++] = (char)('0' + idx % 10);
            mark[mn++] = '.';
        } else {
            mark[mn++] = (char)0x95;   /* bullet: rendered as a fallback */
            mark[mn++] = (char)0xB7;
        }
        mark[mn++] = ' ';
        mark[mn] = 0;
        /* The glyph set has no bullet, so use an ASCII disc. */
        if (kind != 2) {
            mark[0] = '*';
            mark[1] = ' ';
            mark[2] = 0;
        }
        for (int i = 0; mark[i]; i++)
            word_push(mark[i]);
        pending_space = 1;
        st.margin_top = 0;
        st.margin_bottom = 0;
    }
    if (str_eq(name, "ul") || str_eq(name, "ol")) {
        flush_word();
        finish_line();
        st.margin_top = 0;
        st.margin_bottom = 0;
    }
    if (str_eq(name, "tr") || str_eq(name, "table")) {
        flush_word();
        finish_line();
    }

    /* A flex container lays its children out in a row; approximate that by
       treating direct children as inline blocks. */
    if (is_block && (st.iblock || (sp > 1 && stack[sp - 1].row))) {
        is_block = 0;
        st.iblock = 1;
    }
    if (st.iblock && !is_block) {
        flush_word();
        if (line_runs > 0)
            pending_row_gap = 1;
    }

    int block_id = 0;
    int boff = 0;
    int bw = W_REF;
    if (is_block) {
        block_metrics(&st, &boff, &bw);
        if (!suppress_break) {
            flush_word();
            finish_line();
            if (st.margin_top > pending_gap)
                pending_gap = st.margin_top;
            int has_box = st.has_bg || st.has_border || st.pad_l ||
                          st.pad_r || st.pad_t || st.pad_b || st.w || st.h ||
                          st.bg_img;
            if (has_box) {
                ensure_gap();
                block_id = block_new(&st, boff, bw);
                if (st.pad_t)
                    cur_y += st.pad_t;
            }
        }
    }

    if (is_void_tag(name)) {
        if (css_var_count > var_mark) css_var_count = var_mark;
        return;
    }

    push_tag(name, &st, is_block, cls, id);
    if (is_block) {
        /* Children lay out inside this box, and inside its padding. */
        int coff = boff, cw = bw;
        if (block_id) {
            HtmlBlock *bb = &html_page.blocks[block_id - 1];
            coff += bb->pad_l;
            cw -= bb->pad_l + bb->pad_r;
            if (cw < 32)
                cw = 32;
        }
        stack[sp - 1].st.shift = (u16)(stack[sp - 1].st.shift + coff);
        W_REF = cw;
        if (block_id)
            stack[sp - 1].block_id = (u16)block_id;
        if (block_id)
            cur_block = block_id;
        if (str_eq(name, "ul"))
            stack[sp - 1].list_kind = 1;
        if (str_eq(name, "ol"))
            stack[sp - 1].list_kind = 2;
    }
}

static void handle_close(const char *name)
{
    if (str_eq(name, "head")) {
        g_in_head = 0;
        return;
    }
    if (str_eq(name, "style") || str_eq(name, "script"))
        return;
    flush_word();
    for (int i = sp - 1; i >= 1; i--) {
        if (str_eq(stack[i].name, name)) {
            while (sp > i)
                pop_tag();
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  Main parse loop                                                           */
/* ------------------------------------------------------------------------- */
static void html_reset(void)
{
    memset(&html_page, 0, sizeof(html_page));
    sp = 0;
    cur_y = 0;
    pending_gap = 0;
    cur_block = 0;
    word_len = 0;
    pending_space = 0;
    line_runs = 0;
    line_w = 0;
    line_h = 0;
    line_ascent = 0;
    line_first = 0;
    line_y = 0;
    line_avail = 0;
    line_x0 = 0;
    line_align = 0;
    line_block = 0;
    overflow = 0;
    g_in_head = 0;
    hidden_depth = 0;
    g_skip_to = -1;
    css_count = 0;
    css_src_len = 0;
    css_var_count = 0;
    g_new_attr_off = -1;
    g_new_attr_len = 0;
    g_new_child_idx = 1;
    g_new_var_mark = 0;

    /* Linked stylesheets come before the document's own <style> blocks, so
       the page's rules still win where both match.  The sheet is parsed
       where it already sits: it is larger than any copy worth keeping. */
    if (ext_css && ext_css_len > 0)
        css_parse(ext_css, ext_css_len);


    Style base;
    style_base(&base);
    push_tag("body", &base, 0, "", "");
}

int html_layout(const char *src, int len, int width)
{
    html_reset();
    html_script_reset();
    W_REF = width;
    VW_REF = width;
    VH_REF = 800;
    html_page.width = width;
    if (!src || len <= 0)
        return 0;

    g_src = src;
    g_len = len;

    int i = 0;
    while (i < len && !overflow) {
        if (g_skip_to > i) {
            i = g_skip_to;
            continue;
        }
        char c = src[i];
        if (c == '<') {
            if (i + 3 < len && src[i + 1] == '!' && src[i + 2] == '-' &&
                src[i + 3] == '-') {
                i += 4;
                while (i + 2 < len && !(src[i] == '-' && src[i + 1] == '-' &&
                                        src[i + 2] == '>'))
                    i++;
                i += 3;
                continue;
            }
            if (i + 1 < len && src[i + 1] == '!') {
                while (i < len && src[i] != '>') i++;
                i++;
                continue;
            }
            if (i + 1 < len && (src[i + 1] == '/' ||
                                (lower_c(src[i + 1]) >= 'a' &&
                                 lower_c(src[i + 1]) <= 'z'))) {
                int close = src[i + 1] == '/';
                int j = i + 1 + (close ? 1 : 0);
                char name[16];
                int nn = 0;
                while (j < len && nn < 15 &&
                       ((lower_c(src[j]) >= 'a' && lower_c(src[j]) <= 'z') ||
                        is_digit(src[j]) || src[j] == '-' || src[j] == ':')) {
                    name[nn++] = lower_c(src[j]);
                    j++;
                }
                name[nn] = 0;
                int gt = find_tag_end(src, j, len);
                if (gt < 0 || gt >= len)
                    gt = len - 1;

                /* <style> and <script> need the content start; leave it
                   set for them, and consume it as "resume here" either way. */
                g_skip_to = gt + 1;
                if (close) {
                    handle_close(name);
                    g_skip_to = gt + 1;
                } else {
                    handle_open(name, src + j, gt - j);
                    if (g_skip_to < 0)
                        g_skip_to = gt + 1;
                }
                i = g_skip_to;
                g_skip_to = -1;
                continue;
            }
            i++;
            continue;
        }

        i++;
        if (g_in_head || hidden_depth)
            continue;

        /* Raw UTF-8: fold the Latin range onto the 96 glyph font rather than
           painting two garbage characters per accented letter. */
        if ((unsigned char)c >= 0x80) {
            int cp = -1;
            unsigned int c0 = (unsigned char)c;
            if ((c0 & 0xE0) == 0xC0 && i < len)
                cp = (int)(((c0 & 0x1F) << 6) | ((unsigned char)src[i] & 0x3F)), i++;
            else if ((c0 & 0xF0) == 0xE0 && i + 1 < len) {
                cp = (int)(((c0 & 0x0F) << 12) |
                           (((unsigned char)src[i] & 0x3F) << 6) |
                           ((unsigned char)src[i + 1] & 0x3F));
                i += 2;
            } else if ((c0 & 0xF8) == 0xF0 && i + 2 < len) {
                cp = 0x10000;
                i += 3;
            }
            if (cp < 0)
                continue;
            c = cp >= 0x10000 ? '?' : latin_fold(cp);
        }

        Style *st = cur_style();
        if (st->pre) {
            if (c == '\r')
                continue;
            if (c == '\n') {
                flush_word();
                if (line_runs) finish_line();
                else {
                    ensure_gap();
                    cur_y += html_font_height(eff_font(st));
                }
                pending_space = 0;
                continue;
            }
            if (c == '\t') {
                for (int k = 0; k < 4; k++) word_push(' ');
                continue;
            }
            if (c == ' ') {
                flush_word();
                word_push(' ');
                pending_space = 1;
                continue;
            }
            if (c == '&') {
                char eb[8];
                int el = 0;
                int used = entity_decode(src + i - 1, len - i + 1, eb, &el);
                if (used > 0) {
                    for (int k = 0; k < el; k++)
                        word_push(eb[k]);
                    i += used - 1;
                    continue;
                }
            }
            word_push(c);
            continue;
        }

        if (c == '&') {
            char eb[8];
            int el = 0;
            int used = entity_decode(src + i - 1, len - i + 1, eb, &el);
            if (used > 0) {
                if (el == 1 && eb[0] == ' ') {
                    flush_word();
                    pending_space = 1;
                } else {
                    for (int k = 0; k < el; k++)
                        word_push(eb[k]);
                }
                i += used - 1;
                continue;
            }
        }

        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f') {
            flush_word();
            pending_space = 1;
            continue;
        }

        word_push(c);
    }

    flush_word();
    finish_line();
    ensure_gap();
    html_page.height = cur_y;
    return html_page.line_count;
}

/* ------------------------------------------------------------------------- */
/*  Hit testing                                                               */
/* ------------------------------------------------------------------------- */
int html_field_at(int px, int py)
{
    for (int i = html_page.field_count - 1; i >= 0; i--) {
        HtmlField *f = &html_page.fields[i];
        if (px >= (int)f->x && px < (int)f->x + (int)f->w &&
            py >= f->y && py < f->y + (int)f->h)
            return i;
    }
    return -1;
}

const char *html_link_url(int index)
{
    if (index < 0 || index >= html_page.link_count)
        return "";
    return html_page.links[index];
}

int html_hit_link(int px, int py)
{
    if (py < 0)
        return -1;
    for (int i = 0; i < html_page.line_count; i++) {
        HtmlLine *l = &html_page.lines[i];
        if (l->rule || l->count == 0)
            continue;
        if (py < l->y || py >= l->y + l->h)
            continue;
        int x = l->x;
        for (int k = 0; k < l->count; k++) {
            HtmlRun *r = &html_page.runs[l->first + k];
            int w = text_w(r->font, html_page.text + r->off);
            if ((r->bits & 2) && r->link && px >= x && px < x + w)
                return (int)r->link - 1;
            x += w;
        }
        return -1;
    }
    return -1;
}
