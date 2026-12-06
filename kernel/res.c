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
#define RES_CSS_MAX    (40 * 1024)
#define RES_MAX_CSS    3
#define RES_MAX_FONTS  2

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

void res_reset(void)
{
    image_count = 0;
    pool_used = 0;
    css_len = 0;
    css_buf[0] = 0;
    link_count = 0;
    font_count = 0;
}

void res_scan(const char *html, int len, const char *base_url)
{
    if (!html || len <= 0)
        return;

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
    int total = link_count + font_count + image_count;
    int done = 0;

    /* Stylesheets first: they carry the @font-face rules most sites use. */
    for (int i = 0; i < link_count; i++) {
        if (step) step(done++, total);
        int n = fetch(link_url[i]);
        if (n <= 0)
            continue;
        /* A large stylesheet is cut to fit: the rules that come first are
           the ones that carry the page's layout and colours. */
        if (css_len < RES_CSS_MAX - 1) {
            int room = RES_CSS_MAX - 1 - css_len;
            int take = n < room ? n : room;
            memcpy(css_buf + css_len, res_buf, (size_t)take);
            css_len += take;
            css_buf[css_len] = 0;
        }
        scan_css_fonts((const char *)res_buf, n, link_url[i]);
    }

    for (int i = 0; i < font_count; i++) {
        if (step) step(done++, total);
        int n = fetch(fonts[i].url);
        if (n > 0)
            font_add(fonts[i].family, res_buf, n);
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

const char *res_css(int *len)
{
    if (len)
        *len = css_len;
    return css_buf;
}
