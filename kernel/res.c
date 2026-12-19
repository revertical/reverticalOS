/* Page sub-resources.

   A page is scanned for <img>, <link rel=stylesheet> and @font-face before
   layout, then everything found is fetched once.  The HTML engine looks
   images up by URL, so no decoder state has to live inside the parser. */

#include "res.h"
#include "font.h"
#include "net.h"
#include "string.h"

#define RES_URL_MAX    192
#define RES_BUF_MAX    (512 * 1024)
#define RES_POOL_PX    (340 * 1024)
#define RES_CSS_MAX    (112 * 1024)
#define RES_MAX_CSS    3
#define RES_MAX_FONTS  2
#define RES_MAX_SCRIPTS 8
#define RES_SCRIPT_MAX (256 * 1024)
#define RES_IFRAME_MAX  32768

typedef struct {
    char url[RES_URL_MAX];
    Img img;
} ResImg;

typedef struct {
    char family[48];
    char url[RES_URL_MAX];
} ResFont;

static ResImg images[RES_MAX_IMAGES];
static int image_count;

static u32 pool[RES_POOL_PX];
static int pool_used;

static u8 res_buf[RES_BUF_MAX];

static char css_buf[RES_CSS_MAX];
static int css_len;

static char link_url[RES_MAX_CSS][RES_URL_MAX];
static int link_count;

static ResFont fonts[RES_MAX_FONTS];
static int font_count;

static char iframe_src[RES_MAX_IFRAMES][RES_URL_MAX];
static char iframe_buf[RES_MAX_IFRAMES][RES_IFRAME_MAX];
static int  iframe_len[RES_MAX_IFRAMES];
static int  iframe_count;

static char script_url[RES_MAX_SCRIPTS][RES_URL_MAX];
static int  script_count;
static char script_buf[RES_SCRIPT_MAX];
static int  script_len;

/* ------------------------------------------------------------------------- */
/*  Small text helpers                                                        */
/* ------------------------------------------------------------------------- */
static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ci_eq(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++)
        if (lower_c(a[i]) != lower_c(b[i]))
            return 0;
    return 1;
}

static int starts_ci(const char *s, const char *p)
{
    while (*p) {
        if (lower_c(*s) != lower_c(*p))
            return 0;
        s++;
        p++;
    }
    return 1;
}

