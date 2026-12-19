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
static int g_letter_spacing = 0;

HtmlPage html_page;

#define CSS_SRC_MAX     (320 * 1024)
#define CSS_RULE_MAX     3072
#define CSS_SEL_MAX      208
#define CSS_DECL_MAX     1152
#define CSS_VAR_MAX      256
#define CSS_VAR_NAME     28
#define CSS_VAR_VAL      120
/* A declaration value can be long: the multi-layer gradient backgrounds
   that gate and landing pages use run to several hundred characters. */
#define CSS_VAL_MAX      640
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
    int w = gfx_text_width(font_tab[font], s, 0);
    if (g_letter_spacing && s && s[0]) {
        int n = 0;
        while (s[n]) n++;
        if (n > 1)
            w += (n - 1) * g_letter_spacing;
    }
    return w;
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
    u8  grad_n;      /* number of CSS gradient layers */
    u8  grad[HTML_GRAD_LAYERS]; /* indices into html_page.grads */
    u8  center;      /* margin-left/right: auto */
    u8  hide_text;   /* text-indent: -9999px, or font-size: 0 */
    u8  blockify;    /* display:block on a tag that is inline by default */
    u8  abs;         /* position:absolute/fixed: out of the flow */
    u8  border_box;  /* box-sizing: border-box */
    u8  transform;   /* 0 none, 1 uppercase, 2 lowercase, 3 capitalize */
    u16 shift;       /* horizontal offset added by the enclosing boxes */
    u8  display;     /* 0 default, 1 none, 2 block, 3 inline, 4 inline-block,
                        5 flex, 6 inline-flex, 7 grid, 8 table-cell */
    u8  flex_dir;    /* 0 row, 1 column, 2 row-reverse, 3 column-reverse */
    u8  justify;     /* 0 start, 1 center, 2 end, 3 between, 4 around, 5 evenly */
    u8  align_items; /* 0 stretch, 1 start, 2 center, 3 end */
    u8  wrap;        /* flex-wrap: wrap */
    u16 grow_f;      /* flex-grow, fixed 1/256 */
    u16 shrink_f;    /* flex-shrink, fixed 1/256 (default 1) */
    u16 basis;       /* flex-basis in px, valid when basis_set */
    u8  basis_set;
    u16 gap_row, gap_col;
    u8  pos;         /* 0 static, 1 relative, 2 absolute, 3 fixed, 4 sticky */
    u8  align_self;  /* 0 auto, 1 start, 2 center, 3 end, 4 stretch */
    u8  opacity;     /* 0..255, inherited */
    u8  off_mask;    /* 1 top, 2 right, 4 bottom, 8 left */
    u8  object_fit;  /* 0 fill, 1 contain, 2 cover */
    u8  object_pos_x, object_pos_y; /* percent */
    u16 aspect_ratio; /* width/height * 1000, 0 = none */
    u8  has_shadow;
    i16 shadow_x, shadow_y;
    u8  shadow_blur, shadow_spread;
    u32 shadow_color;
    i16 letter_spacing;
    u8  list_none;
    u8  text_overflow; /* 0 clip, 1 ellipsis */
    i16 off_top, off_right, off_bottom, off_left;
    u8  bg_fit;      /* 0 stretch, 1 contain, 2 cover, 3 full width, 1 px high */
    u8  bg_repeat;
    u8  overflow;    /* 0 visible, 1 hidden, 2 auto, 3 scroll */
    i16 z_index;   /* 0 repeat, 1 no-repeat, 2 repeat-x, 3 repeat-y */
    u8  bg_pos_x, bg_pos_y; /* percent */
    i16 order;
    u8  grid_cols;   /* number of explicit/auto grid columns, 0 = none */
    u16 grid_minw;   /* minmax width for auto-fill grids */
    u8  grid_n;      /* explicit track count (0..12) */
    u8  grid_span;   /* grid-column: 1 / -1 spans every column */
    u16 grid_track[12]; /* 0 auto, <0x8000 weight 1/256 fr, else px|0x8000 */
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
    s->shrink_f = 256;
    s->opacity = 255;
    s->object_pos_x = 50;
    s->object_pos_y = 50;
    s->aspect_ratio = 0;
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
    s->grad_n = 0;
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
    s->display = 0;
    s->row = 0;
    s->iblock = 0;
    s->blockify = 0;
    s->flex_dir = 0;
    s->justify = 0;
    s->align_items = 0;
    s->wrap = 0;
    s->grow_f = 0;
    s->shrink_f = 256;
    s->basis = 0;
    s->basis_set = 0;
    s->gap_row = 0;
    s->gap_col = 0;
    s->pos = 0;
    s->align_self = 0;
    s->off_mask = 0;
    s->off_top = 0;
    s->off_right = 0;
    s->off_bottom = 0;
    s->off_left = 0;
    s->bg_fit = 0;
    s->has_shadow = 0;
    s->shadow_x = 0;
    s->shadow_y = 0;
    s->shadow_blur = 0;
    s->shadow_spread = 0;
    s->shadow_color = 0;
    s->object_pos_x = 50;
    s->object_pos_y = 50;
    s->aspect_ratio = 0;
    s->order = 0;
    s->grid_cols = 0;
    s->grid_minw = 0;
    s->grid_n = 0;
    s->grid_span = 0;
    for (int gi = 0; gi < 12; gi++)
        s->grid_track[gi] = 0;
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

/* ---- CSS gradients ------------------------------------------------------ */
/* linear-gradient() and radial-gradient() are parsed into a small pool that
   blocks reference by index.  Only what a page background needs is covered:
   angles and "to <side/corner>", circle/ellipse sizes and an "at x y"
   centre, and colour stops with percentage positions.  The browser paints
   the layers in reverse order (the last listed sits at the bottom). */

typedef struct {
    u16 pos;
    u8  has;
    u32 color;
} GradStopTmp;

static int grad_pool_add(const HtmlGrad *g)
{
    for (int i = 0; i < html_page.grad_count; i++)
        if (memcmp(&html_page.grads[i], g, sizeof(HtmlGrad)) == 0)
            return i;
    if (html_page.grad_count >= HTML_GRAD_MAX)
        return -1;
    int ix = html_page.grad_count++;
    html_page.grads[ix] = *g;
    return ix;
}

static void grad_add_layer(Style *st, const HtmlGrad *g)
{
    if (st->grad_n >= HTML_GRAD_LAYERS || g->stop_n == 0)
        return;
    int ix = grad_pool_add(g);
    if (ix < 0)
        return;
    st->grad[st->grad_n++] = (u8)ix;
}

static int grad_split(const char *s, int n, int *st, int *ln, int max)
{
    int c = 0, seg = 0, depth = 0;
    for (int i = 0; i <= n; i++) {
        char ch = i < n ? s[i] : ',';
        if (i < n && ch == '(')
            depth++;
        else if (i < n && ch == ')' && depth > 0)
            depth--;
        if (i == n || (ch == ',' && depth == 0)) {
            int a = seg, b = i;
            while (a < b && is_space(s[a])) a++;
            while (b > a && is_space(s[b - 1])) b--;
            if (b > a && c < max) {
                st[c] = a;
                ln[c] = b - a;
                c++;
            }
            seg = i + 1;
        }
    }
    return c;
}

static int grad_parse_stop(const char *s, int n, GradStopTmp *out)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    while (n > 0 && is_space(s[n - 1])) n--;
    if (n <= 0)
        return 0;
    int c = 0;
    if (n >= 4 && (ci_eqn(s, 4, "rgba") || ci_eqn(s, 4, "hsla") ||
                   ci_eqn(s, 3, "rgb") || ci_eqn(s, 3, "hsl"))) {
        int depth = 0;
        while (c < n) {
            if (s[c] == '(') depth++;
            else if (s[c] == ')') {
                depth--;
                c++;
                if (depth <= 0) break;
                continue;
            }
            c++;
        }
    } else if (s[0] == '#') {
        while (c < n && !is_space(s[c])) c++;
    } else {
        while (c < n && !is_space(s[c])) c++;
    }
    u32 col;
    if (c <= 0 || !color_parse(s, c, &col))
        return 0;
    out->color = col;
    out->has = 0;
    out->pos = 0;

    /* What follows are one or two positions (percent, or px which we
       treat as a percentage of nothing sensible and skip). */
    int i = c;
    int count = 0;
    while (i < n && count < 1) {
        while (i < n && is_space(s[i])) i++;
        if (i >= n)
            break;
        int j = i;
        while (j < n && !is_space(s[j])) j++;
        int pct = 0, is_pct = 0, val = 0, any = 0;
        for (int k = i; k < j; k++) {
            if (is_digit(s[k])) { val = val * 10 + (s[k] - '0'); any = 1; }
            else if (s[k] == '.') { /* keep the integer part */ }
            else if (s[k] == '%') is_pct = 1;
        }
        if (any && is_pct) {
            if (val < 0) val = 0;
            if (val > 100) val = 100;
            out->pos = (u16)((val * 4096 + 50) / 100);
            out->has = 1;
            pct = 1;
        } else if (any && j - i == 1 && s[i] == '0') {
            out->pos = 0;
            out->has = 1;
            pct = 1;
        }
        if (pct)
            count++;
        i = j;
    }
    return 1;
}

static void grad_finalize_stops(HtmlGrad *g, GradStopTmp *t, int n)
{
    if (n <= 0)
        return;
    if (n > HTML_GRAD_STOPS)
        n = HTML_GRAD_STOPS;
    if (!t[0].has) { t[0].pos = 0; t[0].has = 1; }
    if (!t[n - 1].has) { t[n - 1].pos = 4096; t[n - 1].has = 1; }
    int prev = 0;
    for (int i = 1; i < n; i++) {
        if (t[i].has)
            prev = i;
        else {
            int j = i + 1;
            while (j < n && !t[j].has) j++;
            if (j >= n) j = prev;
            int span = j - prev;
            int p = span > 0 ? t[prev].pos +
                    (int)(t[j].pos - t[prev].pos) * (i - prev) / span
                    : t[prev].pos;
            t[i].pos = (u16)p;
            t[i].has = 1;
            prev = i;
        }
    }
    u16 last = 0;
    for (int i = 0; i < n; i++) {
        if (t[i].pos < last) t[i].pos = last;
        if (t[i].pos > 4096) t[i].pos = 4096;
        last = t[i].pos;
        g->stops[i].pos = t[i].pos;
        g->stops[i].color = t[i].color;
    }
    g->stop_n = (u8)n;
}

static int grad_starts_color(const char *s, int n)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    if (n <= 0)
        return 0;
    if (s[0] == '#')
        return 1;
    if (n >= 3 && (ci_eqn(s, 3, "rgb") || ci_eqn(s, 3, "hsl")))
        return 1;
    /* A named colour is one word that parses as a colour. */
    int c = 0;
    while (c < n && !is_space(s[c]) && s[c] != ',') c++;
    u32 col;
    return color_parse(s, c, &col);
}

static int grad_parse_angle(const char *s, int n, u16 *out)
{
    while (n > 0 && is_space(s[0])) { s++; n--; }
    while (n > 0 && is_space(s[n - 1])) n--;
    if (n <= 0)
        return 0;
    if (n >= 3 && ci_eqn(s, 2, "to") && is_space(s[2])) {
        int right = 0, left = 0, top = 0, bottom = 0;
        for (int i = 3; i < n; i++) {
            if (i + 5 <= n && ci_eqn(s + i, 5, "right")) { right = 1; i += 4; }
            else if (i + 4 <= n && ci_eqn(s + i, 4, "left")) { left = 1; i += 3; }
            else if (i + 3 <= n && ci_eqn(s + i, 3, "top")) { top = 1; i += 2; }
            else if (i + 6 <= n && ci_eqn(s + i, 6, "bottom")) { bottom = 1; i += 5; }
        }
        if (right && top) *out = 45;
        else if (right && bottom) *out = 135;
        else if (left && bottom) *out = 225;
        else if (left && top) *out = 315;
        else if (right) *out = 90;
        else if (left) *out = 270;
        else if (top) *out = 0;
        else if (bottom) *out = 180;
        else return 0;
        return 1;
    }
    int i = 0, val = 0, any = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) i++;
    while (i < n && is_digit(s[i])) { val = val * 10 + (s[i] - '0'); any = 1; i++; }
    if (!any)
        return 0;
    int deg = val;
    if (i + 3 <= n && ci_eqn(s + i, 3, "deg")) deg = val;
    else if (i + 4 <= n && ci_eqn(s + i, 4, "turn")) deg = val * 360;
    else if (i + 3 <= n && ci_eqn(s + i, 3, "rad")) deg = val * 57;
    else if (i + 4 <= n && ci_eqn(s + i, 4, "grad")) deg = val * 9 / 10;
    else return 0;
    deg %= 360;
    if (deg < 0) deg += 360;
    *out = (u16)deg;
    return 1;
}

static void grad_parse_radial_pre(const char *s, int n, HtmlGrad *g)
{
    g->kind = 2;
    g->cx = 50;
    g->cy = 50;
    g->rx = g->ry = 0;
    /* Find "at" as a standalone word. */
    int at = -1;
    for (int i = 0; i < n; i++) {
        if (ci_eqn(s + i, 2, "at") && (i == 0 || is_space(s[i - 1])) &&
            (i + 2 >= n || is_space(s[i + 2]))) {
            at = i;
            break;
        }
    }
    int head_end = at >= 0 ? at : n;
    int lens[2] = {0, 0};
    int nlens = 0;
    for (int i = 0; i < head_end; ) {
        while (i < head_end && is_space(s[i])) i++;
        int j = i;
        while (j < head_end && !is_space(s[j])) j++;
        int tl = j - i;
        if (tl > 0) {
            if (ci_eqn(s + i, tl, "circle")) { g->kind = 1; }
            else if (ci_eqn(s + i, tl, "ellipse")) { g->kind = 2; }
            else {
                /* A length token: collect its numeric value. */
                int val = 0, any = 0, k = i;
                while (k < j && is_digit(s[k])) { val = val * 10 + (s[k++] - '0'); any = 1; }
                int is_len = any && k + 2 <= j &&
                             (lower_c(s[k]) == 'p' && lower_c(s[k + 1]) == 'x');
                if (is_len && nlens < 2)
                    lens[nlens++] = val;
            }
        }
        i = j;
    }
    if (nlens == 1) {
        g->kind = 1;
        g->rx = g->ry = (u16)(lens[0] > 4096 ? 4096 : lens[0]);
    } else if (nlens >= 2) {
        g->kind = 2;
        g->rx = (u16)(lens[0] > 4096 ? 4096 : lens[0]);
        g->ry = (u16)(lens[1] > 4096 ? 4096 : lens[1]);
    }
    if (at >= 0) {
        int vals[2] = {50, 50};
        int got = 0;
        for (int i = at + 2; i < n && got < 2; ) {
            while (i < n && is_space(s[i])) i++;
            int j = i;
            while (j < n && !is_space(s[j])) j++;
            if (j <= i)
                break;
            int val = 0, any = 0, pct = 0;
            for (int k = i; k < j; k++) {
                if (is_digit(s[k])) { val = val * 10 + (s[k] - '0'); any = 1; }
                else if (s[k] == '%') pct = 1;
            }
            if (any && pct)
                vals[got++] = val > 100 ? 100 : val;
            i = j;
        }
        if (got >= 1) {
            g->cx = (u16)vals[0];
            g->cy = (u16)(got >= 2 ? vals[1] : 50);
        }
    }
}

static int grad_parse_func(const char *a, int an, int radial, HtmlGrad *g)
{
    memset(g, 0, sizeof(*g));
    int st[16], ln[16];
    int n = grad_split(a, an, st, ln, 16);
    GradStopTmp tmp[HTML_GRAD_STOPS];
    int tn = 0;
    int first = 0;
    if (n <= 0)
        return 0;
    if (radial) {
        if (!grad_starts_color(a + st[0], ln[0])) {
            grad_parse_radial_pre(a + st[0], ln[0], g);
            first = 1;
        } else {
            grad_parse_radial_pre("", 0, g);
        }
    } else {
        g->kind = 0;
        g->angle = 180;
        if (!grad_starts_color(a + st[0], ln[0]) &&
            grad_parse_angle(a + st[0], ln[0], &g->angle))
            first = 1;
    }
    for (int i = first; i < n && tn < HTML_GRAD_STOPS; i++) {
        GradStopTmp t;
        if (grad_parse_stop(a + st[i], ln[i], &t))
            tmp[tn++] = t;
    }
    if (tn <= 0)
        return 0;
    grad_finalize_stops(g, tmp, tn);
    return 1;
}

static void grad_scan(Style *st, const char *v, int n)
{
    int i = 0;
    while (i < n) {
        if (!(i == 0 || is_space(v[i - 1]) || v[i - 1] == ',')) {
            i++;
            continue;
        }
        int radial = 0, ok = 0;
        int kw = 0;
        if (i + 16 <= n && ci_eqn(v + i, 16, "linear-gradient(")) {
            kw = 16;
        } else if (i + 16 <= n && ci_eqn(v + i, 16, "radial-gradient(")) {
            kw = 16;
            radial = 1;
        } else if (i + 25 <= n && ci_eqn(v + i, 25, "repeating-linear-gradient(")) {
            kw = 25;
        } else if (i + 25 <= n && ci_eqn(v + i, 25, "repeating-radial-gradient(")) {
            kw = 25;
            radial = 1;
        }
        if (!kw) {
            i++;
            continue;
        }
        int open = i + kw - 1;
        int j = open + 1, depth = 1;
        while (j < n && depth > 0) {
            if (v[j] == '(') depth++;
            else if (v[j] == ')') depth--;
            if (depth == 0)
                break;
            j++;
        }
        (void)ok;
        if (depth == 0) {
            HtmlGrad g;
            if (grad_parse_func(v + open + 1, j - open - 1, radial, &g))
                grad_add_layer(st, &g);
            i = j + 1;
        } else {
            i++;
        }
    }
}

static int clamp_u16(int v)
{
    if (v < 0) return 0;
    if (v > 65000) return 65000;
    return v;
}

static int grid_parse_num(const char *v, int vn, int *whole_out,
                          int *frac_out, int *fd_out)
{
    int i = 0, whole = 0, frac = 0, fd = 1;
    while (i < vn && is_space(v[i])) i++;
    while (i < vn && is_digit(v[i])) whole = whole * 10 + (v[i++] - '0');
    if (i < vn && v[i] == '.') {
        i++;
        while (i < vn && is_digit(v[i]) && fd < 1000) {
            frac = frac * 10 + (v[i++] - '0');
            fd *= 10;
        }
    }
    *whole_out = whole; *frac_out = frac; *fd_out = fd;
    return i;
}

static u16 grid_track_value(const char *v, int vn)
{
    /* minmax(0, 1fr): prefer the max side when it is a fraction. */
    int has_fr = 0, has_px = 0;
    for (int i = 0; i + 1 < vn; i++) {
        if (lower_c(v[i]) == 'f' && lower_c(v[i + 1]) == 'r') has_fr = 1;
        if (lower_c(v[i]) == 'p' && lower_c(v[i + 1]) == 'x') has_px = 1;
    }
    int start = 0;
    if (vn > 4 && lower_c(v[0]) == 'm') {
        for (int i = 0; i + 3 < vn; i++) {
            if (lower_c(v[i]) == 'm' && lower_c(v[i + 1]) == 'i' &&
                lower_c(v[i + 2]) == 'n') {
                int j = i + 3;
                while (j < vn && v[j] != '(') j++;
                j++;
                int depth = 0;
                const char *last = v;
                int lastlen = 0;
                while (j < vn) {
                    if (v[j] == '(') depth++;
                    else if (v[j] == ')') {
                        if (depth == 0) break;
                        depth--;
                    } else if (v[j] == ',' && depth == 0) {
                        last = v + j + 1;
                        lastlen = vn - (j + 1);
                    }
                    j++;
                }
                if (lastlen > 0) {
                    start = (int)(last - v);
                    vn = lastlen;
                }
                break;
            }
        }
    }
    int whole = 0, frac = 0, fd = 1;
    grid_parse_num(v + start, vn, &whole, &frac, &fd);
    (void)has_fr; (void)has_px;
    if (has_fr) {
        int w = whole * 256 + (fd > 1 ? frac * 256 / fd : 0);
        if (w < 1) w = 1;
        if (w > 0x7fff) w = 0x7fff;
        return (u16)w;
    }
    if (has_px) {
        if (whole > 0x7fff) whole = 0x7fff;
        return (u16)(0x8000u | (u16)whole);
    }
    return 0;
}

static void grid_add_token(Style *st, const char *v, int vn, int times)
{
    if (times < 1) times = 1;
    u16 tv = grid_track_value(v, vn);
    for (int r = 0; r < times; r++) {
        if (st->grid_n >= 12) break;
        st->grid_track[st->grid_n++] = tv;
    }
}

static void grid_parse_tracks(Style *st, const char *v, int vn)
{
    st->grid_cols = 0;
    st->grid_minw = 0;
    st->grid_n = 0;
    int q = 0, depth = 0;
    while (q < vn) {
        while (q < vn && is_space(v[q])) q++;
        if (q >= vn) break;
        int ts = q;
        depth = 0;
        while (q < vn) {
            if (v[q] == '(') depth++;
            else if (v[q] == ')' && depth > 0) depth--;
            else if (depth == 0 && is_space(v[q])) break;
            q++;
        }
        int tl = q - ts;
        if (tl <= 0) continue;
        const char *t = v + ts;
        if (tl >= 7 && lower_c(t[0]) == 'r' && lower_c(t[1]) == 'e' &&
            lower_c(t[2]) == 'p' && lower_c(t[3]) == 'e' &&
            lower_c(t[4]) == 'a' && lower_c(t[5]) == 't') {
            int j = 6;
            while (j < tl && t[j] != '(') j++;
            j++;
            int n = 0;
            while (j < tl && is_space(t[j])) j++;
            while (j < tl && is_digit(t[j])) n = n * 10 + (t[j++] - '0');
            while (j < tl && t[j] != ',') j++;
            if (j < tl) j++;
            int inner_s = j;
            depth = 0;
            while (j < tl) {
                if (t[j] == '(') depth++;
                else if (t[j] == ')') {
                    if (depth == 0) break;
                    depth--;
                }
                j++;
            }
            int inner_l = j - inner_s;
            if (n > 0 && inner_l > 0)
                grid_add_token(st, t + inner_s, inner_l, n);
        } else {
            grid_add_token(st, t, tl, 1);
        }
    }
    st->grid_cols = st->grid_n;
}

static u32 opacity_color(u32 c, u8 op)
{
    u8 a = (u8)(((c >> 24) * (u16)op + 127) / 255);
    return (a << 24) | (c & 0x00FFFFFFu);
}