static int url_is_absolute(const char *u)
{
    return starts_ci(u, "http://") || starts_ci(u, "https://");
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int is_name(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

/* A Bloom filter over the class names the document actually uses.  A rule
   whose selector needs a class that is not there cannot match, so both the
   CSS parser and the background-image scanner can skip it: a full site
   stylesheet is a hundred kilobytes of rules for pages we are not looking
   at. */
static u32 class_bits[64];

static u32 class_hash(const char *s, int n)
{
    u32 h = 2166136261u;
    for (int i = 0; i < n; i++) {
        h ^= (u8)lower_c(s[i]);
        h *= 16777619u;
    }
    return h;
}

static void class_add(const char *s, int n)
{
    if (n <= 0 || n > 64)
        return;
    u32 h = class_hash(s, n);
    class_bits[(h >> 5) & 63] |= 1u << (h & 31);
}

static int class_seen(const char *s, int n)
{
    u32 h = class_hash(s, n);
    return (class_bits[(h >> 5) & 63] >> (h & 31)) & 1u;
}

static void classes_clear(void)
{
    for (unsigned i = 0; i < sizeof(class_bits) / sizeof(class_bits[0]); i++)
        class_bits[i] = 0;
}

/* One comma-separated part of a selector: every class it names must exist. */
static int sel_part_ok(const char *p, int n)
{
    for (int i = 0; i < n; i++) {
        if (p[i] == '[') {              /* attribute test: skip it whole */
            while (i < n && p[i] != ']')
                i++;
            continue;
        }
        if (p[i] != '.')
            continue;
        int j = i + 1;
        while (j < n && is_name(p[j]))
            j++;
        if (j > i + 1 && !class_seen(p + i + 1, j - i - 1))
            return 0;
        i = j - 1;
    }
    return 1;
}

int res_sel_relevant(const char *sel, int n)
{
    int s = 0;
    for (int i = 0; i <= n; i++) {
        if (i == n || sel[i] == ',') {
            if (sel_part_ok(sel + s, i - s))
                return 1;
            s = i + 1;
        }
    }
    return 0;
}

/* Resolve ``rel`` against ``base``. */
static void url_join(const char *base, const char *rel, char *out, int max)
{
    int n = 0;
    if (!rel || !rel[0]) {
        out[0] = 0;
        return;
    }
    if (url_is_absolute(rel)) {
        while (rel[n] && n < max - 1) { out[n] = rel[n]; n++; }
        out[n] = 0;
        return;
    }
    int auth = 0;
    for (int i = 0; base[i]; i++) {
        if (base[i] == ':' && base[i + 1] == '/' && base[i + 2] == '/') {
            auth = i + 3;
            break;
        }
    }
    if (!auth) {
        while (rel[n] && n < max - 1) { out[n] = rel[n]; n++; }
        out[n] = 0;
        return;
    }
    int aend = auth;
    while (base[aend] && base[aend] != '/' && base[aend] != '?' &&
           base[aend] != '#')
        aend++;

    if (rel[0] == '/' && rel[1] == '/') {
        for (int i = 0; i < auth && n < max - 1; i++) out[n++] = base[i];
        for (int i = 2; rel[i] && n < max - 1; i++) out[n++] = rel[i];
        out[n] = 0;
        return;
    }
    if (rel[0] == '/') {
        for (int i = 0; i < aend && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; rel[i] && n < max - 1; i++) out[n++] = rel[i];
        out[n] = 0;
        return;
    }
    int slash = -1;
    for (int i = aend; base[i] && base[i] != '?' && base[i] != '#'; i++)
        if (base[i] == '/')
            slash = i;
    if (slash >= 0) {
        for (int i = 0; i <= slash && n < max - 1; i++) out[n++] = base[i];
    } else {
        for (int i = 0; i < aend && n < max - 1; i++) out[n++] = base[i];
        if (n < max - 1) out[n++] = '/';
    }
    for (int i = 0; rel[i] && n < max - 1; i++) out[n++] = rel[i];
    out[n] = 0;
}

static void decode_entities(const char *s, char *out, int max)
{
    int o = 0;
    while (*s && o < max - 1) {
        if (s[0] == '&') {
            if (ci_eq(s, "&amp;", 5)) { out[o++] = '&'; s += 5; continue; }
            if (ci_eq(s, "&#38;", 5)) { out[o++] = '&'; s += 5; continue; }
            if (ci_eq(s, "&#x26;", 6)) { out[o++] = '&'; s += 6; continue; }
            if (ci_eq(s, "&quot;", 6)) { out[o++] = '"'; s += 6; continue; }
        }
        out[o++] = *s++;
    }
    out[o] = 0;
}

/* Value of ``name`` inside the attribute text of a tag. */
static int attr_get(const char *t, int n, const char *name, char *out, int max)
{
    int i = 0;
    while (i < n) {
        while (i < n && (t[i] == ' ' || t[i] == '\t' || t[i] == '\r' ||
                         t[i] == '\n'))
            i++;
        int ns = i;
        while (i < n && t[i] != '=' && t[i] != ' ' && t[i] != '\t' &&
               t[i] != '\r' && t[i] != '\n' && t[i] != '>')
            i++;
        int ne = i;
        while (i < n && (t[i] == ' ' || t[i] == '\t')) i++;
        int has = 0;
        if (i < n && t[i] == '=') { i++; has = 1; }
        while (i < n && (t[i] == ' ' || t[i] == '\t')) i++;
        int vs = i, ve = i;
        if (has) {
            if (i < n && (t[i] == '"' || t[i] == '\'')) {
                char q = t[i++];
                vs = i;
                while (i < n && t[i] != q) i++;
                ve = i;
                if (i < n) i++;
            } else {
                vs = i;
                while (i < n && t[i] != ' ' && t[i] != '>' && t[i] != '\t')
                    i++;
                ve = i;
            }
        }
        if (ne > ns && ne - ns == (int)strlen(name) &&
            ci_eq(t + ns, name, ne - ns)) {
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

/* ------------------------------------------------------------------------- */
/*  Scan                                                                      */
/* ------------------------------------------------------------------------- */
static void add_image(const char *url)
{
    if (image_count >= RES_MAX_IMAGES || !url[0])
        return;
    for (int i = 0; i < image_count; i++)
        if (strcmp(images[i].url, url) == 0)
            return;
    int k = 0;
    while (url[k] && k < RES_URL_MAX - 1) {
        images[image_count].url[k] = url[k];
        k++;
    }
    images[image_count].url[k] = 0;
    image_count++;
}

static void add_link(const char *url)
{
    if (link_count >= RES_MAX_CSS || !url[0])
        return;
    int k = 0;
    while (url[k] && k < RES_URL_MAX - 1) {
        link_url[link_count][k] = url[k];
        k++;
    }
    link_url[link_count][k] = 0;
    link_count++;
}

static void add_script(const char *url)
{
    if (script_count >= RES_MAX_SCRIPTS || !url[0])
        return;
    for (int i = 0; i < script_count; i++)
        if (strcmp(script_url[i], url) == 0)
            return;
    int k = 0;
    while (url[k] && k < RES_URL_MAX - 1) {
        script_url[script_count][k] = url[k];
        k++;
    }
    script_url[script_count][k] = 0;
    script_count++;
}

/* Pull font-family and the first src url out of one @font-face block. */
static void parse_font_face(const char *s, int n, const char *base)
{
    if (font_count >= RES_MAX_FONTS)
        return;

    char fam[48];
    char src[RES_URL_MAX];
    fam[0] = src[0] = 0;

    int i = 0;
    while (i < n) {
        int ls = i;
        while (i < n && s[i] != ':' && s[i] != ';' && s[i] != '}') i++;
        int le = i;
        while (ls < le && (s[ls] == ' ' || s[ls] == '\t' || s[ls] == '\n' ||
                           s[ls] == '\r'))
            ls++;
        int prop = le - ls;
        if (i < n && s[i] == ':') {
            i++;
            int vs = i;
            while (i < n && s[i] != ';' && s[i] != '}') i++;
            int ve = i;
            if (prop == 11 && ci_eq(s + ls, "font-family", 11)) {
                int k = 0;
                while (vs < ve && k < 47) {
                    char c = s[vs++];
                    if (c == '"' || c == '\'')
                        continue;
                    fam[k++] = c;
                }
                while (k > 0 && (fam[k - 1] == ' ' || fam[k - 1] == '\t'))
                    k--;
                fam[k] = 0;
            } else if (prop == 3 && ci_eq(s + ls, "src", 3)) {
                /* url(...) is what we can use; format hints are ignored. */
                for (int k = vs; k + 4 <= ve; k++) {
                    if (!ci_eq(s + k, "url(", 4))
                        continue;
                    int us = k + 4;
                    while (us < ve && (s[us] == ' ' || s[us] == '"' ||
                                       s[us] == '\''))
                        us++;
                    int ue = us;
                    while (ue < ve && s[ue] != ')' && s[ue] != '"' &&
                           s[ue] != '\'')
                        ue++;
                    int m = 0;
                    while (us < ue && m < RES_URL_MAX - 1)
                        src[m++] = s[us++];
                    src[m] = 0;
                    break;
                }
            }
            if (i < n && s[i] == ';')
                i++;
            continue;
        }
        if (i < n)
            i++;
    }

    if (!fam[0] || !src[0])
        return;
    if (starts_ci(src, "data:"))
        return;
    char full[RES_URL_MAX];
    url_join(base, src, full, sizeof(full));
    if (!url_is_absolute(full))
        return;

    for (int i = 0; i < font_count; i++)
        if (strcmp(fonts[i].family, fam) == 0)
            return;

    int k = 0;
    while (fam[k] && k < 47) { fonts[font_count].family[k] = fam[k]; k++; }
    fonts[font_count].family[k] = 0;
    k = 0;
    while (full[k] && k < RES_URL_MAX - 1) {
        fonts[font_count].url[k] = full[k];
        k++;
    }
    fonts[font_count].url[k] = 0;
    font_count++;
}

static void scan_css_fonts(const char *s, int n, const char *base)
{
    for (int i = 0; i + 9 < n; i++) {
        if (s[i] != '@' || !ci_eq(s + i, "@font-face", 10))
            continue;
        int j = i + 10;
        while (j < n && s[j] != '{') j++;
        if (j >= n)
            return;
        j++;
        int depth = 1;
        int start = j;
        while (j < n && depth) {
            if (s[j] == '{') depth++;
            else if (s[j] == '}') depth--;
            j++;
        }
        parse_font_face(s + start, j - start - (depth ? 0 : 1), base);
        i = j;
    }
}

/* Collect the class names of one tag's attributes. */
static void scan_classes(const char *a, int n)
{
    for (int i = 0; i + 5 < n; i++) {
        if (!(ci_eq(a + i, "class", 5)))
            continue;
        int k = i + 5;
        while (k < n && is_space(a[k]))
            k++;
        if (k >= n || a[k] != '=')
            continue;
        k++;
        while (k < n && is_space(a[k]))
            k++;
        char q = 0;
        if (k < n && (a[k] == '"' || a[k] == '\''))
            q = a[k++];
        int s0 = k;
        while (k < n && (q ? a[k] != q : (!is_space(a[k]) && a[k] != '>')))
            k++;
        int t = s0;
        while (t < k) {
            while (t < k && is_space(a[t]))
                t++;
            int u = t;
            while (u < k && !is_space(a[u]))
                u++;
            if (u > t)
                class_add(a + t, u - t);
            t = u;
        }
        i = k;
    }
}

void res_reset(void)
{
    image_count = 0;
    pool_used = 0;
    css_len = 0;
    css_buf[0] = 0;
    link_count = 0;
    font_count = 0;
    iframe_count = 0;
    script_count = 0;
    script_len = 0;
    script_buf[0] = 0;
    classes_clear();
}

static int ends_raster(const char *s, int n)
{
    static const char *ext[] = { ".png", ".jpg", ".jpeg", ".gif", ".bmp",
                                 ".ico" };
    for (unsigned e = 0; e < sizeof(ext) / sizeof(ext[0]); e++) {
        int el = (int)strlen(ext[e]);
        if (n <= el)
            continue;
        if (ci_eq(s + n - el, ext[e], el))
            return 1;
    }
    return 0;
}

static void scan_urls(const char *d, int n, const char *base)
{
    for (int i = 0; i + 4 < n; i++) {
        if (!ci_eq(d + i, "url(", 4))
            continue;
        int j = i + 4;
        while (j < n && (is_space(d[j]) || d[j] == '"' || d[j] == '\''))
            j++;
        int u0 = j;
        while (j < n && d[j] != ')' && d[j] != '"' && d[j] != '\'' &&
               !is_space(d[j]))
            j++;
        int ul = j - u0;
        i = j;
        if (ul <= 0 || starts_ci(d + u0, "data:"))
            continue;
        /* Raster formats only: the decoders do not read SVG or WebP, and a
           rule that lists a PNG before an SVG keeps the PNG. */
        if (!ends_raster(d + u0, ul))
            continue;
        char u[RES_URL_MAX], full[RES_URL_MAX];
        int m = ul < RES_URL_MAX - 1 ? ul : RES_URL_MAX - 1;
        for (int k = 0; k < m; k++)
            u[k] = d[u0 + k];
        u[m] = 0;
        url_join(base, u, full, sizeof(full));
        if (url_is_absolute(full))
            add_image(full);
    }
}

/* Background images inside the rules a document could actually match.
   Fetching every icon in a site stylesheet would cost minutes on a narrow
   link; the logo and the few real pictures are what a page needs. */
static void scan_css_images(const char *s, int n, const char *base)
{
    int i = 0;
    while (i < n) {
        while (i < n && (is_space(s[i]) || s[i] == '}'))
            i++;
        if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/'))
                i++;
            i += 2;
            continue;
        }
        if (i >= n)
            break;
        int s0 = i;
        while (i < n && s[i] != '{' && s[i] != '}')
            i++;
        if (i >= n)
            break;
        if (s[i] == '}') {
            i++;
            continue;
        }
        int sl = i - s0;
        i++;
        if (sl > 0 && s[s0] == '@') {
            int depth = 1;
            while (i < n && depth) {
                if (s[i] == '{') depth++;
                else if (s[i] == '}') depth--;
                i++;
            }
            continue;
        }
        int d0 = i;
        while (i < n && s[i] != '}')
            i++;
        int dl = i - d0;
        if (i < n)
            i++;
        if (!res_sel_relevant(s + s0, sl))
            continue;
        scan_urls(s + d0, dl, base);
    }
}

void res_scan(const char *html, int len, const char *base_url)
{
    if (!html || len <= 0)
        return;

    /* Pass one: the class names the document uses.  Selectors are tested
       against them before a stylesheet is even fetched, and <style> blocks
       are scanned for background images during pass two. */
    for (int i = 0; i < len; i++) {
        if (html[i] != '<')
            continue;
        int j = i + 1;
        if (j < len && (html[j] == '!' || html[j] == '/')) {
            while (i < len && html[i] != '>')
                i++;
            continue;
        }
        int gt = j;
        while (gt < len && html[gt] != '>') {
            if (html[gt] == '"' || html[gt] == '\'') {
                char q = html[gt++];
                while (gt < len && html[gt] != q)
                    gt++;
            }
            gt++;
        }
        if (gt > len)
            gt = len;
        scan_classes(html + j, gt - j);
        i = gt;
    }

    int i = 0;
    while (i < len) {
        if (html[i] != '<') {
            i++;
            continue;
        }
        int j = i + 1;
        int close = 0;
        if (j < len && html[j] == '/') { close = 1; j++; }
        int ns = j;
        while (j < len && ((html[j] >= 'a' && html[j] <= 'z') ||
                           (html[j] >= 'A' && html[j] <= 'Z') ||
                           (html[j] >= '0' && html[j] <= '9')))
            j++;
        int nl = j - ns;
        int gt = j;
        while (gt < len && html[gt] != '>') {
            if (html[gt] == '"' || html[gt] == '\'') {
                char q = html[gt++];
                while (gt < len && html[gt] != q) gt++;
            }
            gt++;
        }
        if (gt > len)
            gt = len;

        if (!close && nl == 3 && ci_eq(html + ns, "img", 3)) {
            char src[RES_URL_MAX];
            if (attr_get(html + j, gt - j, "src", src, sizeof(src)) && src[0]) {
                char dec[RES_URL_MAX];
                decode_entities(src, dec, sizeof(dec));
                if (!starts_ci(dec, "data:")) {
                    char full[RES_URL_MAX];
                    url_join(base_url, dec, full, sizeof(full));
                    if (url_is_absolute(full))
                        add_image(full);
                }
            }
        } else if (!close && nl == 5 && ci_eq(html + ns, "video", 5)) {
            char poster[RES_URL_MAX];
            if (attr_get(html + j, gt - j, "poster", poster, sizeof(poster)) && poster[0]) {
                char dec[RES_URL_MAX];
                decode_entities(poster, dec, sizeof(dec));
                if (!starts_ci(dec, "data:")) {
                    char full[RES_URL_MAX];
                    url_join(base_url, dec, full, sizeof(full));
                    if (url_is_absolute(full))
                        add_image(full);
                }
            }
        } else if (!close && nl == 4 && ci_eq(html + ns, "link", 4)) {
            char rel[32], href[RES_URL_MAX];
            rel[0] = href[0] = 0;
            attr_get(html + j, gt - j, "rel", rel, sizeof(rel));
            if (attr_get(html + j, gt - j, "href", href, sizeof(href)) &&
                href[0] &&
                (starts_ci(rel, "stylesheet") ||
                 (rel[0] == 0 && !starts_ci(href, "data:")))) {
                char dec[RES_URL_MAX];
                decode_entities(href, dec, sizeof(dec));
                char full[RES_URL_MAX];
                url_join(base_url, dec, full, sizeof(full));
                if (url_is_absolute(full))
                    add_link(full);
            }
        } else if (!close && nl == 5 && ci_eq(html + ns, "style", 5)) {
            int end = gt + 1;
            while (end + 7 < len && !(html[end] == '<' && html[end + 1] == '/'))
                end++;
            scan_css_fonts(html + gt + 1, end - gt - 1, base_url);
            scan_css_images(html + gt + 1, end - gt - 1, base_url);
        } else if (!close && nl == 6 && ci_eq(html + ns, "iframe", 6)) {
            char src[RES_URL_MAX];
            if (attr_get(html + j, gt - j, "src", src, sizeof(src)) && src[0]) {
                char dec[RES_URL_MAX];
                decode_entities(src, dec, sizeof(dec));
                if (!starts_ci(dec, "data:")) {
                    char full[RES_URL_MAX];
                    url_join(base_url, dec, full, sizeof(full));
                    if (url_is_absolute(full)) {
                        int dup = 0;
                        for (int d = 0; d < iframe_count; d++)
                            if (strcmp(iframe_src[d], full) == 0) { dup = 1; break; }
                        if (!dup && iframe_count < RES_MAX_IFRAMES) {
                            int k = 0;
                            while (full[k] && k < RES_URL_MAX - 1) {
                                iframe_src[iframe_count][k] = full[k];
                                k++;
                            }
                            iframe_src[iframe_count][k] = 0;
                            iframe_len[iframe_count] = 0;
                            iframe_buf[iframe_count][0] = 0;
                            iframe_count++;
                        }
                    }
                }
            }
        } else if (!close && nl == 6 && ci_eq(html + ns, "script", 6)) {
            char src[RES_URL_MAX];
            if (attr_get(html + j, gt - j, "src", src, sizeof(src)) && src[0]) {
                char dec[RES_URL_MAX];
                decode_entities(src, dec, sizeof(dec));
                if (!starts_ci(dec, "data:")) {
                    char full[RES_URL_MAX];
                    url_join(base_url, dec, full, sizeof(full));
                    if (url_is_absolute(full))
                        add_script(full);
                }
            }
        }
        i = gt + 1;
    }
}

/* ------------------------------------------------------------------------- */
/*  Load                                                                      */
/* ------------------------------------------------------------------------- */
static int fetch(const char *url)
{
    char err[64];
    int n = net_http_fetch(url, res_buf, (int)sizeof(res_buf), 6000, err,
                           sizeof(err));
    return n;
}

int res_load(void (*step)(int done, int total))
{
    int total = link_count + font_count + image_count + iframe_count + script_count;
    int done = 0;

    /* Stylesheets first: they carry the @font-face rules most sites use. */
    for (int i = 0; i < link_count; i++) {
        if (step) step(done++, total);
        int n = fetch(link_url[i]);
        if (n <= 0)
            continue;
        scan_css_images((const char *)res_buf, n, link_url[i]);
        /* A stylesheet larger than the buffer is cut to fit. */
        if (css_len < RES_CSS_MAX - 1) {
            int room = RES_CSS_MAX - 1 - css_len;
            int take = n < room ? n : room;
            memcpy(css_buf + css_len, res_buf, (size_t)take);
            css_len += take;
            css_buf[css_len] = 0;
        }
        scan_css_fonts((const char *)res_buf, n, link_url[i]);
    }

    for (int i = 0; i < script_count; i++) {
        if (step) step(done++, total);
        int n = fetch(script_url[i]);
        if (n <= 0)
            continue;
        if (script_len < RES_SCRIPT_MAX - 1) {
            int room = RES_SCRIPT_MAX - 1 - script_len;
            int take = n < room ? n : room;
            memcpy(script_buf + script_len, res_buf, (size_t)take);
            script_len += take;
            script_buf[script_len] = 0;
            script_buf[script_len++] = '\n';
            script_buf[script_len] = 0;
        }
    }

    for (int i = 0; i < font_count; i++) {
        if (step) step(done++, total);
        int n = fetch(fonts[i].url);
        if (n > 0)
            font_add(fonts[i].family, res_buf, n);
    }

    for (int i = 0; i < iframe_count; i++) {
        if (step) step(done++, total);
        char err[64];
        int n = net_http_fetch(iframe_src[i], (u8 *)iframe_buf[i],
                               RES_IFRAME_MAX - 1, 6000, err, sizeof(err));
        if (n < 0)
            n = 0;
        if (n >= RES_IFRAME_MAX)
            n = RES_IFRAME_MAX - 1;
        iframe_buf[i][n] = 0;
        iframe_len[i] = n;
    }

    int decoded = 0;
    for (int i = 0; i < image_count; i++) {
        if (step) step(done++, total);
        if (pool_used >= RES_POOL_PX)
            break;
        int n = fetch(images[i].url);
        if (n <= 0)
            continue;
        Img img;
        if (!img_decode(res_buf, n, pool + pool_used, RES_POOL_PX - pool_used,
                        &img))
            continue;
        if (img.w <= 0 || img.h <= 0)
            continue;
        images[i].img = img;
        pool_used += img.w * img.h;
        decoded++;
    }
    return decoded;
}

/* Show a stand-alone image the browser fetched: decode it into the same pool
   the page images use, so a file opened by URL costs no extra memory. */
const Img *res_view_image(const u8 *data, int len)
{
    res_reset();
    if (!data || len <= 0)
        return 0;
    Img img;
    if (!img_decode(data, len, pool, RES_POOL_PX, &img))
        return 0;
    if (img.w <= 0 || img.h <= 0)
        return 0;
    images[0].url[0] = 0;
    images[0].img = img;
    image_count = 1;
    pool_used = img.w * img.h;
    return &images[0].img;
}

int res_image_index(const char *url)
{
    if (!url || !url[0])
        return -1;
    for (int i = 0; i < image_count; i++)
        if (strcmp(images[i].url, url) == 0 && images[i].img.px)
            return i;
    return -1;
}

int res_ensure_image(const char *url)
{
    if (!url || !url[0])
        return -1;
    for (int i = 0; i < image_count; i++) {
        if (strcmp(images[i].url, url) != 0)
            continue;
        if (images[i].img.px)
            return i;
        if (pool_used >= RES_POOL_PX)
            return -1;
        int n = fetch(url);
        if (n <= 0)
            return -1;
        Img img;
        if (!img_decode(res_buf, n, pool + pool_used,
                        RES_POOL_PX - pool_used, &img))
            return -1;
        if (img.w <= 0 || img.h <= 0)
            return -1;
        images[i].img = img;
        pool_used += img.w * img.h;
        return i;
    }
    if (image_count >= RES_MAX_IMAGES)
        return -1;
    add_image(url);
    int i = image_count - 1;
    if (i < 0)
        return -1;
    if (pool_used >= RES_POOL_PX)
        return -1;
    int n = fetch(url);
    if (n <= 0)
        return -1;
    Img img;
    if (!img_decode(res_buf, n, pool + pool_used,
                    RES_POOL_PX - pool_used, &img))
        return -1;
    if (img.w <= 0 || img.h <= 0)
        return -1;
    images[i].img = img;
    pool_used += img.w * img.h;
    return i;
}

const Img *res_image_get(int index)
{
    if (index < 0 || index >= image_count || !images[index].img.px)
        return 0;
    return &images[index].img;
}

const char *res_image_url(int index)
{
    if (index < 0 || index >= image_count)
        return "";
    return images[index].url;
}

int res_image_count(void)
{
    return image_count;
}

void res_join(const char *base, const char *rel, char *out, int max)
{
    url_join(base, rel, out, max);
}

const char *res_css_base(void)
{
    return link_count > 0 ? link_url[0] : "";
}

const char *res_css(int *len)
{
    if (len)
        *len = css_len;
    return css_buf;
}

const char *res_scripts(int *len)
{
    if (len)
        *len = script_len;
    return script_buf;
}

int res_iframe_count(void)
{
    return iframe_count;
}

const char *res_iframe_src(int index)
{
    if (index < 0 || index >= iframe_count)
        return "";
    return iframe_src[index];
}

const char *res_iframe_html(int index, int *len)
{
    if (index < 0 || index >= iframe_count) {
        if (len)
            *len = 0;
        return 0;
    }
    if (len)
        *len = iframe_len[index];
    return iframe_buf[index];
}