static int opacity_parse(const char *v, int vn)
{
    int i = 0;
    while (i < vn && is_space(v[i])) i++;
    int pct = 0;
    for (int q = i; q < vn; q++)
        if (v[q] == '%') pct = 1;
    if (pct) {
        int n = 0;
        for (int q = i; q < vn; q++) {
            if (v[q] >= '0' && v[q] <= '9')
                n = n * 10 + (v[q] - '0');
            else if (v[q] == '%')
                break;
        }
        int r = n * 255 / 100;
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        return r;
    }
    int whole = 0, frac = 0, scale = 1, dot = 0;
    for (int q = i; q < vn; q++) {
        if (v[q] == '.') { dot = 1; continue; }
        if (v[q] < '0' || v[q] > '9') break;
        if (!dot) whole = whole * 10 + (v[q] - '0');
        else { frac = frac * 10 + (v[q] - '0'); scale *= 10; }
    }
    int r = whole * 255;
    if (scale > 1) r += frac * 255 / scale;
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    return r;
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

    /* Strip a leading vendor prefix (-webkit-, -moz-, -o-, -ms-). */
    while (pn > 0 && p[0] == '-') {
        int q = 1;
        while (q < pn && p[q] != '-') q++;
        if (q >= pn || q <= 1)
            break;
        p += q + 1;
        pn -= q + 1;
    }
    while (pn > 0 && is_space(p[0])) { p++; pn--; }
    while (pn > 0 && is_space(p[pn - 1])) pn--;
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
        if (ci_eqn(p, pn, "background"))
            st->grad_n = 0;
        if (color_parse(v, vn, &c)) {
            st->bg = c;
            st->has_bg = 1;
            st->inline_bg = 1;
        }
        if (ci_eqn(p, pn, "background"))
            grad_scan(st, v, vn);
        bg_image_from(st, v, vn);
    } else if (ci_eqn(p, pn, "background-image")) {
        st->grad_n = 0;
        grad_scan(st, v, vn);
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
    } else if (ci_eqn(p, pn, "text-decoration") ||
               ci_eqn(p, pn, "text-decoration-line")) {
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
    } else if (ci_eqn(p, pn, "flex-direction")) {
        if (ci_has(v, vn, "column-reverse")) st->flex_dir = 3;
        else if (ci_has(v, vn, "column")) st->flex_dir = 1;
        else if (ci_has(v, vn, "row-reverse")) st->flex_dir = 2;
        else if (ci_has(v, vn, "row")) st->flex_dir = 0;
    } else if (ci_eqn(p, pn, "flex-wrap")) {
        if (ci_has(v, vn, "nowrap")) st->wrap = 0;
        else if (ci_has(v, vn, "wrap")) st->wrap = 1;
    } else if (ci_eqn(p, pn, "justify-content") ||
               ci_eqn(p, pn, "place-content")) {
        if (ci_has(v, vn, "space-between")) st->justify = 3;
        else if (ci_has(v, vn, "space-around")) st->justify = 4;
        else if (ci_has(v, vn, "space-evenly")) st->justify = 5;
        else if (ci_has(v, vn, "center")) st->justify = 1;
        else if (ci_has(v, vn, "flex-end") || ci_has(v, vn, "end"))
            st->justify = 2;
        else if (ci_has(v, vn, "flex-start") || ci_has(v, vn, "start"))
            st->justify = 0;
    } else if (ci_eqn(p, pn, "align-items") ||
               ci_eqn(p, pn, "place-items")) {
        if (ci_has(v, vn, "flex-start") || ci_has(v, vn, "start"))
            st->align_items = 1;
        else if (ci_has(v, vn, "center")) st->align_items = 2;
        else if (ci_has(v, vn, "flex-end") || ci_has(v, vn, "end"))
            st->align_items = 3;
        else if (ci_has(v, vn, "stretch")) st->align_items = 0;
    } else if (ci_eqn(p, pn, "gap")) {
        int m[2];
        int c = parse_lens_ctx(v, vn, fpx, W_REF, m, 2);
        if (c > 0) {
            st->gap_row = (u16)clamp_u16(m[0]);
            st->gap_col = (u16)clamp_u16(c >= 2 ? m[1] : m[0]);
        }
    } else if (ci_eqn(p, pn, "row-gap") ||
               ci_eqn(p, pn, "grid-row-gap")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px))
            st->gap_row = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "column-gap") ||
               ci_eqn(p, pn, "grid-column-gap")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->gap_col = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "flex-grow") ||
               ci_eqn(p, pn, "flex-shrink") ||
               ci_eqn(p, pn, "flex-basis") ||
               ci_eqn(p, pn, "flex")) {
        if (ci_eqn(p, pn, "flex-grow")) {
            int whole = 0, frac = 0, fd = 1, q = 0;
            while (q < vn && is_digit(v[q])) whole = whole * 10 + (v[q++] - '0');
            if (q < vn && v[q] == '.') { q++; while (q < vn && is_digit(v[q]) && fd < 1000) { frac = frac * 10 + (v[q++] - '0'); fd *= 10; } }
            st->grow_f = (u16)(whole * 256 + frac * 256 / fd);
        } else if (ci_eqn(p, pn, "flex-shrink")) {
            int whole = 0, frac = 0, fd = 1, q = 0;
            while (q < vn && is_digit(v[q])) whole = whole * 10 + (v[q++] - '0');
            if (q < vn && v[q] == '.') { q++; while (q < vn && is_digit(v[q]) && fd < 1000) { frac = frac * 10 + (v[q++] - '0'); fd *= 10; } }
            st->shrink_f = (u16)(whole * 256 + frac * 256 / fd);
        } else if (ci_eqn(p, pn, "flex-basis")) {
            if (ci_has(v, vn, "auto")) { st->basis_set = 0; st->basis = 0; }
            else if (ci_has(v, vn, "content")) { st->basis_set = 0; st->basis = 0; }
            else {
                int px;
                if (parse_len_ctx(v, vn, fpx, W_REF, &px)) {
                    st->basis = (u16)clamp_u16(px);
                    st->basis_set = 1;
                }
            }
        } else {
            /* flex shorthand: none | auto | <grow> [<shrink>] [<basis>] */
            if (ci_eqn(v, vn, "none")) {
                st->grow_f = 0; st->shrink_f = 0;
                st->basis_set = 0; st->basis = 0;
            } else if (ci_eqn(v, vn, "auto")) {
                st->grow_f = 256; st->shrink_f = 256;
                st->basis_set = 0; st->basis = 0;
            } else {
                int q = 0, tok = 0;
                st->grow_f = 0; st->shrink_f = 256;
                st->basis_set = 0; st->basis = 0;
                while (q < vn) {
                    while (q < vn && is_space(v[q])) q++;
                    int ts = q;
                    while (q < vn && !is_space(v[q])) q++;
                    int tl = q - ts;
                    if (tl <= 0) break;
                    const char *t = v + ts;
                    int numeric = 1;
                    for (int k = 0; k < tl; k++)
                        if (!(is_digit(t[k]) || t[k] == '.')) numeric = 0;
                    if (numeric && tok < 2) {
                        int whole = 0, frac = 0, fd = 1, k = 0;
                        while (k < tl && is_digit(t[k])) whole = whole * 10 + (t[k++] - '0');
                        if (k < tl && t[k] == '.') { k++; while (k < tl && is_digit(t[k]) && fd < 1000) { frac = frac * 10 + (t[k++] - '0'); fd *= 10; } }
                        u16 val = (u16)(whole * 256 + frac * 256 / fd);
                        if (tok == 0) st->grow_f = val; else st->shrink_f = val;
                        tok++;
                    } else if (ci_eqn(t, tl, "auto")) {
                        st->basis_set = 0; st->basis = 0;
                    } else {
                        int px;
                        if (parse_len_ctx(t, tl, fpx, W_REF, &px)) {
                            st->basis = (u16)clamp_u16(px);
                            st->basis_set = 1;
                        }
                        tok = 3;
                    }
                }
            }
        }
    } else if (ci_eqn(p, pn, "align-self")) {
        if (ci_has(v, vn, "flex-start") || ci_has(v, vn, "start")) st->align_self = 1;
        else if (ci_has(v, vn, "center")) st->align_self = 2;
        else if (ci_has(v, vn, "flex-end") || ci_has(v, vn, "end")) st->align_self = 3;
        else if (ci_has(v, vn, "stretch")) st->align_self = 4;
        else if (ci_has(v, vn, "auto")) st->align_self = 0;
    } else if (ci_eqn(p, pn, "order")) {
        int q = 0, neg = 0, val = 0;
        while (q < vn && is_space(v[q])) q++;
        if (q < vn && v[q] == '-') { neg = 1; q++; }
        while (q < vn && is_digit(v[q])) { val = val * 10 + (v[q++] - '0'); if (val > 9999) val = 9999; }
        st->order = (i16)(neg ? -val : val);
    } else if (ci_eqn(p, pn, "flex-flow")) {
        if (ci_has(v, vn, "column")) st->flex_dir = ci_has(v, vn, "reverse") ? 3 : 1;
        else if (ci_has(v, vn, "row")) st->flex_dir = ci_has(v, vn, "reverse") ? 2 : 0;
        if (ci_has(v, vn, "wrap")) st->wrap = 1;
    } else if (ci_eqn(p, pn, "grid-template-columns")) {
        if (ci_eqn(v, vn, "none")) {
            st->grid_cols = 0;
            st->grid_minw = 0;
            st->grid_n = 0;
        } else if (ci_has(v, vn, "auto-fill") || ci_has(v, vn, "auto-fit")) {
            /* repeat(auto-fill, minmax(Npx, 1fr)): N determines how many
               columns fit in the container; resolved during layout. */
            st->grid_cols = 255;
            st->grid_n = 0;
            st->grid_minw = 0;
            for (int q = 0; q < vn; q++) {
                if (is_digit(v[q])) {
                    int n = 0;
                    while (q < vn && is_digit(v[q])) n = n * 10 + (v[q++] - '0');
                    if (n > 0) st->grid_minw = (u16)(n > 2000 ? 2000 : n);
                    break;
                }
            }
        } else {
            grid_parse_tracks(st, v, vn);
        }
    } else if (ci_eqn(p, pn, "grid-column") ||
               ci_eqn(p, pn, "grid-column-start")) {
        st->grid_span = 0;
        int has_slash = 0, has_minus = 0;
        for (int q = 0; q < vn; q++) {
            if (v[q] == '/') has_slash = 1;
            if (v[q] == '-') has_minus = 1;
        }
        if (has_slash && has_minus)
            st->grid_span = 1;
    } else if (ci_eqn(p, pn, "display")) {
        if (ci_has(v, vn, "none")) {
            st->hidden = 1;
            st->display = 1;
        } else if (ci_has(v, vn, "inline-flex")) {
            st->row = 1; st->hidden = 0; st->iblock = 1;
            st->display = 6;
        } else if (ci_has(v, vn, "flex")) {
            st->row = 1; st->hidden = 0; st->display = 5;
        } else if (ci_has(v, vn, "inline-grid")) {
            st->row = 1; st->hidden = 0; st->iblock = 1; st->wrap = 1;
            st->display = 6;
        } else if (ci_has(v, vn, "grid")) {
            st->row = 1; st->hidden = 0; st->wrap = 1;
            st->display = 7;
        } else if (ci_has(v, vn, "inline-block")) {
            st->iblock = 1; st->hidden = 0; st->display = 4;
        } else if (ci_has(v, vn, "table-cell")) {
            st->iblock = 1; st->hidden = 0; st->display = 8;
        } else if (ci_has(v, vn, "block")) {
            st->blockify = 1; st->hidden = 0; st->display = 2;
        } else if (ci_has(v, vn, "inline") || ci_has(v, vn, "contents")) {
            st->iblock = 1; st->hidden = 0; st->display = 3;
        }
    } else if (ci_eqn(p, pn, "position")) {
        if (ci_has(v, vn, "absolute")) { st->pos = 2; st->abs = 1; }
        else if (ci_has(v, vn, "fixed")) { st->pos = 3; st->abs = 1; }
        else if (ci_has(v, vn, "sticky")) { st->pos = 4; st->abs = 1; }
        else if (ci_has(v, vn, "relative")) { st->pos = 1; st->abs = 0; }
        else if (ci_has(v, vn, "static")) { st->pos = 0; st->abs = 0; }
    } else if (ci_eqn(p, pn, "white-space")) {
        if (ci_has(v, vn, "pre") || ci_has(v, vn, "pre-wrap") ||
            ci_has(v, vn, "pre-line"))
            st->pre = 1;
        else if (ci_has(v, vn, "nowrap"))
            st->nowrap = 1;
        else if (ci_has(v, vn, "normal"))
            st->nowrap = 0;
            st->pre = 0;
    } else if (ci_eqn(p, pn, "opacity")) {
        int op = opacity_parse(v, vn);
        st->opacity = (u8)(((u16)op * st->opacity + 127) / 255);
    } else if (ci_eqn(p, pn, "top")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px)) {
            st->off_top = (i16)px; st->off_mask |= 1;
        }
    } else if (ci_eqn(p, pn, "right")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px)) {
            st->off_right = (i16)px; st->off_mask |= 2;
        }
    } else if (ci_eqn(p, pn, "bottom")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px)) {
            st->off_bottom = (i16)px; st->off_mask |= 4;
        }
    } else if (ci_eqn(p, pn, "left")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px)) {
            st->off_left = (i16)px; st->off_mask |= 8;
        }
    } else if (ci_eqn(p, pn, "inset")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px)) {
            st->off_top = st->off_right = st->off_bottom = st->off_left = (i16)px;
            st->off_mask |= 15;
        }
    } else if (ci_eqn(p, pn, "filter")) {
        /* Only opacity() is translated to element opacity. */
        int i = 0;
        while (i < vn) {
            if (i + 8 <= vn && lower_c(v[i]) == 'o' &&
                lower_c(v[i + 1]) == 'p' && lower_c(v[i + 2]) == 'a' &&
                lower_c(v[i + 3]) == 'c' && lower_c(v[i + 4]) == 'i' &&
                lower_c(v[i + 5]) == 't' && lower_c(v[i + 6]) == 'y' &&
                v[i + 7] == '(') {
                int j = i + 8, depth = 1, s0 = j;
                while (j < vn && depth > 0) {
                    if (v[j] == '(') depth++;
                    else if (v[j] == ')') depth--;
                    if (depth > 0) j++;
                }
                int has_pct = 0;
                for (int q = s0; q < j; q++) if (v[q] == '%') has_pct = 1;
                i64 fixed = 0;
                if (parse_len_fixed(v + s0, j - s0, 100, 100, &fixed) && fixed >= 0) {
                    int factor;
                    if (has_pct)
                        factor = (int)(fixed * 255 / 256 / 100);
                    else
                        factor = (int)(fixed * 255 / 256);
                    if (factor < 0) factor = 0;
                    if (factor > 255) factor = 255;
                    st->opacity = (u8)((int)st->opacity * factor / 255);
                }
                i = j + 1;
                continue;
            }
            i++;
        }
    } else if (ci_eqn(p, pn, "aspect-ratio")) {
        if (ci_has(v, vn, "auto"))
            st->aspect_ratio = 0;
        else {
            i64 fixed = 0;
            if (parse_len_fixed(v, vn, fpx, 100, &fixed) && fixed > 0) {
                i64 ar = fixed * 1000 / 256;
                if (ar > 65535) ar = 65535;
                st->aspect_ratio = (u16)ar;
            }
        }
    } else if (ci_eqn(p, pn, "box-shadow")) {
        if (ci_has(v, vn, "none")) {
            st->has_shadow = 0;
        } else if (!ci_has(v, vn, "inset")) {
            /* Only the first shadow of a comma-separated list is used. */
            int segEnd = vn;
            int depth = 0;
            for (int q = 0; q < vn; q++) {
                if (v[q] == '(') depth++;
                else if (v[q] == ')' && depth > 0) depth--;
                else if (v[q] == ',' && depth == 0) { segEnd = q; break; }
            }
            /* Find the colour, if any, at the tail of the shadow. */
            int colorStart = -1;
            for (int q = 0; q < segEnd; q++) {
                if (v[q] == '#') { colorStart = q; break; }
                if (q + 3 < segEnd && lower_c(v[q]) == 'r' &&
                    lower_c(v[q + 1]) == 'g' && lower_c(v[q + 2]) == 'b') {
                    colorStart = q; break;
                }
                if (q + 3 < segEnd && lower_c(v[q]) == 'h' &&
                    lower_c(v[q + 1]) == 's' && lower_c(v[q + 2]) == 'l') {
                    colorStart = q; break;
                }
            }
            u32 shcolor = 0x80000000u;
            int hasColor = 0;
            int lenEnd = segEnd;
            if (colorStart >= 0) {
                char tmp[CSS_VAR_VAL];
                int tl = segEnd - colorStart;
                if (tl > CSS_VAR_VAL - 1) tl = CSS_VAR_VAL - 1;
                for (int q = 0; q < tl; q++) tmp[q] = v[colorStart + q];
                tmp[tl] = 0;
                u32 c;
                if (color_parse(tmp, tl, &c)) { shcolor = c; hasColor = 1; }
                lenEnd = colorStart;
                while (lenEnd > 0 && is_space(v[lenEnd - 1])) lenEnd--;
            }
            /* Parse the leading length tokens. */
            int lens[4];
            int nlen = 0;
            int i = 0;
            while (i < lenEnd && nlen < 4) {
                while (i < lenEnd && is_space(v[i])) i++;
                if (i >= lenEnd) break;
                int s0 = i;
                while (i < lenEnd && !is_space(v[i])) i++;
                int px;
                if (parse_len_ctx(v + s0, i - s0, fpx, W_REF, &px))
                    lens[nlen++] = px;
            }
            if (nlen >= 2) {
                st->has_shadow = 1;
                st->shadow_x = (i16)lens[0];
                st->shadow_y = (i16)lens[1];
                st->shadow_blur = (u8)(nlen >= 3 ? (lens[2] > 255 ? 255 : lens[2]) : 0);
                st->shadow_spread = (u8)(nlen >= 4 ? (lens[3] > 255 ? 255 : lens[3]) : 0);
                st->shadow_color = shcolor;
            } else {
                st->has_shadow = 0;
            }
        }
    } else if (ci_eqn(p, pn, "transform")) {
        /* Only translation is applied; rotation and scaling are visual only
           and would need a transform matrix in the renderer. */
        int i = 0;
        while (i < vn) {
            /* translateX(...) */
            if (i + 11 <= vn && lower_c(v[i]) == 't' &&
                lower_c(v[i + 1]) == 'r' && lower_c(v[i + 2]) == 'a' &&
                lower_c(v[i + 3]) == 'n' && lower_c(v[i + 4]) == 's' &&
                lower_c(v[i + 5]) == 'l' && lower_c(v[i + 6]) == 'a' &&
                lower_c(v[i + 7]) == 't' && lower_c(v[i + 8]) == 'e' &&
                lower_c(v[i + 9]) == 'x' && v[i + 10] == '(') {
                int j = i + 11, depth = 1, s0 = j;
                while (j < vn && depth > 0) {
                    if (v[j] == '(') depth++;
                    else if (v[j] == ')') depth--;
                    if (depth > 0) j++;
                }
                int px;
                if (parse_len_ctx(v + s0, j - s0, fpx, W_REF, &px)) {
                    st->off_left = (i16)px; st->off_mask |= 8;
                }
                i = j + 1;
                continue;
            }
            /* translateY(...) */
            if (i + 11 <= vn && lower_c(v[i]) == 't' &&
                lower_c(v[i + 1]) == 'r' && lower_c(v[i + 2]) == 'a' &&
                lower_c(v[i + 3]) == 'n' && lower_c(v[i + 4]) == 's' &&
                lower_c(v[i + 5]) == 'l' && lower_c(v[i + 6]) == 'a' &&
                lower_c(v[i + 7]) == 't' && lower_c(v[i + 8]) == 'e' &&
                lower_c(v[i + 9]) == 'y' && v[i + 10] == '(') {
                int j = i + 11, depth = 1, s0 = j;
                while (j < vn && depth > 0) {
                    if (v[j] == '(') depth++;
                    else if (v[j] == ')') depth--;
                    if (depth > 0) j++;
                }
                int px;
                if (parse_len_ctx(v + s0, j - s0, fpx, VH_REF, &px)) {
                    st->off_top = (i16)px; st->off_mask |= 1;
                }
                i = j + 1;
                continue;
            }
            /* translate(...) */
            if (i + 10 <= vn && lower_c(v[i]) == 't' &&
                lower_c(v[i + 1]) == 'r' && lower_c(v[i + 2]) == 'a' &&
                lower_c(v[i + 3]) == 'n' && lower_c(v[i + 4]) == 's' &&
                lower_c(v[i + 5]) == 'l' && lower_c(v[i + 6]) == 'a' &&
                lower_c(v[i + 7]) == 't' && lower_c(v[i + 8]) == 'e' &&
                v[i + 9] == '(') {
                int j = i + 10, depth = 1, s0 = j;
                while (j < vn && depth > 0) {
                    if (v[j] == '(') depth++;
                    else if (v[j] == ')') depth--;
                    if (depth > 0) j++;
                }
                /* split on top-level comma */
                int k = s0, d2 = 0, comma = -1;
                while (k < j) {
                    if (v[k] == '(') d2++;
                    else if (v[k] == ')') d2--;
                    else if (v[k] == ',' && d2 == 0) { comma = k; break; }
                    k++;
                }
                if (comma >= 0) {
                    int px;
                    if (parse_len_ctx(v + s0, comma - s0, fpx, W_REF, &px)) {
                        st->off_left = (i16)px; st->off_mask |= 8;
                    }
                    if (parse_len_ctx(v + comma + 1, j - comma - 1, fpx, VH_REF, &px)) {
                        st->off_top = (i16)px; st->off_mask |= 1;
                    }
                } else {
                    int px;
                    if (parse_len_ctx(v + s0, j - s0, fpx, W_REF, &px)) {
                        st->off_left = (i16)px; st->off_mask |= 8;
                        st->off_top = (i16)px; st->off_mask |= 1;
                    }
                }
                i = j + 1;
                continue;
            }
            i++;
        }
    } else if (ci_eqn(p, pn, "background-size")) {
        if (ci_has(v, vn, "cover")) st->bg_fit = 2;
        else if (ci_has(v, vn, "contain")) st->bg_fit = 1;
        else if (ci_has(v, vn, "1px")) st->bg_fit = 3;
        else st->bg_fit = 0;
    } else if (ci_eqn(p, pn, "border-top-color") ||
               ci_eqn(p, pn, "border-right-color") ||
               ci_eqn(p, pn, "border-bottom-color") ||
               ci_eqn(p, pn, "border-left-color")) {
        u32 c;
        if (color_parse(v, vn, &c))
            st->border = c;
    } else if (ci_eqn(p, pn, "border-top-width") ||
               ci_eqn(p, pn, "border-right-width") ||
               ci_eqn(p, pn, "border-bottom-width") ||
               ci_eqn(p, pn, "border-left-width")) {
        int side = 0;
        if (ci_eqn(p, pn, "border-top-width")) side = 1;
        else if (ci_eqn(p, pn, "border-bottom-width")) side = 2;
        else if (ci_eqn(p, pn, "border-left-width")) side = 4;
        else if (ci_eqn(p, pn, "border-right-width")) side = 8;
        int px = 0;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px > 0)
            st->bsides |= (u8)side;
        else
            st->bsides &= (u8)~side;
        st->has_border = st->bsides != 0;
    } else if (ci_eqn(p, pn, "text-overflow")) {
        if (ci_has(v, vn, "ellipsis")) st->text_overflow = 1;
        else st->text_overflow = 0;
    } else if (ci_eqn(p, pn, "list-style") ||
               ci_eqn(p, pn, "list-style-type")) {
        if (ci_has(v, vn, "none"))
            st->list_none = 1;
        else
            st->list_none = 0;
    } else if (ci_eqn(p, pn, "letter-spacing")) {
        if (ci_has(v, vn, "normal"))
            st->letter_spacing = 0;
        else {
            int px;
            if (parse_len_ctx(v, vn, fpx, fpx, &px))
                st->letter_spacing = (i16)px;
        }
    } else if (ci_eqn(p, pn, "object-fit")) {
        if (ci_has(v, vn, "contain")) st->object_fit = 1;
        else if (ci_has(v, vn, "cover")) st->object_fit = 2;
        else st->object_fit = 0;
    } else if (ci_eqn(p, pn, "padding-inline-start")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_l = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "padding-inline-end")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px))
            st->pad_r = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "margin-block-start")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px))
            st->margin_top = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "margin-block-end")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, VH_REF, &px))
            st->margin_bottom = (u16)clamp_u16(px);
    } else if (ci_eqn(p, pn, "border-inline-start-color")) {
        u32 c;
        if (color_parse(v, vn, &c)) st->border = c;
    } else if (ci_eqn(p, pn, "border-inline-start-width")) {
        int px;
        if (parse_len_ctx(v, vn, fpx, W_REF, &px) && px > 0)
            st->bsides |= 4;
        else
            st->bsides &= (u8)~4;
        st->has_border = st->bsides != 0;
    } else if (ci_eqn(p, pn, "background-repeat")) {
        if (ci_has(v, vn, "no-repeat")) st->bg_repeat = 1;
        else if (ci_has(v, vn, "repeat-x")) st->bg_repeat = 2;
        else if (ci_has(v, vn, "repeat-y")) st->bg_repeat = 3;
        else st->bg_repeat = 0;
    } else if (ci_eqn(p, pn, "background-position")) {
        int xp = 0, yp = 0, xset = 0, yset = 0, ntok = 0;
        int i = 0;
        while (i < vn) {
            while (i < vn && is_space(v[i])) i++;
            if (i >= vn) break;
            int s = i;
            while (i < vn && !is_space(v[i])) i++;
            int tl = i - s;
            ntok++;
            int pct = 0, isPct = 0;
            for (int q = s; q < s + tl; q++) if (v[q] == '%') isPct = 1;
            if (isPct) {
                int n = 0;
                for (int q = s; q < s + tl; q++) {
                    if (v[q] >= '0' && v[q] <= '9') n = n * 10 + (v[q] - '0');
                    else if (v[q] == '%') break;
                }
                pct = n;
            } else if (ci_eqn(v + s, tl, "center")) pct = 50;
            else if (ci_eqn(v + s, tl, "right") ||
                     ci_eqn(v + s, tl, "bottom")) pct = 100;
            else if (ci_eqn(v + s, tl, "left") ||
                     ci_eqn(v + s, tl, "top")) pct = 0;
            else {
                int px;
                if (parse_len_ctx(v + s, tl, fpx, W_REF, &px))
                    pct = 0; /* pixel positions approximate to left */
            }
            if (!xset) { xp = pct; xset = 1; }
            else if (!yset) { yp = pct; yset = 1; }
        }
        if (ntok == 1 && !yset)
            yp = 50;
        if (xp < 0) xp = 0; if (xp > 100) xp = 100;
        if (yp < 0) yp = 0; if (yp > 100) yp = 100;
        st->bg_pos_x = (u8)xp;
        st->bg_pos_y = (u8)yp;
    } else if (ci_eqn(p, pn, "overflow") ||
               ci_eqn(p, pn, "overflow-x") || ci_eqn(p, pn, "overflow-y")) {
        if (ci_has(v, vn, "hidden")) st->overflow = 1;
        else if (ci_has(v, vn, "auto")) st->overflow = 2;
        else if (ci_has(v, vn, "scroll")) st->overflow = 3;
        else st->overflow = 0;
    } else if (ci_eqn(p, pn, "z-index")) {
        int px = 0;
        int neg = 0, i = 0;
        while (i < vn && is_space(v[i])) i++;
        if (i < vn && v[i] == '-') { neg = 1; i++; }
        while (i < vn && v[i] >= '0' && v[i] <= '9') { px = px * 10 + (v[i] - '0'); i++; }
        st->z_index = (i16)(neg ? -px : px);
    } else if (ci_eqn(p, pn, "object-position")) {
        int xp = 50, yp = 50, xset = 0, yset = 0, ntok = 0;
        int i = 0;
        while (i < vn) {
            while (i < vn && is_space(v[i])) i++;
            if (i >= vn) break;
            int s = i;
            while (i < vn && !is_space(v[i])) i++;
            int tl = i - s;
            ntok++;
            int pct = 50;
            int isPct = 0;
            for (int q = s; q < s + tl; q++) if (v[q] == '%') isPct = 1;
            if (isPct) {
                int n = 0;
                for (int q = s; q < s + tl; q++) {
                    if (v[q] >= '0' && v[q] <= '9') n = n * 10 + (v[q] - '0');
                    else if (v[q] == '%') break;
                }
                pct = n;
            } else if (ci_eqn(v + s, tl, "center")) pct = 50;
            else if (ci_eqn(v + s, tl, "right") ||
                     ci_eqn(v + s, tl, "bottom")) pct = 100;
            else if (ci_eqn(v + s, tl, "left") ||
                     ci_eqn(v + s, tl, "top")) pct = 0;
            if (!xset) { xp = pct; xset = 1; }
            else if (!yset) { yp = pct; yset = 1; }
        }
        if (ntok == 1 && !yset) yp = 50;
        if (xp < 0) xp = 0; if (xp > 100) xp = 100;
        if (yp < 0) yp = 0; if (yp > 100) yp = 100;
        st->object_pos_x = (u8)xp;
        st->object_pos_y = (u8)yp;
    } else if (ci_eqn(p, pn, "visibility")) {
        if (ci_has(v, vn, "hidden")) {
            st->hidden = 1;
            st->hide_text = 1;
        } else if (ci_has(v, vn, "visible")) {
            st->hidden = 0;
        }
    } else if (ci_eqn(p, pn, "content")) {
        /* generated content is not rendered */
    } else if (ci_eqn(p, pn, "outline") ||
               ci_eqn(p, pn, "transition") || ci_eqn(p, pn, "animation") ||
               ci_eqn(p, pn, "cursor") ||
               ci_eqn(p, pn, "pointer-events") ||
               ci_eqn(p, pn, "text-shadow")) {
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

        char buf[CSS_VAL_MAX];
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
            char namebuf[128];
            int nlen = 0;
            while (i < n) {
                if (sel[i] == '\\' && i + 1 < n) {
                    i++;
                    if (nlen < 127)
                        namebuf[nlen++] = sel[i];
                    i++;
                } else if (is_name_char(sel[i])) {
                    if (nlen < 127)
                        namebuf[nlen++] = sel[i];
                    i++;
                } else {
                    break;
                }
            }
            int len = nlen;
            if (len <= 0)
                return 0;
            if (kind == '.') {
                if (!class_has(cls, namebuf, len))
                    return 0;
            } else {
                if ((int)strlen(id) != len)
                    return 0;
                for (int k = 0; k < len; k++)
                    if (id[k] != namebuf[k])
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
static int flow_set;              /* DOM layout supplies the line origin */
static int flow_x0, flow_w, flow_block;
static int lay_dry;               /* measuring flex items without emitting */
static int line_open;             /* a line exists even before its first run */
static int line_atom;             /* the line holds an atomic inline box */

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
    if (line_open)
        return;
    line_open = 1;
    line_atom = 0;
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
    if (flow_set) {
        line_avail = flow_w > 0 ? flow_w : 32;
        line_x0 = flow_x0;
        line_block = flow_block;
    } else {
        line_avail = style_avail(st);
        line_x0 = (int)st->indent + (int)st->shift;
        line_block = cur_block;
    }
    line_align = st->align;
}

static void finish_line(void)
{
    if (!line_open)
        return;
    if (line_runs <= 0 && !line_atom) {
        line_open = 0;
        return;
    }
    if (!lay_dry) {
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
    }
    cur_y = line_y + line_h;
    line_runs = 0;
    line_w = 0;
    line_open = 0;
    line_atom = 0;
}

static void append_run(const Style *st, const char *s, int n)
{
    if (n <= 0)
        return;
    if (!line_open)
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

    int rfont = eff_font(st);
    if (!lay_dry) {
        if (html_page.run_count >= HTML_RUNS_MAX) {
            overflow = 1;
            return;
        }
        int off = text_append(src, sn);
        if (off < 0) {
            overflow = 1;
            return;
        }
        HtmlRun *r = &html_page.runs[html_page.run_count++];
        r->off = (u16)off;
        r->len = (u16)sn;
        r->font = (u8)rfont;
        r->bits = (u8)((st->underline ? 1 : 0) | (st->link ? 2 : 0) |
                       (st->box ? 4 : 0) | ((st->inline_bg && st->bg != 0xFFFFFFFFu) ? 8 : 0));
        r->link = st->link;
        r->color = opacity_color(st->color, st->opacity);
        r->bg = opacity_color(st->bg, st->opacity);
    }

    line_w += text_w(rfont, src);
    line_runs++;
    int fh = html_font_height(rfont);
    if (fh > line_h) line_h = fh;
    int fa = html_font_ascent(rfont);
    if (fa > line_ascent) line_ascent = fa;
}

static void place_text(const Style *st, const char *s, int n)
{
    if (st->hide_text)
        return;
    g_letter_spacing = st->letter_spacing;
    int font = eff_font(st);
    int guard = 0;
    int pos = 0;
    while (pos < n && guard++ < 400) {
        int w = measure_n(font, s + pos, n - pos);
        /* No line has started yet, so ask the style for the width it will
           get rather than trusting the previous line's. */
        int avail = line_open ? line_avail :
                    (flow_set && flow_w > 0 ? flow_w : style_avail(st));
        if (!st->nowrap && line_open && line_w > 0 &&
            line_w + (pending_space ? 4 : 0) + w > avail) {
            finish_line();
            if (s[pos] == ' ')
                pos++;
            continue;
        }
        if (st->nowrap && line_runs == 0 && line_w == 0 && w > avail) {
            if (st->text_overflow) {
                int ew = measure_n(font, "...", 3);
                int cut = fit_prefix(font, s + pos, n - pos, avail - ew);
                if (cut < 1) cut = 1;
                if (cut > n - pos) cut = n - pos;
                append_run(st, s + pos, cut);
                if (cut < n - pos)
                    append_run(st, "...", 3);
            } else {
                int cut = fit_prefix(font, s + pos, n - pos, avail);
                if (cut < 1) cut = 1;
                append_run(st, s + pos, cut);
            }
            pos = n;
            break;
        }
        if (!st->nowrap && line_runs == 0 && line_w == 0 && w > avail) {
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
    if (lay_dry)
        return 0;
    if (html_page.block_count >= HTML_BLOCKS_MAX)
        return 0;
    HtmlBlock *b = &html_page.blocks[html_page.block_count++];
    b->y = cur_y;
    b->h = 0;
    {
        int dx = 0, dy = 0;
        if (st->off_mask & 8) dx += st->off_left;
        else if (st->off_mask & 2) dx -= st->off_right;
        if (st->off_mask & 1) dy += st->off_top;
        else if (st->off_mask & 4) dy -= st->off_bottom;
        b->x = (u16)(st->indent + st->shift + off + dx);
        b->y = cur_y + dy;
    }
    b->w = (u16)w;
    b->bg = opacity_color(st->bg, st->opacity);
    b->border = opacity_color(st->border, st->opacity);
    b->pad_l = st->pad_l;
    b->pad_r = st->pad_r;
    b->has_bg = st->has_bg;
    b->has_border = st->has_border;
    b->bsides = st->bsides;
    b->radius = st->radius;
    /* A background image on an auto-height container would be stretched
       over all of its content; only a box that sizes itself gets one. */
    b->bg_img = st->h ? st->bg_img : 0;
    b->bg_fit = st->bg_fit;
    b->bg_repeat = st->bg_repeat;
    b->bg_pos_x = st->bg_pos_x;
    b->bg_pos_y = st->bg_pos_y;
    b->overflow = st->overflow;
    b->has_shadow = st->has_shadow;
    b->shadow_x = st->shadow_x;
    b->shadow_y = st->shadow_y;
    b->shadow_blur = st->shadow_blur;
    b->shadow_spread = st->shadow_spread;
    b->shadow_color = st->shadow_color;
    b->z_index = st->z_index;
    b->grad_n = st->grad_n;
    for (int gi = 0; gi < st->grad_n && gi < HTML_GRAD_LAYERS; gi++)
        b->grad[gi] = st->grad[gi];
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
                 "hr", "head", "noscript", "title", "iframe", "search",
                 "dialog", "menu", "datalist", "output", "progress", "meter",
                 "canvas", "picture", "audio", "video", "map", "object",
                 "embed", "slot", "hgroup", "portal",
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
    } else if (str_eq(n, "template")) {
        st->hidden = 1;
        st->hide_text = 1;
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

/* Large single-page apps put the whole program in inline scripts; one
   megabyte covers the pages this browser opens, and the size is capped so
   the arena stays bounded. */
#define JS_SRC_MAX (1024 * 1024)
static char js_src[JS_SRC_MAX];
static int js_src_len;

const char *html_scripts(void) { return js_src; }
int html_script_len(void) { return js_src_len; }
void html_script_reset(void) { js_src_len = 0; if (JS_SRC_MAX) js_src[0] = 0; }

void html_append_script(const char *src, int len)
{
    if (!src || len <= 0)
        return;
    int room = JS_SRC_MAX - 2 - js_src_len;
    if (room <= 0)
        return;
    int take = len < room ? len : room;
    for (int i = 0; i < take; i++)
        js_src[js_src_len++] = src[i];
    js_src[js_src_len++] = '\n';
    js_src[js_src_len] = 0;
}

static int script_type_ok(const char *at, int an)
{
    char type[40];
    if (!at || an <= 0 || !attr_get(at, an, "type", type, sizeof(type)))
        return 1;
    if (!type[0])
        return 1;
    /* Classic JavaScript only.  JSON data islands and text/plain blocks
       (e.g. embedded libraries parsed by the page itself) are not code. */
    return ci_has(type, (int)strlen(type), "javascript") ||
           ci_eqn(type, (int)strlen(type), "module");
}

static void open_script_at(const char *at, int an)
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
    if (close > start && script_type_ok(at, an)) {
        int room = JS_SRC_MAX - 2 - js_src_len;
        int n = close - start;
        if (n > room)
            n = room;
        if (n > 0) {
            for (int i = 0; i < n; i++) {
                char c = g_src[start + i];
                js_src[js_src_len++] = c;
            }
            js_src[js_src_len++] = '\n';
            js_src[js_src_len] = 0;
        }
    }
}

static void open_script_tag(void)
{
    open_script_at(0, 0);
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
    if (lay_dry || html_page.field_count >= HTML_FIELDS_MAX)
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
    f.grad_n = 0;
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
        open_script_at(at, an);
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
    st.off_mask = 0;
    st.off_top = 0;
    st.off_right = 0;
    st.off_bottom = 0;
    st.off_left = 0;
    st.bg_fit = 0;
    st.object_pos_x = 50;
    st.object_pos_y = 50;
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
                hi->fit = st.object_fit;
                hi->pos_x = st.object_pos_x;
                hi->pos_y = st.object_pos_y;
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
        if (!st.list_none) {
            char mark[12];
            int mn = 0;
            if (kind == 2) {
                if (idx >= 10) mark[mn++] = (char)('0' + idx / 10);
                mark[mn++] = (char)('0' + idx % 10);
                mark[mn++] = '.';
            } else {
                mark[mn++] = '*';
            }
            mark[mn++] = ' ';
            mark[mn] = 0;
            for (int i = 0; mark[i]; i++)
                word_push(mark[i]);
        }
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
    flow_set = 0;
    flow_x0 = flow_w = flow_block = 0;
    lay_dry = 0;
    line_open = 0;
    line_atom = 0;

    /* Linked stylesheets come before the document's own <style> blocks, so
       the page's rules still win where both match.  The sheet is parsed
       where it already sits: it is larger than any copy worth keeping. */
    if (ext_css && ext_css_len > 0)
        css_parse(ext_css, ext_css_len);


    Style base;
    style_base(&base);
    push_tag("body", &base, 0, "", "");
}


/* ========================================================================= */
/*  Stage 2: a real document tree, box layout and flexbox                     */
/* ========================================================================= */
/* The original parser laid out elements while it read them, which makes a
   block/flex box impossible to size before its content is known.  The
   document is now parsed into a bounded tree first; styles are resolved on
   the way down (with the ancestor chain available to selectors), then a box
   layout pass walks the tree and produces the same display list. */

#define DOM_MAX        12288
#define DOM_TEXT_MAX  (320 * 1024)
#define DOM_ATTR_MAX  (320 * 1024)
#define DOM_DEPTH       96
#define DOM_NO_PARENT  0xFFFFu

enum { DOM_DOC = 0, DOM_ELEM = 1, DOM_TEXT = 2 };

typedef struct {
    u16 parent;
    u16 first_child, last_child;
    u16 next_sibling, prev_sibling;
    u32 attr_off, attr_len, attr_cap;
    u32 text_off, text_len, text_cap;
    u8  type;
    char tag[12];
} DomNode;

static DomNode dom_nodes[DOM_MAX];
static int dom_count;
static char dom_text[DOM_TEXT_MAX];
static int dom_text_len;
static char dom_attr[DOM_ATTR_MAX];
static int dom_attr_len;
static u16 dom_link[DOM_MAX];
static u16 dom_var_mark[DOM_MAX];
static int dom_dirty;

/* Live values of form controls, kept across relayouts and shared with JS. */
#define DOM_VAL_MAX 128
typedef struct { u32 node; u8 len; char val[72]; } DomVal;
static DomVal dom_vals[DOM_VAL_MAX];
static int dom_val_count;

static int dom_val_find(u32 node)
{
    for (int i = 0; i < dom_val_count; i++)
        if (dom_vals[i].node == node)
            return i;
    return -1;
}

static int dom_val_get(u32 node, char *out, int max)
{
    int i = dom_val_find(node);
    if (i < 0)
        return 0;
    int n = dom_vals[i].len;
    if (n > max - 1)
        n = max - 1;
    for (int k = 0; k < n; k++)
        out[k] = dom_vals[i].val[k];
    out[n] = 0;
    return 1;
}

static void dom_val_set(u32 node, const char *s, int len)
{
    if (len < 0)
        len = 0;
    if (len > 71)
        len = 71;
    int i = dom_val_find(node);
    if (i < 0) {
        if (dom_val_count >= DOM_VAL_MAX)
            return;
        i = dom_val_count++;
        dom_vals[i].node = node;
    }
    for (int k = 0; k < len; k++)
        dom_vals[i].val[k] = s ? s[k] : 0;
    dom_vals[i].val[len] = 0;
    dom_vals[i].len = (u8)len;
}
static i32 dom_bx[DOM_MAX], dom_by[DOM_MAX];
static i32 dom_bw[DOM_MAX], dom_bh[DOM_MAX];

static u16 dom_open[DOM_DEPTH];
static int dom_depth;

static int dom_add_node(int parent, int type, const char *tag, int tn)
{
    if (dom_count >= DOM_MAX || parent < 0 || parent >= dom_count)
        return 0;
    int idx = dom_count++;
    DomNode *n = &dom_nodes[idx];
    memset(n, 0, sizeof(*n));
    n->parent = (u16)parent;
    n->type = (u8)type;
    if (tag) {
        int k = 0;
        while (k < tn && k < 11) {
            n->tag[k] = lower_c(tag[k]);
            k++;
        }
        n->tag[k] = 0;
    }
    DomNode *p = &dom_nodes[parent];
    n->prev_sibling = p->last_child;
    if (p->last_child)
        dom_nodes[p->last_child].next_sibling = (u16)idx;
    else
        p->first_child = (u16)idx;
    p->last_child = (u16)idx;
    return idx;
}

static void dom_add_text(int parent, const char *s, int len)
{
    if (len <= 0 || dom_text_len + len + 1 >= DOM_TEXT_MAX)
        return;
    /* Coalesce with an immediately preceding text node: an entity split
       into separate chunks should behave as one run of text. */
    if (parent >= 0 && parent < dom_count) {
        DomNode *p = &dom_nodes[parent];
        if (p->last_child && dom_nodes[p->last_child].type == DOM_TEXT) {
            DomNode *prev = &dom_nodes[p->last_child];
            if (prev->text_off + prev->text_len == (u32)dom_text_len) {
                for (int i = 0; i < len; i++)
                    dom_text[dom_text_len++] = s[i];
                dom_text[dom_text_len] = 0;
                prev->text_len += (u32)len;
                prev->text_cap = prev->text_len;
                return;
            }
        }
    }
    int off = dom_text_len;
    for (int i = 0; i < len; i++)
        dom_text[dom_text_len++] = s[i];
    dom_text[dom_text_len] = 0;
    int idx = dom_add_node(parent, DOM_TEXT, 0, 0);
    if (idx) {
        dom_nodes[idx].text_off = (u32)off;
        dom_nodes[idx].text_len = (u32)len;
        dom_nodes[idx].text_cap = (u32)len;
    } else {
        dom_text_len = off;
    }
}

static void dom_add_text_chunk(int parent, const char *s, int n)
{
    char buf[512];
    int bl = 0;
    int i = 0;
    while (i < n) {
        char c = s[i];
        if (c == '&') {
            char eb[8];
            int el = 0;
            int used = entity_decode(s + i, n - i, eb, &el);
            if (used > 0) {
                for (int k = 0; k < el; k++) {
                    if (bl >= (int)sizeof(buf)) {
                        dom_add_text(parent, buf, bl);
                        bl = 0;
                    }
                    buf[bl++] = eb[k];
                }
                i += used;
                continue;
            }
        }
        if ((unsigned char)c >= 0x80) {
            unsigned int c0 = (unsigned char)c;
            int cp = -1;
            if ((c0 & 0xE0) == 0xC0 && i + 1 < n) {
                cp = (int)(((c0 & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F));
                i += 2;
            } else if ((c0 & 0xF0) == 0xE0 && i + 2 < n) {
                cp = (int)(((c0 & 0x0F) << 12) |
                           (((unsigned char)s[i + 1] & 0x3F) << 6) |
                           ((unsigned char)s[i + 2] & 0x3F));
                i += 3;
            } else if ((c0 & 0xF8) == 0xF0 && i + 3 < n) {
                cp = 0x10000;
                i += 4;
            } else {
                i++;
                continue;
            }
            c = cp >= 0x10000 ? '?' : latin_fold(cp);
        } else {
            i++;
        }
        if (bl >= (int)sizeof(buf)) {
            dom_add_text(parent, buf, bl);
            bl = 0;
        }
        buf[bl++] = c;
    }
    if (bl > 0)
        dom_add_text(parent, buf, bl);
}

static void dom_copy_attrs(DomNode *n, const char *at, int an)
{
    if (dom_attr_len + an + 1 > DOM_ATTR_MAX)
        an = DOM_ATTR_MAX - dom_attr_len - 1;
    if (an < 0)
        an = 0;
    n->attr_off = (u32)dom_attr_len;
    n->attr_len = (u32)an;
    n->attr_cap = (u32)an;
    for (int i = 0; i < an; i++)
        dom_attr[dom_attr_len++] = at[i];
    dom_attr[dom_attr_len] = 0;
}

static int dom_skip_tag(const char *tag)
{
    return str_eq(tag, "head") || str_eq(tag, "meta") ||
           str_eq(tag, "link") || str_eq(tag, "base") ||
           str_eq(tag, "title") || str_eq(tag, "style") ||
           str_eq(tag, "script") || str_eq(tag, "noscript") ||
           str_eq(tag, "template") || str_eq(tag, "svg");
}

static void dom_build(const char *src, int len)
{
    dom_count = 1;
    dom_val_count = 0;
    dom_dirty = 0;
    memset(&dom_nodes[0], 0, sizeof(dom_nodes[0]));
    dom_text_len = 0;
    dom_attr_len = 0;
    dom_text[0] = 0;
    dom_attr[0] = 0;
    memset(dom_link, 0, sizeof(dom_link));
    dom_open[0] = 0;
    dom_depth = 1;
    g_src = src;
    g_len = len;
    g_skip_to = -1;

    int i = 0;
    while (i < len && dom_count < DOM_MAX) {
        if (g_skip_to > i) {
            i = g_skip_to;
            g_skip_to = -1;
            continue;
        }
        char c = src[i];
        if (c != '<') {
            int j = i;
            while (j < len && src[j] != '<')
                j++;
            dom_add_text_chunk(dom_open[dom_depth - 1], src + i, j - i);
            i = j;
            continue;
        }
        if (i + 3 < len && src[i + 1] == '!' && src[i + 2] == '-' &&
            src[i + 3] == '-') {
            i += 4;
            while (i + 2 < len && !(src[i] == '-' && src[i + 1] == '-' &&
                                    src[i + 2] == '>'))
                i++;
            i = i + 3 < len ? i + 3 : len;
            continue;
        }
        if (i + 1 < len && src[i + 1] == '!') {
            while (i < len && src[i] != '>')
                i++;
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
            g_skip_to = gt + 1;
            if (close) {
                if (nn > 0) {
                    for (int k = dom_depth - 1; k >= 1; k--) {
                        if (str_eq(dom_nodes[dom_open[k]].tag, name)) {
                            dom_depth = k;
                            break;
                        }
                    }
                }
                i = g_skip_to;
                g_skip_to = -1;
                continue;
            }
            if (str_eq(name, "style")) {
                open_style_tag();
                i = g_skip_to;
                g_skip_to = -1;
                continue;
            }
            if (str_eq(name, "script")) {
                open_script_at(src + j, gt - j);
                i = g_skip_to;
                g_skip_to = -1;
                continue;
            }
            int selfclose = gt > j && src[gt - 1] == '/';
            int is_void = is_void_tag(name) || selfclose;
            if (!is_void && is_block_tag(name) && dom_depth > 1) {
                const char *top = dom_nodes[dom_open[dom_depth - 1]].tag;
                if (str_eq(top, "p") || str_eq(top, "li"))
                    dom_depth--;
            }
            int parent = dom_open[dom_depth - 1];
            int idx = dom_add_node(parent, DOM_ELEM, name, nn);
            if (idx) {
                dom_copy_attrs(&dom_nodes[idx], src + j, gt - j);
                if (!is_void && !str_eq(name, "input") &&
                    !str_eq(name, "img") && !str_eq(name, "br") &&
                    !str_eq(name, "hr") && !str_eq(name, "meta") &&
                    !str_eq(name, "link") && !str_eq(name, "base") &&
                    !str_eq(name, "style") && !str_eq(name, "script")) {
                    if (dom_depth < DOM_DEPTH)
                        dom_open[dom_depth++] = (u16)idx;
                }
            }
            i = g_skip_to;
            g_skip_to = -1;
            continue;
        }
        i++;
    }
}

/* ---- computed styles ---------------------------------------------------- */
static void dom_reset_box(Style *s)
{
    s->margin_top = s->margin_bottom = s->margin_l = s->margin_r = 0;
    s->pad_l = s->pad_r = s->pad_t = s->pad_b = 0;
    s->indent = 0;
    s->max_w = s->min_w = 0;
    s->radius = 0;
    s->center = 0;
    s->bg_img = 0;
    s->grad_n = 0;
    s->has_bg = 0;
    s->inline_bg = 0;
    s->row = 0;
    s->iblock = 0;
    s->blockify = 0;
    s->has_border = 0;
    s->bsides = 0;
    s->w = s->h = 0;
    s->min_h = s->max_h = 0;
    s->box = 0;
    s->bg = 0xFFFFFFFFu;
    s->border = DEFAULT_RULE;
    s->hidden = 0;
    s->abs = 0;
    s->pos = 0;
    s->border_box = 0;
    s->shift = 0;
    s->display = 0;
    s->flex_dir = 0;
    s->justify = 0;
    s->align_items = 0;
    s->wrap = 0;
    s->grow_f = 0;
    s->shrink_f = 256;
    s->basis = 0;
    s->basis_set = 0;
    s->gap_row = s->gap_col = 0;
    s->align_self = 0;
    s->order = 0;
    s->grid_cols = 0;
    s->grid_minw = 0;
    s->grid_n = 0;
    s->grid_span = 0;
    for (int gi = 0; gi < 12; gi++)
        s->grid_track[gi] = 0;
}

static int dom_child_index(int idx)
{
    int parent = dom_nodes[idx].parent;
    int k = 0;
    for (int c = dom_nodes[parent].first_child; c; c = dom_nodes[c].next_sibling) {
        if (dom_nodes[c].type != DOM_ELEM)
            continue;
        k++;
        if (c == idx)
            break;
    }
    return k > 0 ? k : 1;
}

static void dom_prep_style(int idx, const Style *parent, int wref, Style *out)
{
    DomNode *n = &dom_nodes[idx];
    Style st = *parent;
    dom_reset_box(&st);
    apply_defaults(n->tag, &st);
    char cls[160], id[64], style_attr[320];
    cls[0] = id[0] = style_attr[0] = 0;
    const char *at = dom_attr + n->attr_off;
    int an = (int)n->attr_len;
    attr_get(at, an, "class", cls, sizeof(cls));
    attr_get(at, an, "id", id, sizeof(id));
    attr_get(at, an, "style", style_attr, sizeof(style_attr));
    W_REF = wref > 0 ? wref : 1;
    int vm = css_var_count;
    g_new_var_mark = (u16)vm;
    style_from_attrs(&st, at, an, style_attr, cls, id, n->tag,
                     dom_child_index(idx));
    dom_var_mark[idx] = (u16)vm;
    if (str_eq(n->tag, "a")) {
        char href[HTML_URL_MAX];
        if (attr_get(at, an, "href", href, sizeof(href)) && href[0]) {
            if (!dom_link[idx]) {
                add_link(&st, href);
                dom_link[idx] = st.link;
            } else {
                st.link = dom_link[idx];
            }
        } else {
            st.link = 0;
        }
    }
    *out = st;
}

static void dom_push_ctx(int idx, const Style *st)
{
    if (sp >= TAG_MAX)
        return;
    DomNode *n = &dom_nodes[idx];
    TagEnt *e = &stack[sp++];
    int k = 0;
    while (n->tag[k] && k < 9) { e->name[k] = n->tag[k]; k++; }
    e->name[k] = 0;
    char cls[160], id[64];
    cls[0] = id[0] = 0;
    const char *at = dom_attr + n->attr_off;
    int an = (int)n->attr_len;
    attr_get(at, an, "class", cls, sizeof(cls));
    attr_get(at, an, "id", id, sizeof(id));
    k = 0;
    while (cls[k] && k < (int)sizeof(e->cls) - 1) { e->cls[k] = cls[k]; k++; }
    e->cls[k] = 0;
    k = 0;
    while (id[k] && k < (int)sizeof(e->id) - 1) { e->id[k] = id[k]; k++; }
    e->id[k] = 0;
    e->st = *st;
    e->w_ref = W_REF;
    e->is_block = (u8)is_block_tag(n->tag);
    e->row = st->row;
    e->list_kind = 0;
    e->list_i = 0;
    e->block_id = 0;
    e->var_mark = dom_var_mark[idx];
    e->child_count = 0;
    e->attr_off = (int)n->attr_off;
    e->attr_len = (int)n->attr_len;
}

static void dom_pop_ctx(void)
{
    if (sp > 0) {
        TagEnt *e = &stack[sp - 1];
        if (css_var_count > (int)e->var_mark)
            css_var_count = e->var_mark;
        else if (css_var_count < 0)
            css_var_count = 0;
        sp--;
    }
}

static int dom_display(const Style *st, const char *tag)
{
    if (st->hidden || st->display == 1 || dom_skip_tag(tag))
        return 1;
    if (st->display)
        return st->display;
    if (st->iblock)
        return 4;
    if (is_block_tag(tag))
        return 2;
    if (str_eq(tag, "button") || str_eq(tag, "input") ||
        str_eq(tag, "textarea") || str_eq(tag, "select") ||
        str_eq(tag, "img") || str_eq(tag, "iframe"))
        return 4;
    return 3;
}

/* ---- text emission ------------------------------------------------------ */
static void lay_emit_word(const Style *st, const char *s, int n)
{
    if (st->hide_text || n <= 0)
        return;
    char buf[WORD_MAX + 8];
    int tn = 0;
    if (pending_space && (line_runs > 0 || line_atom || line_w > 0))
        buf[tn++] = ' ';
    pending_space = 0;
    if (st->transform == 1)
        for (int i = 0; i < n && tn < WORD_MAX; i++)
            buf[tn++] = upper_c(s[i]);
    else if (st->transform == 2)
        for (int i = 0; i < n && tn < WORD_MAX; i++)
            buf[tn++] = lower_c(s[i]);
    else {
        int first = 1;
        for (int i = 0; i < n && tn < WORD_MAX; i++) {
            char c = s[i];
            if (st->transform == 3 && first)
                c = upper_c(c);
            buf[tn++] = c;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
                first = 0;
        }
    }
    if (tn > 0)
        place_text(st, buf, tn);
}

static void lay_emit_text(const Style *st, const char *s, int len)
{
    if (st->hide_text || len <= 0)
        return;
    if (st->pre) {
        char buf[WORD_MAX + 2];
        int bn = 0;
        for (int i = 0; i < len; i++) {
            char c = s[i];
            if (c == '\r')
                continue;
            if (c == '\n') {
                if (bn > 0) {
                    pending_space = 0;
                    place_text(st, buf, bn);
                    bn = 0;
                }
                finish_line();
                pending_space = 0;
                continue;
            }
            if (c == '\t')
                c = ' ';
            if (bn >= WORD_MAX) {
                pending_space = 0;
                place_text(st, buf, bn);
                bn = 0;
            }
            buf[bn++] = c;
        }
        if (bn > 0) {
            if (line_runs > 0 && pending_space)
                place_text(st, " ", 1);
            pending_space = 0;
            place_text(st, buf, bn);
        }
        return;
    }
    char word[WORD_MAX + 2];
    int wn = 0;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (is_space(c)) {
            if (wn > 0) {
                lay_emit_word(st, word, wn);
                wn = 0;
            }
            pending_space = 1;
        } else {
            if (wn >= WORD_MAX) {
                lay_emit_word(st, word, wn);
                wn = 0;
            }
            word[wn++] = c;
        }
    }
    if (wn > 0)
        lay_emit_word(st, word, wn);
}

static int dom_text_width_n(const Style *st, const char *s, int len)
{
    int font = eff_font(st);
    int w = 0, word = 0, spaces = 0, have = 0;
    for (int i = 0; i < len; i++) {
        if (is_space(s[i])) {
            if (word) {
                if (have) {
                    int sp = font == HTML_FONT_TITLE ? 6 : 4;
                    if (spaces > 1) spaces = 1;
                    w += spaces * sp;
                }
                w += measure_n(font, s + i - word, word);
                word = 0; spaces = 0; have = 1;
            }
            spaces = 1;
        } else {
            word++;
        }
    }
    if (word) {
        if (have && spaces)
            w += font == HTML_FONT_TITLE ? 6 : 4;
        w += measure_n(font, s + len - word, word);
    }
    return w;
}

/* ---- intrinsic widths --------------------------------------------------- */
static int dom_intrinsic_width(int idx, const Style *parent_st, const Style *st,
                               int wref, int depth);

static int dom_explicit_outer_w(const Style *st)
{
    if (!st->max_w && !st->w)
        return 0;
    int pads = (int)st->pad_l + (int)st->pad_r;
    int w = st->max_w ? (int)st->max_w : (int)st->w;
    if (!st->border_box)
        w += pads;
    int minw = st->min_w ? (st->min_w + (st->border_box ? 0 : pads)) : 0;
    if (minw > w)
        w = minw;
    return w;
}

static int dom_intrinsic_children(int idx, const Style *st, int wref, int depth)
{
    int maxw = 0;
    int row = (dom_display(st, dom_nodes[idx].tag) == 5 ||
               dom_display(st, dom_nodes[idx].tag) == 6 ||
               dom_display(st, dom_nodes[idx].tag) == 7);
    int sum = 0;
    int count = 0;
    for (int c = dom_nodes[idx].first_child; c; c = dom_nodes[c].next_sibling) {
        DomNode *cn = &dom_nodes[c];
        int cw = 0;
        if (cn->type == DOM_TEXT) {
            const char *t = dom_text + cn->text_off;
            int tl = (int)cn->text_len;
            cw = dom_text_width_n(st, t, tl);
        } else if (cn->type == DOM_ELEM) {
            int vm = css_var_count;
            Style cst;
            dom_prep_style(c, st, wref, &cst);
            if (dom_display(&cst, cn->tag) != 1) {
                dom_push_ctx(c, &cst);
                cw = dom_intrinsic_width(c, st, &cst, wref, depth + 1);
                dom_pop_ctx();
            }
            css_var_count = vm;
        }
        if (cw <= 0)
            continue;
        if (row) {
            sum += cw;
            count++;
        } else if (cw > maxw) {
            maxw = cw;
        }
    }
    if (row) {
        int gap = (int)st->gap_col;
        if (count > 1)
            sum += gap * (count - 1);
        return sum;
    }
    return maxw;
}

static int dom_img_width_dims(int idx, int *out_w, int *out_h)
{
    DomNode *n = &dom_nodes[idx];
    const char *at = dom_attr + n->attr_off;
    int an = (int)n->attr_len;
    char src[HTML_URL_MAX], wa[16], ha[16];
    src[0] = wa[0] = ha[0] = 0;
    attr_get(at, an, "src", src, sizeof(src));
    attr_get(at, an, "width", wa, sizeof(wa));
    attr_get(at, an, "height", ha, sizeof(ha));
    int ww = 0, wh = 0;
    for (int i = 0; wa[i]; i++)
        if (wa[i] >= '0' && wa[i] <= '9') ww = ww * 10 + (wa[i] - '0');
    for (int i = 0; ha[i]; i++)
        if (ha[i] >= '0' && ha[i] <= '9') wh = wh * 10 + (ha[i] - '0');
    int iw = ww, ih = wh;
    if ((!iw || !ih) && src[0]) {
        char dec[HTML_URL_MAX], full[HTML_URL_MAX];
        attr_decode(src, (int)strlen(src), dec, sizeof(dec));
        if (!(dec[0] == 'd' && dec[1] == 'a' && dec[2] == 't' &&
              dec[3] == 'a' && dec[4] == ':')) {
            res_join(g_base, dec, full, sizeof(full));
            int ix = res_image_index(full);
            const Img *im = res_image_get(ix);
            if (im && im->w > 0 && im->h > 0) {
                if (!iw)
                    iw = im->w;
                if (!ih)
                    ih = wh && ww ? wh : im->h;
                if (iw == im->w && !ih)
                    ih = im->h;
            }
        }
    }
    if (!iw)
        iw = 16;
    if (!ih)
        ih = 16;
    if (out_w) *out_w = iw;
    if (out_h) *out_h = ih;
    return iw > 0 && ih > 0;
}

static int dom_iframe_width_dims(int idx, int *out_w, int *out_h)
{
    DomNode *n = &dom_nodes[idx];
    const char *at = dom_attr + n->attr_off;
    int an = (int)n->attr_len;
    char wa[16], ha[16];
    wa[0] = ha[0] = 0;
    attr_get(at, an, "width", wa, sizeof(wa));
    attr_get(at, an, "height", ha, sizeof(ha));
    int ww = 0, wh = 0;
    for (int i = 0; wa[i]; i++)
        if (wa[i] >= '0' && wa[i] <= '9') ww = ww * 10 + (wa[i] - '0');
    for (int i = 0; ha[i]; i++)
        if (ha[i] >= '0' && ha[i] <= '9') wh = wh * 10 + (ha[i] - '0');
    if (!ww)
        ww = 300;
    if (!wh)
        wh = 150;
    if (out_w) *out_w = ww;
    if (out_h) *out_h = wh;
    return 1;
}

static int dom_intrinsic_width(int idx, const Style *parent_st, const Style *st,
                               int wref, int depth)
{
    (void)parent_st;
    if (depth > 24)
        return 0;
    int exp = dom_explicit_outer_w(st);
    if (exp)
        return exp;
    DomNode *n = &dom_nodes[idx];
    if (str_eq(n->tag, "input") || str_eq(n->tag, "textarea")) {
        int pads = st->pad_l + st->pad_r;
        int w = str_eq(n->tag, "textarea") ? 200 : 180;
        return w + pads;
    }
    if (str_eq(n->tag, "img")) {
        int w, h;
        dom_img_width_dims(idx, &w, &h);
        return w + st->pad_l + st->pad_r;
    }
    if (str_eq(n->tag, "iframe")) {
        int w, h;
        dom_iframe_width_dims(idx, &w, &h);
        return w + st->pad_l + st->pad_r;
    }
    int pads = (int)st->pad_l + (int)st->pad_r;
    int cw = dom_intrinsic_children(idx, st, wref, depth);
    if (cw <= 0)
        cw = 0;
    cw += pads;
    if (st->min_w && cw < (int)st->min_w + (st->border_box ? 0 : pads))
        cw = (int)st->min_w + (st->border_box ? 0 : pads);
    return cw;
}

/* ---- box layout --------------------------------------------------------- */
typedef struct { int w, h; } LayoutRes;
typedef struct {
    int cur_y, pending_gap, pending_space;
    int line_first, line_runs, line_w, line_h, line_ascent;
    int line_y, line_avail, line_x0, line_align, line_block;
    int line_open, line_atom;
    int flow_set, flow_x0, flow_w, flow_block;
    int W_REF, cur_block;
} LayState;

static void lay_save(LayState *s)
{
    s->cur_y = cur_y; s->pending_gap = pending_gap;
    s->pending_space = pending_space;
    s->line_first = line_first; s->line_runs = line_runs;
    s->line_w = line_w; s->line_h = line_h; s->line_ascent = line_ascent;
    s->line_y = line_y; s->line_avail = line_avail; s->line_x0 = line_x0;
    s->line_align = line_align; s->line_block = line_block;
    s->line_open = line_open; s->line_atom = line_atom;
    s->flow_set = flow_set; s->flow_x0 = flow_x0;
    s->flow_w = flow_w; s->flow_block = flow_block;
    s->W_REF = W_REF; s->cur_block = cur_block;
}

static void lay_restore(const LayState *s)
{
    cur_y = s->cur_y; pending_gap = s->pending_gap;
    pending_space = s->pending_space;
    line_first = s->line_first; line_runs = s->line_runs;
    line_w = s->line_w; line_h = s->line_h; line_ascent = s->line_ascent;
    line_y = s->line_y; line_avail = s->line_avail; line_x0 = s->line_x0;
    line_align = s->line_align; line_block = s->line_block;
    line_open = s->line_open; line_atom = s->line_atom;
    flow_set = s->flow_set; flow_x0 = s->flow_x0;
    flow_w = s->flow_w; flow_block = s->flow_block;
    W_REF = s->W_REF; cur_block = s->cur_block;
}

static int dom_explicit_width(const Style *st)
{
    if (!st->w)
        return 0;
    int pads = (int)st->pad_l + (int)st->pad_r;
    return (int)st->w + (st->border_box ? 0 : pads);
}

static int dom_explicit_height(const Style *st)
{
    if (!st->h)
        return 0;
    int pads = (int)st->pad_t + (int)st->pad_b;
    return (int)st->h + (st->border_box ? 0 : pads);
}

static int dom_clamp_w(const Style *st, int w)
{
    int pads = (int)st->pad_l + (int)st->pad_r;
    int extra = st->border_box ? 0 : pads;
    if (st->max_w) {
        int m = (int)st->max_w + extra;
        if (m > 0 && w > m)
            w = m;
    }
    if (st->min_w) {
        int m = (int)st->min_w + extra;
        if (w < m)
            w = m;
    }
    return w;
}

static int dom_clamp_h(const Style *st, int h)
{
    int pads = (int)st->pad_t + (int)st->pad_b;
    int extra = st->border_box ? 0 : pads;
    if (st->max_h) {
        int m = (int)st->max_h + extra;
        if (m > 0 && h > m)
            h = m;
    }
    if (st->min_h) {
        int m = (int)st->min_h + extra;
        if (h < m)
            h = m;
    }
    return h;
}
typedef struct { int content_x, content_w, block_id, cursor_y; } FlowCtx;

enum { F_BLOCK_FILL = 1, F_FLEX_ITEM = 2 };

static void lay_box_style(int idx, const Style *st, int border_x, int border_y,
                          int avail_w, int forced_w, int forced_h, int flags,
                          LayoutRes *res);
static void lay_emit_li_marker(int idx, const Style *st);
static void lay_flow_children(int idx, const Style *st, FlowCtx *ctx);
static int lay_flex_content(int idx, const Style *st, int cx, int cy, int cw,
                            int bid, int *out_h);
static int lay_grid_content(int idx, const Style *st, int cx, int cy, int cw,
                            int bid, int *out_h);

static void dom_block_metrics(const Style *st, int avail_w, int *off, int *w_out)
{
    int ind = (int)st->indent;
    int avail = avail_w - ind - (int)st->margin_l - (int)st->margin_r;
    if (avail < 1)
        avail = 1;
    int w = avail;
    int pads = (int)st->pad_l + (int)st->pad_r;
    int extra = st->border_box ? 0 : pads;
    int lim = st->max_w ? (int)st->max_w + extra : 0;
    if (lim && lim < w)
        w = lim;
    if (st->w) {
        int ww = (int)st->w + extra;
        if (ww < w)
            w = ww;
    }
    int minw = st->min_w ? (int)st->min_w + extra : 0;
    if (minw && w < minw) {
        w = minw;
        if (w > avail)
            w = avail;
    }
    if (w < 1)
        w = 1;
    int o = ind + (int)st->margin_l;
    if (st->center) {
        int space = avail - w;
        if (space > 0)
            o += space / 2;
    }
    *off = o;
    *w_out = w;
}

static int dom_add_block(const Style *st, int x, int y, int w, int h,
                         u32 bg, u32 border, int has_bg, int has_border,
                         int bsides, int radius, int pad_l, int pad_r, int bg_img)
{
    if (lay_dry || html_page.block_count >= HTML_BLOCKS_MAX)
        return 0;
    HtmlBlock *b = &html_page.blocks[html_page.block_count++];
    b->x = (u16)(x < 0 ? 0 : x > 65535 ? 65535 : x);
    b->y = y;
    b->w = (u16)(w < 0 ? 0 : w > 65535 ? 65535 : w);
    b->h = h;
    b->bg = bg;
    b->border = border;
    b->pad_l = (u16)pad_l;
    b->pad_r = (u16)pad_r;
    b->has_bg = (u8)has_bg;
    b->has_border = (u8)has_border;
    b->bsides = (u8)bsides;
    b->radius = (u16)radius;
    b->bg_img = (u8)bg_img;
    b->grad_n = st->grad_n;
    for (int gi = 0; gi < st->grad_n && gi < HTML_GRAD_LAYERS; gi++)
        b->grad[gi] = st->grad[gi];
    return html_page.block_count;
}

static int dom_has_box(const Style *st)
{
    return st->has_bg || st->has_border || st->pad_l || st->pad_r ||
           st->pad_t || st->pad_b || st->w || st->h || st->bg_img ||
           st->grad_n || st->radius;
}

static int dom_form_action(int idx, char *out, int max)
{
    for (int p = dom_nodes[idx].parent; p > 0; p = dom_nodes[p].parent) {
        if (!str_eq(dom_nodes[p].tag, "form"))
            continue;
        char v[HTML_URL_MAX];
        v[0] = 0;
        const char *at = dom_attr + dom_nodes[p].attr_off;
        if (!attr_get(at, (int)dom_nodes[p].attr_len, "action", v, sizeof(v)))
            return 0;
        attr_decode(v, (int)strlen(v), out, max);
        return out[0] != 0;
    }
    return 0;
}

static void lay_input(int idx, const Style *st, int border_x, int border_y,
                      int avail_w, int forced_w, int forced_h,
                      LayoutRes *res)
{
    DomNode *n = &dom_nodes[idx];
    const char *at = dom_attr + n->attr_off;
    int an = (int)n->attr_len;
    char type[24];
    type[0] = 0;
    attr_get(at, an, "type", type, sizeof(type));
    int tl = (int)strlen(type);
    if (ci_has(type, tl, "hidden")) {
        res->w = res->h = 0;
        return;
    }
    int is_text = !type[0] || ci_eqn(type, tl, "text") ||
                  ci_eqn(type, tl, "search") || ci_eqn(type, tl, "email") ||
                  ci_eqn(type, tl, "url") || ci_eqn(type, tl, "tel") ||
                  ci_eqn(type, tl, "number") || ci_eqn(type, tl, "password");
    int is_textarea = str_eq(n->tag, "textarea");
    if (is_textarea)
        is_text = 1;
    int is_button = ci_has(type, tl, "submit") || ci_has(type, tl, "button") ||
                    ci_has(type, tl, "reset") || ci_has(type, tl, "image");
    int pads = (int)st->pad_l + (int)st->pad_r;
    int w = 0;
    if (forced_w > 0)
        w = forced_w;
    else {
        int exp = dom_explicit_outer_w(st);
        if (exp)
            w = exp;
        else if (is_button) {
            char val[96];
            val[0] = 0;
            attr_get(at, an, "value", val, sizeof(val));
            if (!val[0]) {
                const char *dv = str_eq(type, "reset") ? "Reset" : "Submit";
                int di = 0;
                while (dv[di] && di < (int)sizeof(val) - 1) {
                    val[di] = dv[di];
                    di++;
                }
                val[di] = 0;
            }
            w = dom_text_width_n(st, val, (int)strlen(val)) + 16 + pads;
        } else {
            w = 180 + pads;
        }
        if (w > avail_w)
            w = avail_w;
        if (w < 16)
            w = 16;
    }
    int h = 0;
    if (forced_h > 0)
        h = forced_h;
    else if (st->h) {
        h = st->border_box ? (int)st->h : (int)st->h + st->pad_t + st->pad_b;
    } else if (is_textarea) {
        char rows[12];
        rows[0] = 0;
        attr_get(at, an, "rows", rows, sizeof(rows));
        int r = 0;
        for (int i = 0; rows[i]; i++)
            if (rows[i] >= '0' && rows[i] <= '9') r = r * 10 + (rows[i] - '0');
        if (r <= 0)
            r = 3;
        h = r * 18 + 5;
    } else {
        h = is_button ? 24 : 22;
    }
    if (h < 16)
        h = 16;
    if (h > forced_h && forced_h > 0)
        h = forced_h;

    Style f = *st;
    if (!f.has_bg) {
        f.bg = is_button ? 0xFFF1F4F8u : 0xFFFFFFFFu;
        f.has_bg = 1;
    }
    if (!f.has_border) {
        f.has_border = 1;
        f.bsides = 15;
        f.border = 0xFFC8D2E4u;
    }
    int bid = dom_add_block(&f, border_x, border_y, w, h, f.bg, f.border,
                            f.has_bg, f.has_border, f.bsides, f.radius,
                            st->pad_l, st->pad_r, 0);
    (void)bid;
    if (is_text) {
        int prev_fields = html_page.field_count;
        field_register(st, at, an, border_x, border_y, w, h);
        if (!lay_dry && html_page.field_count > prev_fields) {
            HtmlField *fl = &html_page.fields[html_page.field_count - 1];
            fl->node = (u32)idx;
            char live[72];
            if (dom_val_get((u32)idx, live, sizeof(live))) {
                int k = 0;
                while (live[k] && k < (int)sizeof(fl->value) - 1) {
                    fl->value[k] = live[k];
                    k++;
                }
                fl->value[k] = 0;
                fl->len = (u8)k;
            }
            char act[HTML_URL_MAX];
            act[0] = 0;
            if (dom_form_action(idx, act, sizeof(act))) {
                int k = 0;
                while (act[k] && k < HTML_URL_MAX - 1) {
                    fl->action[k] = act[k];
                    k++;
                }
                fl->action[k] = 0;
            }
        }
    } else if (is_button && !lay_dry) {
        char val[96];
        val[0] = 0;
        attr_get(at, an, "value", val, sizeof(val));
        if (!val[0]) {
            const char *dv = ci_has(type, tl, "reset") ? "Reset" : "Submit";
            int di = 0;
            while (dv[di] && di < (int)sizeof(val) - 1) {
                val[di] = dv[di];
                di++;
            }
            val[di] = 0;
        }
        Style ts = *st;
        if (!st->color || st->color == DEFAULT_INK)
            ts.color = DEFAULT_INK;
        ts.align = HTML_ALIGN_CENTER;
        ts.hide_text = 0;
        int prev_flow = flow_set;
        int py = cur_y, pg = pending_gap, ps = pending_space;
        int lr = line_runs, lw = line_w;
        int plo = line_open, pla = line_atom;
        flow_set = 1;
        flow_x0 = border_x + st->pad_l;
        flow_w = w - pads;
        flow_block = 0;
        cur_y = border_y;
        pending_gap = 0;
        pending_space = 0;
        line_open = 0;
        line_atom = 0;
        line_runs = 0;
        line_w = 0;
        lay_emit_text(&ts, val, (int)strlen(val));
        finish_line();
        cur_y = py; pending_gap = pg; pending_space = ps;
        line_runs = lr; line_w = lw; flow_set = prev_flow;
        line_open = plo; line_atom = pla;
    }
    res->w = w;
    res->h = h;
}

static void lay_draw_rule(int idx, const Style *st, int x, int y, int w,
                          int *out_h)
{
    int xx = x + (int)st->margin_l;
    int ww = w - (int)st->margin_l - (int)st->margin_r;
    if (ww < 1) ww = 1;
    if (!lay_dry && html_page.line_count < HTML_LINES_MAX) {
        HtmlLine *l = &html_page.lines[html_page.line_count++];
        int off = 0;
        if (st->center) off = (ww - (st->indent ? ww : w)) / 2;
        l->first = 0;
        l->count = 0;
        l->x = (u16)(xx + off);
        l->y = y;
        l->w = (u16)ww;
        l->h = 10;
        l->ascent = 0;
        l->block = 0;
        l->align = 0;
        l->rule = 1;
    }
    *out_h = 10 + st->margin_top + st->margin_bottom;
}

/* Lay out an element box.  The node's context is already on the ancestor
   stack and its computed style is active in css_vars. */
static void lay_box_style(int idx, const Style *st, int border_x, int border_y,
                          int avail_w, int forced_w, int forced_h, int flags,
                          LayoutRes *res)
{
    DomNode *n = &dom_nodes[idx];
    res->w = res->h = 0;
    int disp = dom_display(st, n->tag);
    if (disp == 1)
        return;

    if (str_eq(n->tag, "iframe")) {
        int iw, ih;
        dom_iframe_width_dims(idx, &iw, &ih);
        int exp = dom_explicit_outer_w(st);
        int w = forced_w > 0 ? forced_w : (exp ? exp : iw);
        if (w > avail_w && !forced_w)
            w = avail_w > 0 ? avail_w : w;
        int h;
        if (forced_h > 0)
            h = forced_h;
        else if (st->h)
            h = st->border_box ? (int)st->h : (int)st->h + st->pad_t + st->pad_b;
        else {
            h = ih * w / (iw ? iw : 1);
            if (h < 1) h = ih;
            if (h < 1) h = 1;
        }
        if (h < 1)
            h = 1;
        int x = border_x;
        if (!forced_w && st->align == HTML_ALIGN_CENTER)
            x += (avail_w - w) / 2;
        const char *at = dom_attr + n->attr_off;
        char src[HTML_URL_MAX];
        src[0] = 0;
        attr_get(at, (int)n->attr_len, "src", src, sizeof(src));
        if (!lay_dry && html_page.iframe_count < HTML_IFRAMES_MAX) {
            HtmlIframe *fi = &html_page.iframes[html_page.iframe_count++];
            fi->x = x;
            fi->y = border_y;
            fi->w = (u16)(w > 65535 ? 65535 : w);
            fi->h = (u16)(h > 65535 ? 65535 : h);
            fi->node = (u32)idx;
            fi->loaded = 0;
            fi->src[0] = 0;
            if (src[0]) {
                char dec[HTML_URL_MAX];
                attr_decode(src, (int)strlen(src), dec, sizeof(dec));
                int k = 0;
                while (dec[k] && k < HTML_URL_MAX - 1) {
                    fi->src[k] = dec[k];
                    k++;
                }
                fi->src[k] = 0;
            }
        }
        /* Draw a placeholder box for the frame. */
        if (!lay_dry && dom_has_box(st)) {
            int bid = dom_add_block(st, x, border_y, w, h, 0xF0F0F0u,
                                    st->border, 1, 1, 15, st->radius,
                                    st->pad_l, st->pad_r, 0);
            (void)bid;
        }
        res->w = w;
        res->h = h;
        dom_bx[idx] = x; dom_by[idx] = border_y;
        dom_bw[idx] = w; dom_bh[idx] = h;
        return;
    }
    if (str_eq(n->tag, "img")) {
        int iw, ih;
        dom_img_width_dims(idx, &iw, &ih);
        int exp = dom_explicit_outer_w(st);
        int w = forced_w > 0 ? forced_w : (exp ? exp : iw);
        if (w > avail_w && !forced_w)
            w = avail_w > 0 ? avail_w : w;
        int h;
        if (forced_h > 0)
            h = forced_h;
        else if (st->h)
            h = st->border_box ? (int)st->h : (int)st->h + st->pad_t + st->pad_b;
        else {
            h = iw > 0 ? ih * w / iw : ih;
            if (h < 1) h = 1;
        }
        int dx = 0, dy = 0;
        if (st->off_mask & 8) dx += st->off_left;
        else if (st->off_mask & 2) dx -= st->off_right;
        if (st->off_mask & 1) dy += st->off_top;
        else if (st->off_mask & 4) dy -= st->off_bottom;
        int x = border_x + dx;
        if (!forced_w && st->align == HTML_ALIGN_CENTER)
            x += (avail_w - w) / 2;
        const char *at = dom_attr + n->attr_off;
        char src[HTML_URL_MAX], alt[96];
        src[0] = alt[0] = 0;
        attr_get(at, (int)n->attr_len, "src", src, sizeof(src));
        attr_get(at, (int)n->attr_len, "alt", alt, sizeof(alt));
        const Img *im = 0;
        int ix = -1;
        if (src[0]) {
            char dec[HTML_URL_MAX], full[HTML_URL_MAX];
            attr_decode(src, (int)strlen(src), dec, sizeof(dec));
            if (!(dec[0] == 'd' && dec[1] == 'a' && dec[2] == 't' &&
                  dec[3] == 'a' && dec[4] == ':')) {
                res_join(g_base, dec, full, sizeof(full));
                ix = res_ensure_image(full);
                im = res_image_get(ix);
            }
        }
        if (im && im->w > 0 && im->h > 0) {
            if (!lay_dry && html_page.image_count < HTML_IMAGES_MAX) {
                HtmlImage *hi = &html_page.images[html_page.image_count++];
                hi->x = x;
                hi->y = border_y + dy;
                hi->w = (u16)(w > 65535 ? 65535 : w);
                hi->h = (u16)(h > 65535 ? 65535 : h);
                hi->img = (u16)ix;
                hi->fit = st->object_fit;
                hi->pos_x = st->object_pos_x;
                hi->pos_y = st->object_pos_y;
            }
        } else if (alt[0] && !lay_dry) {
            Style ts = *st;
            ts.align = HTML_ALIGN_LEFT;
            int pf = flow_set;
            flow_set = 1;
            flow_x0 = x;
            flow_w = w;
            flow_block = 0;
            cur_y = border_y + dy;
            pending_gap = 0;
            pending_space = 0;
            line_runs = 0;
            line_w = 0;
            lay_emit_text(&ts, alt, (int)strlen(alt));
            finish_line();
            flow_set = pf;
        }
        res->w = w;
        res->h = h;
        dom_bx[idx] = x; dom_by[idx] = border_y;
        dom_bw[idx] = w; dom_bh[idx] = h;
        return;
    }
    if (str_eq(n->tag, "input") || str_eq(n->tag, "textarea")) {
        lay_input(idx, st, border_x, border_y, avail_w, forced_w, forced_h, res);
        dom_bx[idx] = border_x; dom_by[idx] = border_y;
        dom_bw[idx] = res->w; dom_bh[idx] = res->h;
        return;
    }

    int border_w = forced_w;
    if (border_w <= 0) {
        int exp = dom_explicit_outer_w(st);
        if (exp && (flags & F_FLEX_ITEM)) {
            border_w = exp;
            if (border_w > avail_w && avail_w > 0)
                border_w = avail_w;
        } else if (disp == 4 || disp == 6 || disp == 8) {
            border_w = dom_intrinsic_width(idx, st, st, avail_w, 0);
            if (exp && exp < border_w)
                border_w = exp;
            if (border_w > avail_w && avail_w > 0)
                border_w = avail_w;
        } else {
            int off = 0;
            dom_block_metrics(st, avail_w, &off, &border_w);
            (void)off;
        }
        if (border_w < 1)
            border_w = 1;
    }
    int content_x = border_x + (int)st->pad_l;
    int content_y = border_y + (int)st->pad_t;
    int content_w = border_w - (int)st->pad_l - (int)st->pad_r;
    if (content_w < 1)
        content_w = 1;
    int bid = 0;
    if (dom_has_box(st)) {
        int bg_img = st->h ? st->bg_img : 0;
        bid = dom_add_block(st, border_x, border_y, border_w, 0, st->bg,
                            st->border, st->has_bg, st->has_border,
                            st->bsides, st->radius, st->pad_l, st->pad_r,
                            bg_img);
    }

    int content_h = 0;
    if (disp == 7) {
        lay_grid_content(idx, st, content_x, content_y, content_w, bid,
                         &content_h);
    } else if (disp == 5 || disp == 6) {
        lay_flex_content(idx, st, content_x, content_y, content_w, bid,
                         &content_h);
    } else {
        FlowCtx ctx;
        ctx.content_x = content_x;
        ctx.content_w = content_w;
        ctx.block_id = bid;
        ctx.cursor_y = content_y;
        flow_set = 1;
        flow_x0 = content_x;
        flow_w = content_w;
        flow_block = bid;
        cur_y = content_y;
        pending_gap = 0;
        pending_space = 0;
        line_open = 0;
        line_atom = 0;
        line_runs = 0;
        line_w = 0;
        if (str_eq(n->tag, "li"))
            lay_emit_li_marker(idx, st);
        lay_flow_children(idx, st, &ctx);
        if (line_open)
            finish_line();
        if (cur_y > ctx.cursor_y)
            ctx.cursor_y = cur_y;
        content_h = ctx.cursor_y - content_y;
        if (content_h < 0)
            content_h = 0;
    }

    if (st->aspect_ratio && !st->h && forced_h <= 0) {
        int cw = content_w > 0 ? content_w : border_w - (int)st->pad_l - (int)st->pad_r;
        if (cw < 1) cw = 1;
        int ah = cw * (int)st->aspect_ratio / 1000;
        if (ah > content_h)
            content_h = ah;
    }
    int vpad = st->border_box ? 0 : (int)st->pad_t + (int)st->pad_b;
    int h = content_h + (int)st->pad_t + (int)st->pad_b;
    int fixed_h = 0;
    if (st->h)
        fixed_h = st->border_box ? (int)st->h : (int)st->h + (int)st->pad_t + (int)st->pad_b;
    if (fixed_h > h)
        h = fixed_h;
    if (forced_h > h)
        h = forced_h;
    if (st->max_h) {
        int mh = st->border_box ? (int)st->max_h : (int)st->max_h + vpad;
        if (mh > 0 && h > mh)
            h = mh;
    }
    if (st->min_h) {
        int mh = st->border_box ? (int)st->min_h : (int)st->min_h + vpad;
        if (h < mh)
            h = mh;
    }
    if (h < 0)
        h = 0;
    if (bid > 0 && !lay_dry && html_page.blocks[bid - 1].y + html_page.blocks[bid - 1].h < border_y + h)
        html_page.blocks[bid - 1].h = border_y + h - html_page.blocks[bid - 1].y;
    res->w = border_w;
    res->h = h;
    dom_bx[idx] = border_x; dom_by[idx] = border_y;
    dom_bw[idx] = border_w; dom_bh[idx] = h;
}

static void lay_flow_flush(FlowCtx *ctx, int content_x, int content_w, int bid)
{
    if (line_open)
        finish_line();
    int y = cur_y > ctx->cursor_y ? cur_y : ctx->cursor_y;
    ctx->cursor_y = y;
    cur_y = y;
    pending_gap = 0;
    pending_space = 0;
    line_runs = 0;
    line_w = 0;
    flow_set = 1;
    flow_x0 = content_x;
    flow_w = content_w;
    flow_block = bid;
}

static void lay_emit_li_marker(int idx, const Style *st)
{
    int parent = dom_nodes[idx].parent;
    if (parent <= 0)
        return;
    const char *ptag = dom_nodes[parent].tag;
    int ordered = str_eq(ptag, "ol");
    int unordered = str_eq(ptag, "ul");
    if (!ordered && !unordered)
        return;
    int ordinal = 0;
    for (int c = dom_nodes[parent].first_child; c; c = dom_nodes[c].next_sibling) {
        if (dom_nodes[c].type != DOM_ELEM || !str_eq(dom_nodes[c].tag, "li"))
            continue;
        ordinal++;
        if (c == idx)
            break;
    }
    if (ordered) {
        char m[24];
        int n = 0;
        if (ordinal >= 100) m[n++] = (char)('0' + ordinal / 100);
        if (ordinal >= 10) m[n++] = (char)('0' + (ordinal / 10) % 10);
        m[n++] = (char)('0' + ordinal % 10);
        m[n++] = '.';
        m[n++] = ' ';
        m[n] = 0;
        lay_emit_text(st, m, n);
    } else {
        lay_emit_text(st, "* ", 2);
    }
}

static void lay_emit_li_marker(int idx, const Style *st);

/* Place an inline-block / inline-flex / replaced element on the current
   line, measuring it first so the line reserves the right height. */
static void lay_atomic(int c, const Style *parent_st, const Style *cst,
                       FlowCtx *ctx)
{
    int vm = css_var_count;
    dom_push_ctx(c, cst);
    int avail = ctx->content_w - (int)cst->margin_l - (int)cst->margin_r;
    if (avail < 1)
        avail = 1;
    int w = dom_explicit_width(cst);
    if (!w) {
        w = dom_intrinsic_width(c, parent_st, cst, avail, 0);
        if (w < 1)
            w = 1;
    }
    w = dom_clamp_w(cst, w);
    if (w > avail)
        w = avail;
    if (w > ctx->content_w)
        w = ctx->content_w;
    if (w < 1)
        w = 1;

    LayState sv;
    lay_save(&sv);
    int old_dry = lay_dry;
    lay_dry = 1;
    LayoutRes mr;
    lay_box_style(c, cst, 0, 0, ctx->content_w, w, 0, F_FLEX_ITEM, &mr);
    lay_dry = old_dry;
    lay_restore(&sv);

    if (!line_open)
        begin_line(cst);
    int space = 0;
    if (pending_space && line_w > 0)
        space = eff_font(parent_st) == HTML_FONT_TITLE ? 6 : 4;
    if (line_open && line_w > 0 && line_avail > 0 &&
        line_w + space + w > line_avail) {
        finish_line();
        begin_line(cst);
        space = 0;
    }
    pending_space = 0;
    int bx = line_x0 + line_w + space;
    int by = line_y;
    if (mr.h < line_h)
        by = line_y + (line_h - mr.h) / 2;
    line_w += space + w;
    if (mr.h > line_h)
        line_h = mr.h;
    line_atom = 1;
    line_open = 1;

    lay_save(&sv);
    LayoutRes lr;
    lay_box_style(c, cst, bx, by, ctx->content_w, w, 0, F_FLEX_ITEM, &lr);
    lay_restore(&sv);
    css_var_count = vm;
    dom_pop_ctx();
}

static void lay_flow_children(int idx, const Style *st, FlowCtx *ctx)
{
    for (int c = dom_nodes[idx].first_child; c; c = dom_nodes[c].next_sibling) {
        DomNode *cn = &dom_nodes[c];
        if (cn->type == DOM_TEXT) {
            if (!line_open)
                cur_y = ctx->cursor_y;
            lay_emit_text(st, dom_text + cn->text_off, (int)cn->text_len);
            continue;
        }
        if (cn->type != DOM_ELEM)
            continue;
        const char *tag = cn->tag;

        if (str_eq(tag, "br")) {
            if (line_open)
                finish_line();
            int y = cur_y > ctx->cursor_y ? cur_y : ctx->cursor_y;
            if (y <= ctx->cursor_y)
                y += html_font_height(eff_font(st));
            ctx->cursor_y = y;
            cur_y = y;
            pending_gap = 0;
            pending_space = 0;
            line_open = 0;
            line_atom = 0;
            line_runs = 0;
            line_w = 0;
            flow_set = 1;
            flow_x0 = ctx->content_x;
            flow_w = ctx->content_w;
            flow_block = ctx->block_id;
            continue;
        }

        int vm = css_var_count;
        Style cst;
        W_REF = ctx->content_w > 0 ? ctx->content_w : 1;
        dom_prep_style(c, st, ctx->content_w, &cst);
        int disp = dom_display(&cst, tag);
        if (disp == 1) {
            css_var_count = vm;
            continue;
        }

        if (str_eq(tag, "hr")) {
            lay_flow_flush(ctx, ctx->content_x, ctx->content_w, ctx->block_id);
            int y = ctx->cursor_y + cst.margin_top;
            int xx = ctx->content_x + (int)cst.indent + cst.margin_l;
            int ww = ctx->content_w - (int)cst.indent - cst.margin_l - cst.margin_r;
            if (ww < 1) ww = 1;
            if (!lay_dry && html_page.line_count < HTML_LINES_MAX) {
                HtmlLine *l = &html_page.lines[html_page.line_count++];
                l->first = 0;
                l->count = 0;
                l->x = (u16)(xx < 0 ? 0 : xx);
                l->w = (u16)(ww > 65535 ? 65535 : ww);
                l->y = y;
                l->h = 10;
                l->ascent = 0;
                l->block = 0;
                l->align = 0;
                l->rule = 1;
            }
            ctx->cursor_y = y + 10 + cst.margin_bottom;
            cur_y = ctx->cursor_y;
            pending_gap = 0;
            pending_space = 0;
            line_open = 0;
            line_atom = 0;
            line_runs = 0;
            line_w = 0;
            flow_set = 1;
            flow_x0 = ctx->content_x;
            flow_w = ctx->content_w;
            flow_block = ctx->block_id;
            css_var_count = vm;
            continue;
        }

        if (disp == 3) {
            if (!line_open)
                cur_y = ctx->cursor_y;
            dom_push_ctx(c, &cst);
            lay_flow_children(c, &cst, ctx);
            dom_pop_ctx();
            css_var_count = vm;
            continue;
        }

        if (disp == 4 || disp == 6 || disp == 8) {
            lay_atomic(c, st, &cst, ctx);
            css_var_count = vm;
            continue;
        }

        /* Block, flex or grid container. */
        lay_flow_flush(ctx, ctx->content_x, ctx->content_w, ctx->block_id);
        int dx = 0, dy = 0;
        if (cst.off_mask & 8) dx += cst.off_left;
        else if (cst.off_mask & 2) dx -= cst.off_right;
        if (cst.off_mask & 1) dy += cst.off_top;
        else if (cst.off_mask & 4) dy -= cst.off_bottom;
        int saved_cursor = ctx->cursor_y;
        int y = ctx->cursor_y + (int)cst.margin_top + dy;
        int off = 0, bw = 1;
        dom_block_metrics(&cst, ctx->content_w, &off, &bw);
        int x = ctx->content_x + off + dx;
        dom_push_ctx(c, &cst);
        LayoutRes lr;
        lay_box_style(c, &cst, x, y, ctx->content_w, bw, 0, F_BLOCK_FILL, &lr);
        dom_pop_ctx();
        css_var_count = vm;
        if (cst.abs) {
            ctx->cursor_y = saved_cursor;
            cur_y = saved_cursor;
        } else {
            ctx->cursor_y = y + lr.h + (int)cst.margin_bottom;
            cur_y = ctx->cursor_y;
        }
        pending_gap = 0;
        pending_space = 0;
        line_open = 0;
        line_atom = 0;
        line_runs = 0;
        line_w = 0;
        flow_set = 1;
        flow_x0 = ctx->content_x;
        flow_w = ctx->content_w;
        flow_block = ctx->block_id;
    }
}

/* ------------------------------------------------------------------------- */
/*  Flex layout                                                               */
/* ------------------------------------------------------------------------- */
#define FLEX_LEVELS     16
#define FLEX_MAX_ITEMS  64
#define FLEX_LINE_MAX   64

typedef struct {
    int node;
    int ml, mr, mt, mb;
    Style st;
    int main_size;
    int cross_size;
    int outer_main;
    int forced_w, forced_h;
    int x, y;
    u8  is_text;
    u8  align;      /* 0 stretch, 1 start, 2 center, 3 end */
    u8  placed;
} FlexItem;

typedef struct { int start, count, cross, used; } FlexLine;

static FlexItem flex_pool[FLEX_LEVELS][FLEX_MAX_ITEMS];
static FlexLine flex_lines[FLEX_LEVELS][FLEX_LINE_MAX];
static int flex_level;

static int dom_text_has_content(int node)
{
    DomNode *n = &dom_nodes[node];
    const char *t = dom_text + n->text_off;
    for (int i = 0; i < (int)n->text_len; i++)
        if (!is_space(t[i]))
            return 1;
    return 0;
}

static int flex_item_intrinsic_w(FlexItem *it, const Style *parent_st, int cw)
{
    if (it->is_text) {
        DomNode *tn = &dom_nodes[it->node];
        return dom_text_width_n(&it->st, dom_text + tn->text_off,
                                (int)tn->text_len);
    }
    int vm = css_var_count;
    Style cst;
    dom_prep_style(it->node, parent_st, cw, &cst);
    dom_push_ctx(it->node, &cst);
    int w = dom_intrinsic_width(it->node, parent_st, &cst, cw, 0);
    dom_pop_ctx();
    css_var_count = vm;
    return w;
}

static void flex_item_measure(FlexItem *it, const Style *parent_st, int cw,
                              int forced_w, int *out_h)
{
    LayState sv;
    lay_save(&sv);
    int old_dry = lay_dry;
    lay_dry = 1;
    int h = 0;
    if (it->is_text) {
        Style ts = it->st;
        DomNode *tn = &dom_nodes[it->node];
        flow_set = 1;
        flow_x0 = 0;
        flow_w = forced_w > 0 ? forced_w : it->main_size;
        if (flow_w < 1) flow_w = 1;
        flow_block = 0;
        cur_y = 0;
        pending_gap = 0;
        pending_space = 0;
        line_open = 0;
        line_runs = 0;
        line_w = 0;
        line_atom = 0;
        lay_emit_text(&ts, dom_text + tn->text_off, (int)tn->text_len);
        if (line_open)
            finish_line();
        h = cur_y;
    } else {
        int vm = css_var_count;
        Style cst;
        dom_prep_style(it->node, parent_st, cw, &cst);
        dom_push_ctx(it->node, &cst);
        LayoutRes r;
        lay_box_style(it->node, &cst, 0, 0, cw, forced_w, 0, F_FLEX_ITEM, &r);
        dom_pop_ctx();
        css_var_count = vm;
        h = r.h;
    }
    lay_dry = old_dry;
    lay_restore(&sv);
    if (h < 0)
        h = 0;
    *out_h = h;
}

static void flex_layout_item(FlexItem *it, const Style *parent_st, int cw,
                             int bid)
{
    LayState sv;
    lay_save(&sv);
    if (it->is_text) {
        Style ts = it->st;
        DomNode *tn = &dom_nodes[it->node];
        flow_set = 1;
        flow_x0 = it->x;
        flow_w = it->forced_w > 0 ? it->forced_w : it->main_size;
        if (flow_w < 1) flow_w = 1;
        flow_block = bid;
        cur_y = it->y;
        pending_gap = 0;
        pending_space = 0;
        line_open = 0;
        line_runs = 0;
        line_w = 0;
        line_atom = 0;
        lay_emit_text(&ts, dom_text + tn->text_off, (int)tn->text_len);
        if (line_open)
            finish_line();
    } else {
        int vm = css_var_count;
        Style cst;
        dom_prep_style(it->node, parent_st, cw, &cst);
        dom_push_ctx(it->node, &cst);
        LayoutRes r;
        lay_box_style(it->node, &cst, it->x, it->y, cw, it->forced_w,
                      it->forced_h, F_FLEX_ITEM, &r);
        dom_pop_ctx();
        css_var_count = vm;
    }
    lay_restore(&sv);
}

static int lay_flex_content(int idx, const Style *st, int cx, int cy, int cw,
                            int bid, int *out_h)
{
    *out_h = 0;
    if (flex_level >= FLEX_LEVELS)
        return 0;
    int lvl = flex_level++;
    FlexItem *items = flex_pool[lvl];
    FlexLine *lines = flex_lines[lvl];
    int n = 0;

    for (int c = dom_nodes[idx].first_child; c; c = dom_nodes[c].next_sibling) {
        DomNode *cn = &dom_nodes[c];
        if (cn->type == DOM_TEXT) {
            if (!dom_text_has_content(c))
                continue;
            if (n >= FLEX_MAX_ITEMS)
                continue;
            FlexItem *it = &items[n++];
            memset(it, 0, sizeof(*it));
            it->node = c;
            it->is_text = 1;
            it->st = *st;
            it->st.margin_l = it->st.margin_r = 0;
            it->st.margin_top = it->st.margin_bottom = 0;
            it->st.pad_l = it->st.pad_r = it->st.pad_t = it->st.pad_b = 0;
            it->st.w = it->st.h = 0;
            it->st.min_w = it->st.max_w = 0;
            it->st.min_h = it->st.max_h = 0;
            it->st.has_bg = 0;
            it->st.has_border = 0;
            it->st.grow_f = 0;
            it->st.shrink_f = 256;
            it->st.basis_set = 0;
            it->st.basis = 0;
            it->st.align_self = 0;
            it->st.order = 0;
            it->st.display = 3;
            it->st.hidden = 0;
            it->st.iblock = 0;
            it->st.bg_img = 0;
            it->st.grad_n = 0;
            it->st.radius = 0;
            continue;
        }
        if (cn->type != DOM_ELEM)
            continue;
        int vm = css_var_count;
        Style cst;
        dom_prep_style(c, st, cw, &cst);
        css_var_count = vm;
        if (dom_display(&cst, cn->tag) == 1)
            continue;
        if (n >= FLEX_MAX_ITEMS)
            continue;
        FlexItem *it = &items[n++];
        memset(it, 0, sizeof(*it));
        it->node = c;
        it->is_text = 0;
        it->st = cst;
    }
    if (n == 0) {
        flex_level--;
        return 0;
    }

    int ord[FLEX_MAX_ITEMS];
    for (int i = 0; i < n; i++)
        ord[i] = i;
    for (int i = 1; i < n; i++) {
        int v = ord[i];
        int j = i;
        while (j > 0 && items[ord[j - 1]].st.order > items[v].st.order) {
            ord[j] = ord[j - 1];
            j--;
        }
        ord[j] = v;
    }

    int column = (st->flex_dir == 1 || st->flex_dir == 3);
    int reverse = (st->flex_dir == 2 || st->flex_dir == 3);
    int gap_main = column ? st->gap_row : st->gap_col;
    int gap_cross = column ? st->gap_col : st->gap_row;
    int pads_h = (int)st->pad_t + (int)st->pad_b;
    int container_h_inner = 0;
    if (st->h)
        container_h_inner = st->border_box ? (int)st->h - pads_h : (int)st->h;
    else if (st->min_h)
        container_h_inner = st->border_box ? (int)st->min_h - pads_h
                                          : (int)st->min_h;
    if (container_h_inner < 0)
        container_h_inner = 0;

    for (int ii = 0; ii < n; ii++) {
        FlexItem *it = &items[ii];
        Style *cst = &it->st;
        it->ml = cst->margin_l;
        it->mr = cst->margin_r;
        it->mt = cst->margin_top;
        it->mb = cst->margin_bottom;
        if (cst->align_self) {
            switch (cst->align_self) {
            case 1: it->align = 1; break;
            case 2: it->align = 2; break;
            case 3: it->align = 3; break;
            default: it->align = 0; break;
            }
        } else {
            switch (st->align_items) {
            case 1: it->align = 1; break;
            case 2: it->align = 2; break;
            case 3: it->align = 3; break;
            default: it->align = 0; break;
            }
        }
        int pads_w = (int)cst->pad_l + (int)cst->pad_r;
        if (column) {
            int avail_cross = cw - it->ml - it->mr;
            if (avail_cross < 1)
                avail_cross = 1;
            int w = dom_explicit_width(cst);
            if (!w) {
                if (it->align == 0) {
                    w = avail_cross;
                } else {
                    w = flex_item_intrinsic_w(it, st, cw);
                    if (w > avail_cross)
                        w = avail_cross;
                }
            }
            w = dom_clamp_w(cst, w);
            if (w > avail_cross)
                w = avail_cross;
            if (w < 1)
                w = 1;
            it->cross_size = w;
            it->forced_w = w;
            int h = 0;
            if (cst->basis_set)
                h = (int)cst->basis + (cst->border_box ? 0 : pads_h);
            else if (cst->h)
                h = dom_explicit_height(cst);
            else
                flex_item_measure(it, st, cw, w, &h);
            h = dom_clamp_h(cst, h);
            if (h < 0)
                h = 0;
            it->main_size = h;
            it->outer_main = h + it->mt + it->mb;
        } else {
            int w = 0;
            if (cst->basis_set)
                w = (int)cst->basis + (cst->border_box ? 0 : pads_w);
            else {
                int ew = dom_explicit_width(cst);
                if (ew)
                    w = ew;
                else
                    w = flex_item_intrinsic_w(it, st, cw);
            }
            w = dom_clamp_w(cst, w);
            if (w < 1)
                w = 1;
            it->main_size = w;
            it->forced_w = w;
            it->forced_h = 0;
            it->outer_main = w + it->ml + it->mr;
        }
    }

    int nl = 0;
    if (!column && st->wrap) {
        int p = 0;
        while (p < n && nl < FLEX_LINE_MAX) {
            int start = p;
            int sum = 0, cnt = 0;
            while (p < n) {
                int outer = items[ord[p]].outer_main;
                int add = (cnt ? gap_main : 0) + outer;
                if (cnt > 0 && sum + add > cw)
                    break;
                sum += add;
                cnt++;
                p++;
            }
            lines[nl].start = start;
            lines[nl].count = cnt;
            lines[nl].used = sum;
            lines[nl].cross = 0;
            nl++;
        }
    } else {
        lines[0].start = 0;
        lines[0].count = n;
        lines[0].used = 0;
        lines[0].cross = 0;
        nl = 1;
    }

    for (int l = 0; l < nl; l++) {
        int start = lines[l].start;
        int cnt = lines[l].count;
        int line_avail = column ? container_h_inner : cw;
        int used = gap_main * (cnt > 1 ? cnt - 1 : 0);
        for (int k = 0; k < cnt; k++)
            used += items[ord[start + k]].outer_main;
        if (column && line_avail == 0)
            line_avail = used;
        int free_space = line_avail - used;
        if (free_space > 0) {
            long long total_grow = 0;
            for (int k = 0; k < cnt; k++)
                total_grow += items[ord[start + k]].st.grow_f;
            if (total_grow > 0) {
                int remain = free_space;
                int last = -1;
                for (int k = 0; k < cnt; k++) {
                    FlexItem *it = &items[ord[start + k]];
                    if (!it->st.grow_f)
                        continue;
                    int add = (int)((long long)free_space * it->st.grow_f /
                                    total_grow);
                    it->main_size += add;
                    remain -= add;
                    last = ord[start + k];
                }
                if (last >= 0 && remain > 0)
                    items[last].main_size += remain;
            }
        } else if (free_space < 0 && (column ? container_h_inner > 0 : 1)) {
            long long total_shrink = 0;
            for (int k = 0; k < cnt; k++) {
                FlexItem *it = &items[ord[start + k]];
                if (!it->st.shrink_f || it->main_size <= 0)
                    continue;
                total_shrink += (long long)it->st.shrink_f * it->main_size;
            }
            if (total_shrink > 0) {
                int need = -free_space;
                for (int k = 0; k < cnt; k++) {
                    FlexItem *it = &items[ord[start + k]];
                    if (!it->st.shrink_f || it->main_size <= 0)
                        continue;
                    long long wgt = (long long)it->st.shrink_f * it->main_size;
                    int cut = (int)((long long)need * wgt / total_shrink);
                    int ns = it->main_size - cut;
                    if (ns < 1)
                        ns = 1;
                    it->main_size = ns;
                }
            }
        }
        used = gap_main * (cnt > 1 ? cnt - 1 : 0);
        for (int k = 0; k < cnt; k++) {
            FlexItem *it = &items[ord[start + k]];
            Style *cst = &it->st;
            if (column) {
                int nh = dom_clamp_h(cst, it->main_size);
                if (nh < 0)
                    nh = 0;
                it->main_size = nh;
                it->outer_main = nh + it->mt + it->mb;
            } else {
                int nw = dom_clamp_w(cst, it->main_size);
                if (nw < 1)
                    nw = 1;
                it->main_size = nw;
                it->forced_w = nw;
                it->outer_main = nw + it->ml + it->mr;
            }
            used += it->outer_main;
        }
        lines[l].used = used;
    }

    if (!column) {
        for (int ii = 0; ii < n; ii++) {
            FlexItem *it = &items[ii];
            int h = 0;
            flex_item_measure(it, st, cw, it->main_size, &h);
            it->cross_size = h;
        }
        for (int l = 0; l < nl; l++) {
            int start = lines[l].start;
            int cnt = lines[l].count;
            int mc = 0;
            for (int k = 0; k < cnt; k++) {
                FlexItem *it = &items[ord[start + k]];
                int oc = it->cross_size + it->mt + it->mb;
                if (oc > mc)
                    mc = oc;
            }
            lines[l].cross = mc;
        }
        int total_cross = gap_cross * (nl > 1 ? nl - 1 : 0);
        for (int l = 0; l < nl; l++)
            total_cross += lines[l].cross;
        if (container_h_inner > total_cross && nl > 0) {
            int extra = container_h_inner - total_cross;
            if (nl == 1) {
                lines[0].cross += extra;
            } else {
                for (int l = 0; l < nl; l++)
                    lines[l].cross += extra / nl;
                lines[nl - 1].cross += extra % nl;
            }
        }
    }

    int y_cursor = cy;
    for (int l = 0; l < nl; l++) {
        int start = lines[l].start;
        int cnt = lines[l].count;
        int main_start = column ? cy : cx;
        int line_avail = column ? (container_h_inner > 0 ? container_h_inner
                                                         : lines[l].used)
                                : cw;
        if (line_avail < lines[l].used && column)
            line_avail = lines[l].used;
        int used = lines[l].used;
        int leftover = line_avail - used;
        if (leftover < 0)
            leftover = 0;
        int off = 0, extra = 0;
        switch (st->justify) {
        case 1: off = leftover / 2; break;
        case 2: off = leftover; break;
        case 3:
            if (cnt > 1)
                extra = leftover / (cnt - 1);
            break;
        case 4:
            if (cnt > 0) {
                extra = leftover / cnt;
                off = extra / 2;
            }
            break;
        case 5:
            if (cnt > 0) {
                extra = leftover / (cnt + 1);
                off = extra;
            }
            break;
        default: break;
        }
        int cursor = reverse ? (main_start + line_avail - off)
                             : (main_start + off);
        for (int ki = 0; ki < cnt; ki++) {
            FlexItem *it = &items[ord[start + ki]];
            if (!reverse) {
                if (column) {
                    it->y = cursor + it->mt;
                    cursor += it->outer_main + gap_main + extra;
                } else {
                    it->x = cursor + it->ml;
                    cursor += it->outer_main + gap_main + extra;
                }
            } else {
                cursor -= it->outer_main;
                if (column) {
                    it->y = cursor + it->mt;
                    cursor -= gap_main + extra;
                } else {
                    it->x = cursor + it->ml;
                    cursor -= gap_main + extra;
                }
            }
            it->placed = 1;
        }
        if (!column) {
            int line_cross = lines[l].cross;
            for (int k = 0; k < cnt; k++) {
                FlexItem *it = &items[ord[start + k]];
                int h = it->cross_size;
                int fh = 0;
                int stretch = (it->align == 0 && it->st.h == 0);
                if (stretch) {
                    fh = line_cross - it->mt - it->mb;
                    if (fh < h)
                        fh = h;
                    if (fh < 0)
                        fh = 0;
                }
                int use_h = fh > 0 ? fh : h;
                int outer_h = use_h + it->mt + it->mb;
                int oc = 0;
                if (it->align == 2)
                    oc = (line_cross - outer_h) / 2;
                else if (it->align == 3)
                    oc = line_cross - outer_h;
                if (oc < 0)
                    oc = 0;
                it->y = y_cursor + it->mt + oc;
                it->forced_h = fh;
                it->forced_w = it->main_size;
            }
            y_cursor += line_cross + gap_cross;
        } else {
            for (int k = 0; k < cnt; k++) {
                FlexItem *it = &items[ord[start + k]];
                int w = it->cross_size;
                int outer_w = w + it->ml + it->mr;
                int oc = 0;
                if (it->align == 2)
                    oc = (cw - outer_w) / 2;
                else if (it->align == 3)
                    oc = cw - outer_w;
                if (oc < 0)
                    oc = 0;
                it->x = cx + it->ml + oc;
                it->forced_w = w;
                it->forced_h = it->main_size;
            }
        }
    }

    for (int k = 0; k < n; k++) {
        FlexItem *it = &items[ord[k]];
        if (it->placed)
            flex_layout_item(it, st, cw, bid);
    }

    int content_h = 0;
    if (column) {
        content_h = lines[0].used;
        if (container_h_inner > content_h)
            content_h = container_h_inner;
    } else {
        for (int l = 0; l < nl; l++)
            content_h += lines[l].cross + (l ? gap_cross : 0);
        if (container_h_inner > content_h)
            content_h = container_h_inner;
    }
    *out_h = content_h;
    flex_level--;
    return 0;
}


/* ------------------------------------------------------------------------- */
/*  Grid layout (bounded approximation: explicit columns, spans, gaps)        */
/* ------------------------------------------------------------------------- */
#define GRID_LEVELS     8
#define GRID_MAX_ITEMS  64
#define GRID_MAX_COLS   16
#define GRID_MAX_ROWS   64

typedef struct {
    int node;
    int col, row, span;
    int cell_w;
    int ml, mr, mt, mb;
    int width, height, forced_h;
    int x, y;
    Style st;
    u8  is_text;
    u8  align;
} GridItem;

static GridItem grid_pool[GRID_LEVELS][GRID_MAX_ITEMS];
static int grid_level;

static int lay_grid_content(int idx, const Style *st, int cx, int cy, int cw,
                            int bid, int *out_h)
{
    *out_h = 0;
    if (grid_level >= GRID_LEVELS)
        return 0;
    int lvl = grid_level++;
    GridItem *items = grid_pool[lvl];
    int n = 0;
    int cols = 1;
    int colw[GRID_MAX_COLS];
    for (int i = 0; i < GRID_MAX_COLS; i++)
        colw[i] = 0;
    int gap_c = (int)st->gap_col;
    int gap_r = (int)st->gap_row;

    if (st->grid_cols == 255 && st->grid_minw) {
        int minw = (int)st->grid_minw;
        cols = (cw + gap_c) / (minw + gap_c);
        if (cols < 1) cols = 1;
        if (cols > GRID_MAX_COLS) cols = GRID_MAX_COLS;
        int remain = cw - gap_c * (cols - 1);
        if (remain < cols) remain = cols;
        int base = remain / cols;
        for (int i = 0; i < cols; i++)
            colw[i] = base;
        colw[cols - 1] += remain - base * cols;
    } else if (st->grid_n > 0) {
        cols = st->grid_n;
        if (cols > GRID_MAX_COLS) cols = GRID_MAX_COLS;
        int fixed = 0, fr = 0;
        for (int i = 0; i < cols; i++) {
            u16 t = st->grid_track[i];
            if (t & 0x8000u) {
                int px = (int)(t & 0x7fffu);
                colw[i] = px;
                fixed += px;
            } else {
                int w = t ? (int)t : 256;
                colw[i] = -w; /* mark as weight until distributed */
                fr += w;
            }
        }
        int remain = cw - gap_c * (cols - 1) - fixed;
        if (remain < 0) remain = 0;
        if (fr > 0) {
            int used = 0;
            int last = -1;
            for (int i = 0; i < cols; i++) {
                if (colw[i] < 0) {
                    int share = (int)((long long)remain * (-colw[i]) / fr);
                    colw[i] = share < 1 ? 1 : share;
                    used += colw[i];
                    last = i;
                }
            }
            if (last >= 0) {
                int extra = remain - used;
                if (extra > 0)
                    colw[last] += extra;
                /* If tracks overflow, shrink fractions gently. */
                int total = gap_c * (cols - 1);
                for (int i = 0; i < cols; i++)
                    total += colw[i];
                if (total > cw && cw > 0) {
                    for (int i = 0; i < cols; i++) {
                        if (!(st->grid_track[i] & 0x8000u) && colw[i] > 1) {
                            int nw = colw[i] * cw / total;
                            if (nw < 1) nw = 1;
                            colw[i] = nw;
                        }
                    }
                }
            }
        }
    } else if (st->grid_cols > 0) {
        cols = st->grid_cols;
        if (cols > GRID_MAX_COLS) cols = GRID_MAX_COLS;
        int remain = cw - gap_c * (cols - 1);
        if (remain < cols) remain = cols;
        int base = remain / cols;
        for (int i = 0; i < cols; i++)
            colw[i] = base;
        colw[cols - 1] += remain - base * cols;
    } else {
        cols = 1;
        colw[0] = cw > 0 ? cw : 1;
    }

    for (int c = dom_nodes[idx].first_child; c; c = dom_nodes[c].next_sibling) {
        DomNode *cn = &dom_nodes[c];
        if (cn->type == DOM_TEXT) {
            if (!dom_text_has_content(c))
                continue;
            if (n >= GRID_MAX_ITEMS)
                continue;
            GridItem *it = &items[n++];
            memset(it, 0, sizeof(*it));
            it->node = c;
            it->is_text = 1;
            it->st = *st;
            it->st.margin_l = it->st.margin_r = 0;
            it->st.margin_top = it->st.margin_bottom = 0;
            it->st.pad_l = it->st.pad_r = it->st.pad_t = it->st.pad_b = 0;
            it->st.w = it->st.h = 0;
            it->st.min_w = it->st.max_w = 0;
            it->st.min_h = it->st.max_h = 0;
            it->st.has_bg = 0;
            it->st.has_border = 0;
            it->st.bg_img = 0;
            it->st.grad_n = 0;
            it->st.radius = 0;
            it->st.display = 3;
            it->st.hidden = 0;
            it->st.iblock = 0;
            it->st.grid_span = 0;
            it->st.align_self = 0;
            continue;
        }
        if (cn->type != DOM_ELEM)
            continue;
        if (n >= GRID_MAX_ITEMS)
            continue;
        int vm = css_var_count;
        Style cst;
        dom_prep_style(c, st, cw, &cst);
        css_var_count = vm;
        if (dom_display(&cst, cn->tag) == 1)
            continue;
        GridItem *it = &items[n++];
        memset(it, 0, sizeof(*it));
        it->node = c;
        it->is_text = 0;
        it->st = cst;
    }
    if (n == 0) {
        grid_level--;
        return 0;
    }

    int cur_col = 0, cur_row = 0;
    int max_row = 0;
    for (int i = 0; i < n; i++) {
        GridItem *it = &items[i];
        Style *cst = &it->st;
        int span = cst->grid_span ? cols : 1;
        if (span > cols) span = cols;
        if (span < 1) span = 1;
        if (span == cols && cur_col != 0) {
            cur_row++;
            cur_col = 0;
        }
        if (cur_col + span > cols) {
            cur_row++;
            cur_col = 0;
        }
        it->col = cur_col;
        it->row = cur_row;
        it->span = span;
        cur_col += span;
        if (cur_col >= cols) {
            cur_col = 0;
            cur_row++;
        }
        if (it->row > GRID_MAX_ROWS - 1)
            it->row = GRID_MAX_ROWS - 1;
        if (it->row + 1 > max_row)
            max_row = it->row + 1;
        it->ml = cst->margin_l;
        it->mr = cst->margin_r;
        it->mt = cst->margin_top;
        it->mb = cst->margin_bottom;
        int cell_w = 0;
        for (int k = 0; k < span && it->col + k < cols; k++) {
            cell_w += colw[it->col + k];
            if (k > 0) cell_w += gap_c;
        }
        if (cell_w < 1) cell_w = 1;
        it->cell_w = cell_w;
        int inner = cell_w - it->ml - it->mr;
        if (inner < 1) inner = 1;
        int w = 0;
        if (it->is_text)
            w = inner;
        else {
            int exp = dom_explicit_outer_w(cst);
            if (exp > 0 && exp < inner)
                w = exp;
            else
                w = inner;
        }
        if (w < 1) w = 1;
        it->width = w;
        it->align = 2;
        if (cst->align_self == 1) it->align = 1;
        else if (cst->align_self == 2) it->align = 2;
        else if (cst->align_self == 3) it->align = 3;
        else if (cst->align_self == 4) it->align = 0;
        else if (st->align_items == 1) it->align = 1;
        else if (st->align_items == 2) it->align = 2;
        else if (st->align_items == 3) it->align = 3;
        else it->align = 0;
    }

    /* Measure items at their column width. */
    int row_h[GRID_MAX_ROWS];
    for (int i = 0; i < GRID_MAX_ROWS; i++)
        row_h[i] = 0;
    for (int i = 0; i < n; i++) {
        GridItem *it = &items[i];
        LayState sv;
        lay_save(&sv);
        int old_dry = lay_dry;
        lay_dry = 1;
        int h = 0;
        if (it->is_text) {
            DomNode *tn = &dom_nodes[it->node];
            flow_set = 1;
            flow_x0 = 0;
            flow_w = it->width;
            if (flow_w < 1) flow_w = 1;
            flow_block = 0;
            cur_y = 0;
            pending_gap = 0;
            pending_space = 0;
            line_open = 0;
            line_atom = 0;
            line_runs = 0;
            line_w = 0;
            Style ts = it->st;
            lay_emit_text(&ts, dom_text + tn->text_off, (int)tn->text_len);
            if (line_open)
                finish_line();
            h = cur_y;
        } else {
            int vm = css_var_count;
            Style cst;
            dom_prep_style(it->node, st, cw, &cst);
            dom_push_ctx(it->node, &cst);
            LayoutRes r;
            lay_box_style(it->node, &cst, 0, 0, cw, it->width, 0,
                          F_FLEX_ITEM, &r);
            dom_pop_ctx();
            css_var_count = vm;
            h = r.h;
        }
        lay_dry = old_dry;
        lay_restore(&sv);
        if (h < 0) h = 0;
        it->height = h;
        int outer = h + it->mt + it->mb;
        if (it->row < GRID_MAX_ROWS && outer > row_h[it->row])
            row_h[it->row] = outer;
    }

    int row_y[GRID_MAX_ROWS];
    int total_h = 0;
    for (int r = 0; r < max_row && r < GRID_MAX_ROWS; r++) {
        row_y[r] = cy + total_h;
        total_h += row_h[r] + (r + 1 < max_row ? gap_r : 0);
    }

    for (int i = 0; i < n; i++) {
        GridItem *it = &items[i];
        int cell_x = cx;
        for (int k = 0; k < it->col && k < GRID_MAX_COLS; k++)
            cell_x += colw[k] + gap_c;
        int rh = it->row < GRID_MAX_ROWS ? row_h[it->row] : it->height;
        int x = cell_x + it->ml;
        int span_inner = it->cell_w - it->ml - it->mr;
        if (it->width < span_inner) {
            if (it->align == 2)
                x += (span_inner - it->width) / 2;
            else if (it->align == 3)
                x += span_inner - it->width;
        }
        int y = (it->row < GRID_MAX_ROWS ? row_y[it->row] : cy) + it->mt;
        int forced_h = 0;
        if (it->align == 0 && !it->st.h) {
            forced_h = rh - it->mt - it->mb;
            if (forced_h < it->height)
                forced_h = it->height;
            if (forced_h < 0)
                forced_h = 0;
        } else if (it->align == 2) {
            int extra = rh - it->mt - it->mb - it->height;
            if (extra > 0)
                y += extra / 2;
        } else if (it->align == 3) {
            int extra = rh - it->mt - it->mb - it->height;
            if (extra > 0)
                y += extra;
        }
        it->x = x;
        it->y = y;
        it->forced_h = forced_h;

        LayState sv;
        lay_save(&sv);
        if (it->is_text) {
            DomNode *tn = &dom_nodes[it->node];
            flow_set = 1;
            flow_x0 = x;
            flow_w = it->width;
            if (flow_w < 1) flow_w = 1;
            flow_block = bid;
            cur_y = y;
            pending_gap = 0;
            pending_space = 0;
            line_open = 0;
            line_atom = 0;
            line_runs = 0;
            line_w = 0;
            Style ts = it->st;
            lay_emit_text(&ts, dom_text + tn->text_off, (int)tn->text_len);
            if (line_open)
                finish_line();
        } else {
            int vm = css_var_count;
            Style cst;
            dom_prep_style(it->node, st, cw, &cst);
            dom_push_ctx(it->node, &cst);
            LayoutRes r;
            lay_box_style(it->node, &cst, x, y, cw, it->width, forced_h,
                          F_FLEX_ITEM, &r);
            dom_pop_ctx();
            css_var_count = vm;
        }
        lay_restore(&sv);
    }

    *out_h = total_h;
    grid_level--;
    return 0;
}

static void dom_layout(int width)
{
    sp = 0;
    css_var_count = 0;
    flex_level = 0;
    g_src = dom_attr;
    memset(html_page.links, 0, sizeof(html_page.links));
    memset(dom_link, 0, sizeof(dom_link));
    memset(dom_var_mark, 0, sizeof(dom_var_mark));
    Style base;
    style_base(&base);
    memset(&stack[0], 0, sizeof(stack[0]));
    stack[0].name[0] = 'b'; stack[0].name[1] = 'o'; stack[0].name[2] = 'd';
    stack[0].name[3] = 'y'; stack[0].name[4] = 0;
    stack[0].st = base;
    stack[0].w_ref = width;
    stack[0].var_mark = 0;
    stack[0].attr_off = -1;
    stack[0].attr_len = 0;
    sp = 1;

    FlowCtx ctx;
    ctx.content_x = 0;
    ctx.content_w = width;
    ctx.block_id = 0;
    ctx.cursor_y = 0;
    flow_set = 1;
    flow_x0 = 0;
    flow_w = width;
    flow_block = 0;
    cur_y = 0;
    pending_gap = 0;
    pending_space = 0;
    line_open = 0;
    line_atom = 0;
    line_runs = 0;
    line_w = 0;
    line_h = 0;
    line_ascent = 0;
    W_REF = width;
    dom_depth = 1;
    dom_open[0] = 0;
    lay_flow_children(0, &base, &ctx);
    if (line_open)
        finish_line();
    if (cur_y > ctx.cursor_y)
        ctx.cursor_y = cur_y;
    ensure_gap();
    if (cur_y > ctx.cursor_y)
        ctx.cursor_y = cur_y;
    html_page.height = ctx.cursor_y;
    sp = 0;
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

    dom_build(src, len);
    dom_layout(width);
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

/* ========================================================================= */
/*  Stage 3: live DOM API for the JavaScript engine                          */
/* ========================================================================= */

static void dom_mark_dirty(void)
{
    dom_dirty = 1;
}

int html_dom_dirty(void) { return dom_dirty; }
void html_dom_clear_dirty(void) { dom_dirty = 0; }

int html_dom_count(void) { return dom_count; }

int html_dom_type(int node)
{
    if (node < 0 || node >= dom_count)
        return -1;
    return (int)dom_nodes[node].type;
}

int html_dom_parent(int node)
{
    if (node <= 0 || node >= dom_count)
        return -1;
    u16 p = dom_nodes[node].parent;
    return p == DOM_NO_PARENT ? -1 : (int)p;
}

int html_dom_first_child(int node)
{
    if (node < 0 || node >= dom_count)
        return -1;
    int c = dom_nodes[node].first_child;
    return c ? c : -1;
}

int html_dom_last_child(int node)
{
    if (node < 0 || node >= dom_count)
        return -1;
    int c = dom_nodes[node].last_child;
    return c ? c : -1;
}

int html_dom_next(int node)
{
    if (node < 0 || node >= dom_count)
        return -1;
    int c = dom_nodes[node].next_sibling;
    return c ? c : -1;
}

int html_dom_prev(int node)
{
    if (node < 0 || node >= dom_count)
        return -1;
    int c = dom_nodes[node].prev_sibling;
    return c ? c : -1;
}

const char *html_dom_tag(int node)
{
    if (node < 0 || node >= dom_count || dom_nodes[node].type != DOM_ELEM)
        return "";
    return dom_nodes[node].tag;
}

int html_dom_child_count(int node)
{
    if (node < 0 || node >= dom_count)
        return 0;
    int n = 0;
    for (int c = dom_nodes[node].first_child; c; c = dom_nodes[c].next_sibling)
        n++;
    return n;
}

int html_dom_elem_children(int node, int *out, int max)
{
    if (node < 0 || node >= dom_count)
        return 0;
    int n = 0;
    for (int c = dom_nodes[node].first_child; c; c = dom_nodes[c].next_sibling) {
        if (dom_nodes[c].type != DOM_ELEM)
            continue;
        if (out && n < max)
            out[n] = c;
        n++;
    }
    return n;
}

int html_dom_text(int node, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count || dom_nodes[node].type != DOM_TEXT)
        return 0;
    DomNode *n = &dom_nodes[node];
    int len = (int)n->text_len;
    if (len > max - 1)
        len = max - 1;
    for (int i = 0; i < len; i++)
        out[i] = dom_text[n->text_off + (u32)i];
    out[len] = 0;
    return len;
}

static int dom_all_text_rec(int node, char *out, int n, int max, int depth)
{
    if (depth > 128 || n >= max)
        return n;
    if (node >= dom_count)
        return n;
    DomNode *nd = &dom_nodes[node];
    if (nd->type == DOM_TEXT) {
        for (u32 i = 0; i < nd->text_len && n < max; i++)
            out[n++] = dom_text[nd->text_off + i];
        return n;
    }
    for (int c = nd->first_child; c && n < max; c = dom_nodes[c].next_sibling)
        n = dom_all_text_rec(c, out, n, max, depth + 1);
    return n;
}

int html_dom_all_text(int node, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count)
        return 0;
    int n = dom_all_text_rec(node, out, 0, max - 1, 0);
    out[n] = 0;
    return n;
}

/* ---- attributes --------------------------------------------------------- */

static int dom_attr_one(const char *t, int n, int *pos,
                        char *name, int name_max,
                        char *val, int val_max, int *has_val)
{
    int i = *pos;
    while (i < n && is_space(t[i]))
        i++;
    if (i >= n) {
        *pos = i;
        return 0;
    }
    int ns = i;
    while (i < n && !is_space(t[i]) && t[i] != '=' && t[i] != '>')
        i++;
    int ne = i;
    while (i < n && is_space(t[i]))
        i++;
    int hv = 0;
    int vs = i, ve = i;
    if (i < n && t[i] == '=') {
        i++;
        hv = 1;
        while (i < n && is_space(t[i]))
            i++;
        if (i < n && (t[i] == '"' || t[i] == '\'')) {
            char q = t[i++];
            vs = i;
            while (i < n && t[i] != q)
                i++;
            ve = i;
            if (i < n)
                i++;
        } else {
            vs = i;
            while (i < n && !is_space(t[i]) && t[i] != '>')
                i++;
            ve = i;
        }
    }
    if (ne <= ns) {
        *pos = ns + 1;
        return 0;
    }
    int nl = ne - ns;
    if (nl > name_max - 1)
        nl = name_max - 1;
    for (int k = 0; k < nl; k++)
        name[k] = t[ns + k];
    name[nl] = 0;
    int vl = ve - vs;
    if (vl < 0)
        vl = 0;
    if (vl > val_max - 1)
        vl = val_max - 1;
    for (int k = 0; k < vl; k++)
        val[k] = t[vs + k];
    val[vl] = 0;
    if (has_val)
        *has_val = hv;
    *pos = i;
    return 1;
}

static int dom_attr_put(int node, const char *set_name, const char *set_val,
                        const char *del_name)
{
    if (node <= 0 || node >= dom_count)
        return 0;
    DomNode *nd = &dom_nodes[node];
    if (nd->type != DOM_ELEM)
        return 0;
    static char buf[4096];
    static char vl[1024];
    int bl = 0;
    const char *old = dom_attr + nd->attr_off;
    int olen = (int)nd->attr_len;
    int pos = 0;
    char nm[96];
    for (;;) {
        int hv = 0;
        if (!dom_attr_one(old, olen, &pos, nm, sizeof(nm), vl, sizeof(vl), &hv))
            break;
        if (del_name && del_name[0] && ci_eqn(nm, (int)strlen(nm), del_name))
            continue;
        if (set_name && set_name[0] && ci_eqn(nm, (int)strlen(nm), set_name))
            continue;
        if (bl > 0 && bl < (int)sizeof(buf) - 1)
            buf[bl++] = ' ';
        int nl = (int)strlen(nm);
        for (int k = 0; k < nl && bl < (int)sizeof(buf) - 1; k++)
            buf[bl++] = nm[k];
        if (hv) {
            if (bl < (int)sizeof(buf) - 2) { buf[bl++] = '='; buf[bl++] = '"'; }
            for (int k = 0; vl[k] && bl < (int)sizeof(buf) - 6; k++) {
                if (vl[k] == '"') {
                    buf[bl++] = '&'; buf[bl++] = 'q'; buf[bl++] = 'u';
                    buf[bl++] = 'o'; buf[bl++] = 't'; buf[bl++] = ';';
                } else {
                    buf[bl++] = vl[k];
                }
            }
            if (bl < (int)sizeof(buf) - 1) { buf[bl++] = '"'; }
        }
    }
    if (set_name && set_name[0]) {
        if (bl > 0 && bl < (int)sizeof(buf) - 1)
            buf[bl++] = ' ';
        for (int k = 0; set_name[k] && bl < (int)sizeof(buf) - 1; k++)
            buf[bl++] = set_name[k];
        if (bl < (int)sizeof(buf) - 2) { buf[bl++] = '='; buf[bl++] = '"'; }
        if (set_val) {
            for (int k = 0; set_val[k] && bl < (int)sizeof(buf) - 6; k++) {
                if (set_val[k] == '"') {
                    buf[bl++] = '&'; buf[bl++] = 'q'; buf[bl++] = 'u';
                    buf[bl++] = 'o'; buf[bl++] = 't'; buf[bl++] = ';';
                } else {
                    buf[bl++] = set_val[k];
                }
            }
        }
        if (bl < (int)sizeof(buf) - 1)
            buf[bl++] = '"';
    }
    buf[bl] = 0;

    if ((u32)bl <= nd->attr_cap) {
        for (int k = 0; k < bl; k++)
            dom_attr[nd->attr_off + (u32)k] = buf[k];
        nd->attr_len = (u32)bl;
    } else {
        u32 cap = (u32)bl + 24;
        if (dom_attr_len + (int)cap + 1 >= DOM_ATTR_MAX)
            return 0;
        u32 off = (u32)dom_attr_len;
        for (int k = 0; k < bl; k++)
            dom_attr[off + (u32)k] = buf[k];
        dom_attr_len += (int)cap;
        dom_attr[dom_attr_len] = 0;
        nd->attr_off = off;
        nd->attr_len = (u32)bl;
        nd->attr_cap = cap;
    }
    dom_mark_dirty();
    return 1;
}

int html_dom_get_attr(int node, const char *name, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count || !name)
        return 0;
    DomNode *nd = &dom_nodes[node];
    const char *t = dom_attr + nd->attr_off;
    int n = (int)nd->attr_len, pos = 0;
    char nm[96], vl[1024];
    for (;;) {
        int hv = 0;
        if (!dom_attr_one(t, n, &pos, nm, sizeof(nm), vl, sizeof(vl), &hv))
            break;
        if (ci_eqn(nm, (int)strlen(nm), name)) {
            if (max > 1)
                attr_decode(vl, (int)strlen(vl), out, max);
            return 1;
        }
    }
    return 0;
}

int html_dom_has_attr(int node, const char *name)
{
    char tmp[4];
    return html_dom_get_attr(node, name, tmp, 1);
}

int html_dom_set_attr(int node, const char *name, const char *value)
{
    return dom_attr_put(node, name, value ? value : "", 0);
}

int html_dom_remove_attr(int node, const char *name)
{
    return dom_attr_put(node, 0, 0, name);
}

int html_dom_attr_count(int node)
{
    if (node < 0 || node >= dom_count)
        return 0;
    DomNode *nd = &dom_nodes[node];
    const char *t = dom_attr + nd->attr_off;
    int n = (int)nd->attr_len, pos = 0, count = 0;
    char nm[96], vl[160];
    while (dom_attr_one(t, n, &pos, nm, sizeof(nm), vl, sizeof(vl), 0))
        count++;
    return count;
}

int html_dom_attr_at(int node, int index, char *name, int name_max,
                     char *value, int value_max)
{
    if (node < 0 || node >= dom_count)
        return 0;
    DomNode *nd = &dom_nodes[node];
    const char *t = dom_attr + nd->attr_off;
    int n = (int)nd->attr_len, pos = 0, count = 0;
    char nm[96], vl[160];
    for (;;) {
        int hv = 0;
        if (!dom_attr_one(t, n, &pos, nm, sizeof(nm), vl, sizeof(vl), &hv))
            return 0;
        if (count == index) {
            int nl = (int)strlen(nm);
            if (nl > name_max - 1) nl = name_max - 1;
            for (int k = 0; k < nl; k++) name[k] = nm[k];
            name[nl] = 0;
            int dec_n = 0;
            char dec[256];
            attr_decode(vl, (int)strlen(vl), dec, sizeof(dec));
            dec_n = (int)strlen(dec);
            if (dec_n > value_max - 1) dec_n = value_max - 1;
            for (int k = 0; k < dec_n; k++) value[k] = dec[k];
            value[dec_n] = 0;
            return 1;
        }
        count++;
    }
}

/* ---- text nodes --------------------------------------------------------- */

static int dom_text_store(int node, const char *s, int len)
{
    if (node <= 0 || node >= dom_count || dom_nodes[node].type != DOM_TEXT)
        return 0;
    if (len < 0)
        len = 0;
    DomNode *nd = &dom_nodes[node];
    if (nd->text_cap >= (u32)len && nd->text_cap > 0) {
        for (int i = 0; i < len; i++)
            dom_text[nd->text_off + (u32)i] = s ? s[i] : 0;
        nd->text_len = (u32)len;
        if ((u32)len < nd->text_cap)
            dom_text[nd->text_off + (u32)len] = 0;
    } else {
        if (dom_text_len + len + 1 >= DOM_TEXT_MAX)
            return 0;
        u32 off = (u32)dom_text_len;
        for (int i = 0; i < len; i++)
            dom_text[dom_text_len++] = s ? s[i] : 0;
        dom_text[dom_text_len] = 0;
        nd->text_off = off;
        nd->text_len = (u32)len;
        nd->text_cap = (u32)len;
    }
    dom_mark_dirty();
    return 1;
}

int html_dom_set_text(int node, const char *text, int len)
{
    return dom_text_store(node, text, len);
}

/* ---- tree mutation ------------------------------------------------------ */

static int dom_new_node(int type, const char *tag)
{
    if (dom_count >= DOM_MAX)
        return -1;
    int idx = dom_count++;
    DomNode *n = &dom_nodes[idx];
    memset(n, 0, sizeof(*n));
    n->parent = DOM_NO_PARENT;
    n->type = (u8)type;
    if (type == DOM_ELEM && tag) {
        int k = 0;
        while (tag[k] && k < 11) {
            n->tag[k] = lower_c(tag[k]);
            k++;
        }
        n->tag[k] = 0;
    }
    return idx;
}

static void dom_unlink_node(int node)
{
    if (node <= 0 || node >= dom_count)
        return;
    DomNode *n = &dom_nodes[node];
    if (n->parent == DOM_NO_PARENT || n->parent >= dom_count)
        return;
    DomNode *p = &dom_nodes[n->parent];
    if (n->prev_sibling)
        dom_nodes[n->prev_sibling].next_sibling = n->next_sibling;
    else if (p->first_child == (u16)node)
        p->first_child = n->next_sibling;
    if (n->next_sibling)
        dom_nodes[n->next_sibling].prev_sibling = n->prev_sibling;
    else if (p->last_child == (u16)node)
        p->last_child = n->prev_sibling;
    n->parent = DOM_NO_PARENT;
    n->prev_sibling = 0;
    n->next_sibling = 0;
}

int html_dom_create(int type, const char *tag)
{
    if (type != DOM_ELEM && type != DOM_TEXT)
        return -1;
    return dom_new_node(type, tag);
}

int html_dom_append(int parent, int node)
{
    if (parent < 0 || parent >= dom_count || node <= 0 || node >= dom_count)
        return 0;
    if (parent == node)
        return 0;
    for (int p = parent; p >= 0; ) {
        if (p == node)
            return 0;
        int np = html_dom_parent(p);
        p = np;
    }
    dom_unlink_node(node);
    DomNode *p = &dom_nodes[parent];
    DomNode *n = &dom_nodes[node];
    n->parent = (u16)parent;
    n->prev_sibling = p->last_child;
    n->next_sibling = 0;
    if (p->last_child)
        dom_nodes[p->last_child].next_sibling = (u16)node;
    else
        p->first_child = (u16)node;
    p->last_child = (u16)node;
    dom_mark_dirty();
    return 1;
}

int html_dom_insert(int parent, int node, int before)
{
    if (parent < 0 || parent >= dom_count || node <= 0 || node >= dom_count)
        return 0;
    if (before < 0)
        return html_dom_append(parent, node);
    if (before == node)
        return 1;
    if (before >= dom_count || html_dom_parent(before) != parent)
        return html_dom_append(parent, node);
    for (int p = parent; p >= 0; ) {
        if (p == node)
            return 0;
        p = html_dom_parent(p);
    }
    dom_unlink_node(node);
    DomNode *p = &dom_nodes[parent];
    DomNode *n = &dom_nodes[node];
    DomNode *b = &dom_nodes[before];
    n->parent = (u16)parent;
    n->next_sibling = (u16)before;
    n->prev_sibling = b->prev_sibling;
    if (b->prev_sibling)
        dom_nodes[b->prev_sibling].next_sibling = (u16)node;
    else
        p->first_child = (u16)node;
    b->prev_sibling = (u16)node;
    dom_mark_dirty();
    return 1;
}

int html_dom_remove(int node)
{
    if (node <= 0 || node >= dom_count)
        return 0;
    dom_unlink_node(node);
    dom_mark_dirty();
    return 1;
}

/* ---- selector matching over the live tree ------------------------------- */

static int dom_child_elem_index(int node)
{
    int parent = html_dom_parent(node);
    if (parent < 0)
        return 1;
    int k = 0;
    for (int c = dom_nodes[parent].first_child; c; c = dom_nodes[c].next_sibling) {
        if (dom_nodes[c].type != DOM_ELEM)
            continue;
        k++;
        if (c == node)
            break;
    }
    return k > 0 ? k : 1;
}

static int dom_compound(int node, const char *sel, int n)
{
    if (node <= 0 || node >= dom_count || dom_nodes[node].type != DOM_ELEM)
        return 0;
    DomNode *nd = &dom_nodes[node];
    char cls[192], id[64];
    cls[0] = id[0] = 0;
    const char *at = dom_attr + nd->attr_off;
    int an = (int)nd->attr_len;
    attr_get(at, an, "class", cls, sizeof(cls));
    attr_get(at, an, "id", id, sizeof(id));
    return compound_match(sel, n, nd->tag, cls, id, at, an,
                          dom_child_elem_index(node));
}

static int dom_prev_elem(int node)
{
    int p = html_dom_prev(node);
    while (p > 0) {
        if (dom_nodes[p].type == DOM_ELEM)
            return p;
        p = html_dom_prev(p);
    }
    return -1;
}

static int dom_next_elem(int node)
{
    int p = html_dom_next(node);
    while (p > 0) {
        if (dom_nodes[p].type == DOM_ELEM)
            return p;
        p = html_dom_next(p);
    }
    return -1;
}

static int dom_sel_one(int node, const char *sel, int n, int depth)
{
    if (depth > 128)
        return 0;
    int cs[16], cl[16], nc = 0, i = 0;
    char comb[16];
    while (i < n && nc < 16) {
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
        int s0 = i, dp = 0;
        char q = 0;
        while (i < n) {
            char ch = sel[i];
            if (q) {
                if (ch == q) q = 0;
                i++;
                continue;
            }
            if (ch == '"' || ch == '\'') { q = ch; i++; continue; }
            if (ch == '[' || ch == '(') { dp++; i++; continue; }
            if ((ch == ']' || ch == ')') && dp > 0) { dp--; i++; continue; }
            if (dp == 0 && (is_space(ch) || ch == '>' || ch == '+' || ch == '~'))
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
    if (!dom_compound(node, sel + cs[nc - 1], cl[nc - 1]))
        return 0;
    int cur = node;
    for (int k = nc - 2; k >= 0; k--) {
        char rel = comb[k + 1];
        int found = -1;
        if (rel == '>') {
            int p = html_dom_parent(cur);
            if (p > 0 && dom_compound(p, sel + cs[k], cl[k]))
                found = p;
        } else if (rel == '+') {
            int p = dom_prev_elem(cur);
            if (p > 0 && dom_compound(p, sel + cs[k], cl[k]))
                found = p;
        } else if (rel == '~') {
            for (int p = dom_prev_elem(cur); p > 0; p = dom_prev_elem(p)) {
                if (dom_compound(p, sel + cs[k], cl[k])) {
                    found = p;
                    break;
                }
            }
        } else {
            for (int p = html_dom_parent(cur); p > 0; p = html_dom_parent(p)) {
                if (dom_compound(p, sel + cs[k], cl[k])) {
                    found = p;
                    break;
                }
            }
        }
        if (found < 0)
            return 0;
        cur = found;
    }
    return 1;
}

int html_dom_matches(int node, const char *sel)
{
    if (!sel)
        return 0;
    int n = (int)strlen(sel), s = 0, depth = 0;
    for (int i = 0; i <= n; i++) {
        if (i < n) {
            if (sel[i] == '(' || sel[i] == '[') depth++;
            else if ((sel[i] == ')' || sel[i] == ']') && depth > 0) depth--;
        }
        if (i == n || (sel[i] == ',' && depth == 0)) {
            if (dom_sel_one(node, sel + s, i - s, 0))
                return 1;
            s = i + 1;
        }
    }
    return 0;
}

static void dom_query_rec(int node, const char *sel, int *out, int max,
                          int *count, int depth)
{
    if (depth > 128 || node < 0 || node >= dom_count)
        return;
    for (int c = dom_nodes[node].first_child; c; c = dom_nodes[c].next_sibling) {
        if (dom_nodes[c].type != DOM_ELEM)
            continue;
        if (html_dom_matches(c, sel)) {
            if (out && *count < max)
                out[*count] = c;
            (*count)++;
        }
        dom_query_rec(c, sel, out, max, count, depth + 1);
    }
}

int html_dom_query_list(int root, const char *sel, int *out, int max)
{
    if (!sel || !sel[0])
        return 0;
    if (root < 0)
        root = 0;
    if (root >= dom_count)
        return 0;
    int count = 0;
    dom_query_rec(root, sel, out, max, &count, 0);
    return count;
}

int html_dom_query(int root, const char *sel)
{
    int out[1];
    int n = html_dom_query_list(root, sel, out, 1);
    return n > 0 ? out[0] : -1;
}

static int dom_attached(int node)
{
    for (int p = node; p >= 0; p = dom_nodes[p].parent == DOM_NO_PARENT
                                    ? -1 : dom_nodes[p].parent)
        if (p == 0)
            return 1;
    return 0;
}

int html_dom_find_id(const char *id)
{
    if (!id || !id[0])
        return -1;
    for (int i = 1; i < dom_count; i++) {
        if (dom_nodes[i].type != DOM_ELEM || !dom_attached(i))
            continue;
        char v[256];
        if (html_dom_get_attr(i, "id", v, sizeof(v)) && str_eq(v, id))
            return i;
    }
    return -1;
}

int html_dom_find_tag(const char *tag, int nth)
{
    if (!tag)
        return -1;
    int seen = 0;
    for (int i = 1; i < dom_count; i++) {
        if (dom_nodes[i].type != DOM_ELEM || !dom_attached(i))
            continue;
        int eq = 1;
        for (int k = 0; ; k++) {
            char a = lower_c(tag[k]);
            char b = dom_nodes[i].tag[k];
            if (a != b) { eq = 0; break; }
            if (!a) break;
        }
        if (eq) {
            if (seen == nth || nth < 0)
                return i;
            seen++;
        }
    }
    return -1;
}

int html_dom_find_class(const char *cls, int nth)
{
    if (!cls || !cls[0])
        return -1;
    int seen = 0;
    int cl = (int)strlen(cls);
    for (int i = 1; i < dom_count; i++) {
        if (dom_nodes[i].type != DOM_ELEM || !dom_attached(i))
            continue;
        char v[192];
        if (html_dom_get_attr(i, "class", v, sizeof(v)) &&
            class_has(v, cls, cl)) {
            if (seen == nth || nth < 0)
                return i;
            seen++;
        }
    }
    return -1;
}

/* ---- innerHTML and fragments -------------------------------------------- */

static int dom_html_emit(int node, char *out, int n, int max, int depth)
{
    if (depth > 128 || node < 0 || node >= dom_count)
        return n;
    DomNode *nd = &dom_nodes[node];
    if (nd->type == DOM_TEXT) {
        for (u32 i = 0; i < nd->text_len && n < max - 1; i++) {
            char c = dom_text[nd->text_off + i];
            if (c == '&') {
                if (n + 5 < max) { out[n++]='&'; out[n++]='a'; out[n++]='m'; out[n++]='p'; out[n++]=';'; }
            } else if (c == '<') {
                if (n + 4 < max) { out[n++]='&'; out[n++]='l'; out[n++]='t'; out[n++]=';'; }
            } else if (c == '>') {
                if (n + 4 < max) { out[n++]='&'; out[n++]='g'; out[n++]='t'; out[n++]=';'; }
            } else {
                out[n++] = c;
            }
        }
        return n;
    }
    if (nd->type != DOM_ELEM)
        return n;
    if (n < max - 1) out[n++] = '<';
    for (int k = 0; nd->tag[k] && n < max - 1; k++)
        out[n++] = nd->tag[k];
    const char *at = dom_attr + nd->attr_off;
    int al = (int)nd->attr_len;
    if (al > 0 && n < max - 1) {
        if (at[0] != ' ')
            out[n++] = ' ';
        for (int k = 0; k < al && n < max - 1; k++)
            out[n++] = at[k];
    }
    if (n < max - 1) out[n++] = '>';
    int is_void = is_void_tag(nd->tag) || str_eq(nd->tag, "input") ||
                  str_eq(nd->tag, "img") || str_eq(nd->tag, "br") ||
                  str_eq(nd->tag, "hr");
    if (!is_void) {
        for (int c = nd->first_child; c && n < max - 1;
             c = dom_nodes[c].next_sibling)
            n = dom_html_emit(c, out, n, max, depth + 1);
        if (n + 3 < max) {
            out[n++] = '<'; out[n++] = '/';
            for (int k = 0; nd->tag[k] && n < max - 1; k++)
                out[n++] = nd->tag[k];
            out[n++] = '>';
        }
    }
    return n;
}

int html_dom_get_html(int node, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count)
        return 0;
    int n = dom_html_emit(node, out, 0, max - 1, 0);
    out[n] = 0;
    return n;
}

int html_dom_get_inner_html(int node, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count)
        return 0;
    int n = 0;
    for (int c = dom_nodes[node].first_child; c && n < max - 1;
         c = dom_nodes[c].next_sibling)
        n = dom_html_emit(c, out, n, max - 1, 0);
    out[n] = 0;
    return n;
}

static void dom_parse_fragment(int parent, const char *src, int len)
{
    u16 stk[DOM_DEPTH];
    int depth = 1;
    stk[0] = (u16)parent;
    int i = 0;
    while (i < len && dom_count < DOM_MAX) {
        char c = src[i];
        if (c != '<') {
            int j = i;
            while (j < len && src[j] != '<')
                j++;
            dom_add_text_chunk(stk[depth - 1], src + i, j - i);
            i = j;
            continue;
        }
        if (i + 3 < len && src[i + 1] == '!' && src[i + 2] == '-' &&
            src[i + 3] == '-') {
            i += 4;
            while (i + 2 < len && !(src[i] == '-' && src[i + 1] == '-' &&
                                    src[i + 2] == '>'))
                i++;
            i = i + 3 < len ? i + 3 : len;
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
            if (close) {
                if (nn > 0) {
                    for (int k = depth - 1; k >= 1; k--) {
                        if (str_eq(dom_nodes[stk[k]].tag, name)) {
                            depth = k;
                            break;
                        }
                    }
                }
                i = gt + 1;
                continue;
            }
            int selfclose = gt > j && src[gt - 1] == '/';
            int is_void = is_void_tag(name) || selfclose;
            if (str_eq(name, "script") || str_eq(name, "style")) {
                int end = gt + 1;
                while (end + 2 < len && !(src[end] == '<' && src[end + 1] == '/'))
                    end++;
                if (end + 2 < len) {
                    int g2 = find_tag_end(src, end + 2, len);
                    i = g2 >= 0 ? g2 + 1 : len;
                } else {
                    i = len;
                }
                continue;
            }
            if (!is_void && is_block_tag(name) && depth > 1) {
                const char *top = dom_nodes[stk[depth - 1]].tag;
                if (str_eq(top, "p") || str_eq(top, "li"))
                    depth--;
            }
            int idx = dom_add_node(stk[depth - 1], DOM_ELEM, name, nn);
            if (idx) {
                dom_copy_attrs(&dom_nodes[idx], src + j, gt - j);
                if (!is_void && !str_eq(name, "input") &&
                    !str_eq(name, "img") && !str_eq(name, "br") &&
                    !str_eq(name, "hr") && !str_eq(name, "meta") &&
                    !str_eq(name, "link") && !str_eq(name, "base")) {
                    if (depth < DOM_DEPTH)
                        stk[depth++] = (u16)idx;
                }
            }
            i = gt + 1;
            continue;
        }
        i++;
    }
}

static void dom_remove_children(int parent)
{
    if (parent < 0 || parent >= dom_count)
        return;
    int c = dom_nodes[parent].first_child;
    while (c) {
        int nxt = dom_nodes[c].next_sibling;
        dom_unlink_node(c);
        c = nxt;
    }
    dom_nodes[parent].first_child = 0;
    dom_nodes[parent].last_child = 0;
}

int html_dom_clear_children(int node)
{
    if (node < 0 || node >= dom_count)
        return 0;
    dom_remove_children(node);
    dom_mark_dirty();
    return 1;
}

int html_dom_set_html(int node, const char *html, int len)
{
    if (node <= 0 || node >= dom_count || dom_nodes[node].type != DOM_ELEM)
        return 0;
    dom_remove_children(node);
    if (html && len > 0)
        dom_parse_fragment(node, html, len);
    dom_mark_dirty();
    return 1;
}

static int dom_clone_rec(int src, int depth)
{
    if (depth > 128 || src < 0 || src >= dom_count)
        return -1;
    DomNode *sn = &dom_nodes[src];
    int copy = dom_new_node(sn->type, sn->tag);
    if (copy < 0)
        return -1;
    DomNode *dn = &dom_nodes[copy];
    dn->attr_len = sn->attr_len;
    dn->attr_cap = sn->attr_len;
    if (sn->attr_len > 0 && dom_attr_len + (int)sn->attr_len + 1 < DOM_ATTR_MAX) {
        dn->attr_off = (u32)dom_attr_len;
        for (u32 i = 0; i < sn->attr_len; i++)
            dom_attr[dom_attr_len++] = dom_attr[sn->attr_off + i];
        dom_attr[dom_attr_len] = 0;
    }
    if (sn->type == DOM_TEXT && sn->text_len > 0) {
        if (dom_text_len + (int)sn->text_len + 1 < DOM_TEXT_MAX) {
            dn->text_off = (u32)dom_text_len;
            dn->text_len = sn->text_len;
            dn->text_cap = sn->text_len;
            for (u32 i = 0; i < sn->text_len; i++)
                dom_text[dom_text_len++] = dom_text[sn->text_off + i];
            dom_text[dom_text_len] = 0;
        }
    }
    if (sn->type == DOM_ELEM) {
        for (int c = sn->first_child; c; c = dom_nodes[c].next_sibling) {
            int cc = dom_clone_rec(c, depth + 1);
            if (cc > 0) {
                /* attach directly without the cycle check cost */
                DomNode *p = &dom_nodes[copy];
                DomNode *n = &dom_nodes[cc];
                n->parent = (u16)copy;
                n->prev_sibling = p->last_child;
                n->next_sibling = 0;
                if (p->last_child)
                    dom_nodes[p->last_child].next_sibling = (u16)cc;
                else
                    p->first_child = (u16)cc;
                p->last_child = (u16)cc;
            }
        }
    }
    return copy;
}

int html_dom_clone(int node, int deep)
{
    if (node <= 0 || node >= dom_count)
        return -1;
    DomNode *sn = &dom_nodes[node];
    if (!deep) {
        int copy = dom_new_node(sn->type, sn->tag);
        if (copy < 0)
            return -1;
        DomNode *dn = &dom_nodes[copy];
        dn->attr_len = sn->attr_len;
        dn->attr_cap = sn->attr_len;
        if (sn->attr_len > 0 && dom_attr_len + (int)sn->attr_len + 1 < DOM_ATTR_MAX) {
            dn->attr_off = (u32)dom_attr_len;
            for (u32 i = 0; i < sn->attr_len; i++)
                dom_attr[dom_attr_len++] = dom_attr[sn->attr_off + i];
            dom_attr[dom_attr_len] = 0;
        }
        if (sn->type == DOM_TEXT && sn->text_len > 0 &&
            dom_text_len + (int)sn->text_len + 1 < DOM_TEXT_MAX) {
            dn->text_off = (u32)dom_text_len;
            dn->text_len = sn->text_len;
            dn->text_cap = sn->text_len;
            for (u32 i = 0; i < sn->text_len; i++)
                dom_text[dom_text_len++] = dom_text[sn->text_off + i];
            dom_text[dom_text_len] = 0;
        }
        dom_mark_dirty();
        return copy;
    }
    int copy = dom_clone_rec(node, 0);
    if (copy >= 0)
        dom_mark_dirty();
    return copy;
}

/* ---- form values -------------------------------------------------------- */

int html_dom_get_value(int node, char *out, int max)
{
    if (!out || max <= 0)
        return 0;
    out[0] = 0;
    if (node < 0 || node >= dom_count)
        return 0;
    if (dom_val_get((u32)node, out, max))
        return 1;
    if (dom_nodes[node].type == DOM_ELEM) {
        if (html_dom_get_attr(node, "value", out, max))
            return 1;
        if (str_eq(dom_nodes[node].tag, "textarea")) {
            html_dom_all_text(node, out, max);
            return 1;
        }
    }
    return 0;
}

int html_dom_set_value(int node, const char *value)
{
    if (node <= 0 || node >= dom_count)
        return 0;
    int len = value ? (int)strlen(value) : 0;
    dom_val_set((u32)node, value ? value : "", len);
    for (int i = 0; i < html_page.field_count; i++) {
        HtmlField *f = &html_page.fields[i];
        if ((int)f->node != node)
            continue;
        int n = len;
        if (n > (int)sizeof(f->value) - 1)
            n = (int)sizeof(f->value) - 1;
        for (int k = 0; k < n; k++)
            f->value[k] = value[k];
        f->value[n] = 0;
        f->len = (u8)n;
    }
    return 1;
}

int html_dom_field_node(int field_index)
{
    if (field_index < 0 || field_index >= html_page.field_count)
        return -1;
    return (int)html_page.fields[field_index].node;
}

int html_dom_box(int node, int *x, int *y, int *w, int *h)
{
    if (dom_dirty)
        html_relayout(html_page.width);
    if (node < 0 || node >= dom_count)
        return 0;
    if (dom_bw[node] <= 0 || dom_bh[node] <= 0)
        return 0;
    if (x) *x = (int)dom_bx[node];
    if (y) *y = (int)dom_by[node];
    if (w) *w = (int)dom_bw[node];
    if (h) *h = (int)dom_bh[node];
    return 1;
}

static int dom_node_connected(int node)
{
    int p = node;
    for (int guard = 0; guard < 256; guard++) {
        if (p == 0)
            return 1;
        p = html_dom_parent(p);
        if (p < 0)
            return 0;
    }
    return 0;
}

int html_dom_hit(int px, int py)
{
    if (dom_dirty)
        html_relayout(html_page.width);
    int best = -1, best_area = 0x7fffffff, best_depth = -1;
    for (int i = 1; i < dom_count; i++) {
        if (dom_nodes[i].type != DOM_ELEM)
            continue;
        if (dom_bw[i] <= 0 || dom_bh[i] <= 0)
            continue;
        if (px < dom_bx[i] || py < dom_by[i] ||
            px >= dom_bx[i] + dom_bw[i] || py >= dom_by[i] + dom_bh[i])
            continue;
        if (!dom_node_connected(i))
            continue;
        int depth = 0;
        for (int p = html_dom_parent(i); p > 0; p = html_dom_parent(p))
            depth++;
        int area = (int)dom_bw[i] * (int)dom_bh[i];
        if (depth > best_depth || (depth == best_depth && area < best_area)) {
            best_depth = depth;
            best_area = area;
            best = i;
        }
    }
    return best;
}

void html_relayout(int width)
{
    if (width < 1)
        width = 1;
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
    css_var_count = 0;
    g_new_attr_off = -1;
    g_new_attr_len = 0;
    g_new_child_idx = 1;
    g_new_var_mark = 0;
    flow_set = 0;
    flow_x0 = flow_w = flow_block = 0;
    lay_dry = 0;
    line_open = 0;
    line_atom = 0;
    dom_dirty = 0;
    for (int i = 0; i < dom_count; i++) {
        dom_bx[i] = 0; dom_by[i] = 0; dom_bw[i] = 0; dom_bh[i] = 0;
    }
    html_page.width = width;
    W_REF = width;
    VW_REF = width;
    VH_REF = 800;
    dom_layout(width);
}
