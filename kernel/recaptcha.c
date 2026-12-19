/* Native reCAPTCHA v2 client for the browser.
 *
 * The live anchor iframe's JavaScript runtime is far beyond this engine's
 * script subset, so the anchor / reload / payload / replaceimage /
 * userverify protocol is spoken directly over net_http_request_url().  The
 * challenge image is decoded with img.c and drawn as a modal grid; tile
 * selections are sent as the user clicks them and verification returns the
 * real uvresp token to the page's callback. */

#include "recaptcha.h"
#include "img.h"
#include "gfx.h"
#include "assets.h"
#include "net.h"
#include "timer.h"
#include "serial.h"
#include "string.h"

#define RC_BASE        "https://www.google.com/recaptcha/api2/"
#define RC_IMG_MAX_PX  (512 * 512)
#define RC_JMAX        1024
#define RC_MAX_SEL     64
#define RC_MAX_TILES   36
#define RC_MAX_METAS   16
#define RC_P_MAX       2048
#define RC_ID_MAX      256

#define RC_TOK_MAX     8192

enum { RC_KIND_NONE = 0, RC_KIND_DYNAMIC, RC_KIND_MULTI, RC_KIND_STATIC };

typedef struct {
    int type;       /* 0 null, 1 bool, 2 number, 3 string, 4 array, 5 object */
    int child;
    int next;
    int count;
    int off;
    int len;
    i64 num;
} RcJ;

typedef struct {
    char id[64];
    char label[80];
    int rows;
    int cols;
} RcMeta;

typedef struct {
    int area_x, area_y, area_w, area_h;
    int card_x, card_y, card_w, card_h;
    int prompt_x, prompt_y, prompt_w, prompt_h;
    int img_x, img_y, img_w, img_h;
    int err_x, err_y, err_w, err_h;
    int btn_x, btn_y, btn_w, btn_h;
} RcLayout;

typedef struct {
    int n;
    int max;
} Form;

/* ---- module state ------------------------------------------------------- */
static void (*rc_notify)(void);
static int rc_configured;
static int rc_dark = 1;
static char rc_sitekey[128];
static char rc_page_url[256];

static int rc_active;
static int rc_kind;
static char rc_msg[96];

static char rc_version[64];
static char rc_anchor_token[RC_TOK_MAX];
static char rc_bft[256];
static char rc_referer[1024];
static char rc_hdr_ref[1152];
static char rc_hdr_post[1216];
static char rc_cookie_jar[2048];
static char rc_cookies_hdr[2100];

static char rc_c_token[RC_TOK_MAX];
static char rc_token[RC_TOK_MAX];
static char rc_p[RC_P_MAX];
static char rc_type[32];
static char rc_mc_id[RC_ID_MAX];

static u64 rc_t0_ms;
static char rc_prompt[160];
static RcMeta rc_metas[RC_MAX_METAS];
static int rc_meta_count;
static int rc_meta_pos;
static int rc_rows;
static int rc_cols;
static int rc_tile_ids[RC_MAX_TILES];
static int rc_latest_index;
static int rc_dyn_sel[RC_MAX_SEL];
static int rc_dyn_sel_n;
static u8 rc_sel_on[RC_MAX_TILES];
static int rc_sel_n;
static int rc_mc_groups[RC_MAX_METAS][RC_MAX_TILES];
static int rc_mc_group_n[RC_MAX_METAS];
static int rc_mc_groups_n;

/* HTTP response staging (text or binary) and decoded challenge pixels.
   Dynamic challenges keep the composite grid in rc_grid_px: a click decodes
   the replacement tile into rc_pixels and paints it over the clicked cell. */
#define RC_HTTP_BUF    (320 * 1024)
static char rc_http_buf[RC_HTTP_BUF];
static int rc_http_len;
static char rc_post[32768];
static char rc_url[8192];
static u32 rc_pixels[RC_IMG_MAX_PX];
static u32 rc_grid_px[RC_IMG_MAX_PX];
static Img rc_img;

/* JSON parser state. */
static RcJ rc_j[RC_JMAX];
static int rc_jn;
static const char *rc_js;
static int rc_jlen;
static int rc_jp;

/* ---- small string / number helpers -------------------------------------- */
static int rc_len(const char *s)
{
    return s ? (int)strlen(s) : 0;
}

static void rc_copy(char *d, const char *s, int max)
{
    int i = 0;
    if (!d || max <= 0) return;
    if (s) {
        while (s[i] && i < max - 1) {
            d[i] = s[i];
            i++;
        }
    }
    d[i] = 0;
}

static void rc_cat(char *d, int *n, int max, const char *s)
{
    if (!s) return;
    while (*s && *n < max - 1) d[(*n)++] = *s++;
    d[*n] = 0;
}

static void rc_ch(char *d, int *n, int max, char c)
{
    if (*n < max - 1) {
        d[(*n)++] = c;
        d[*n] = 0;
    }
}

static int rc_findn(const char *hay, int hlen, const char *needle)
{
    int nl = rc_len(needle);
    if (!hay || nl <= 0 || hlen < nl) return -1;
    for (int i = 0; i <= hlen - nl; i++) {
        int k = 0;
        while (k < nl && hay[i + k] == needle[k]) k++;
        if (k == nl) return i;
    }
    return -1;
}

static int rc_is_b64url(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

static int rc_is_unreserved(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' ||
           c == '.' || c == '~';
}

static void rc_urlenc(char *d, int *n, int max, const char *s, int len)
{
    static const char hx[] = "0123456789ABCDEF";
    if (len < 0) len = rc_len(s);
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (rc_is_unreserved((char)c)) {
            rc_ch(d, n, max, (char)c);
        } else {
            rc_ch(d, n, max, '%');
            rc_ch(d, n, max, hx[c >> 4]);
            rc_ch(d, n, max, hx[c & 15]);
        }
    }
}

static void rc_utoa(char *out, u32 v)
{
    char tmp[16];
    int n = 0;
    if (v == 0) {
        out[0] = '0';
        out[1] = 0;
        return;
    }
    while (v) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int o = 0;
    while (n) out[o++] = tmp[--n];
    out[o] = 0;
}

static u32 rc_rng_state;
static u32 rc_rand(void)
{
    if (!rc_rng_state) {
        u64 t = timer_ms();
        u32 x = (u32)t ^ (u32)(t >> 32) ^ 0x9E3779B9u;
        rc_rng_state = x ? x : 1;
    }
    u32 x = rc_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rc_rng_state = x;
    return x;
}

static void rc_hex(char *out, int n)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) out[i] = hx[rc_rand() & 15];
    out[n] = 0;
}

static const char B64_STD[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char B64_URL[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

/* Standard or URL-safe base64.  pad_dot writes the URL-safe convention used
   by reCAPTCHA's response field ("=" becomes "."); strip_pad omits it. */
static int rc_b64(const u8 *in, int len, char *out, int max, int url,
                  int pad_dot, int strip_pad)
{
    const char *tab = url ? B64_URL : B64_STD;
    int o = 0;
    int i = 0;
    while (i + 3 <= len) {
        u32 v = ((u32)in[i] << 16) | ((u32)in[i + 1] << 8) | in[i + 2];
        if (o + 4 >= max) return 0;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = tab[(v >> 6) & 63];
        out[o++] = tab[v & 63];
        i += 3;
    }
    int rem = len - i;
    if (rem == 1) {
        u32 v = (u32)in[i] << 16;
        if (o + 4 >= max) return 0;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        if (!strip_pad) {
            out[o++] = pad_dot ? '.' : '=';
            out[o++] = pad_dot ? '.' : '=';
        }
    } else if (rem == 2) {
        u32 v = ((u32)in[i] << 16) | ((u32)in[i + 1] << 8);
        if (o + 4 >= max) return 0;
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = tab[(v >> 6) & 63];
        if (!strip_pad) out[o++] = pad_dot ? '.' : '=';
    }
    out[o] = 0;
    return o;
}

static void rc_err(const char *msg)
{
    rc_copy(rc_msg, msg, sizeof(rc_msg));
}

/* ---- JSON parser --------------------------------------------------------- */
static void rj_ws(void)
{
    while (rc_jp < rc_jlen) {
        char c = rc_js[rc_jp];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            rc_jp++;
        else
            break;
    }
}

static int rj_str_raw(void)
{
    if (rc_jp >= rc_jlen || rc_js[rc_jp] != '"') return -1;
    rc_jp++;
    int off = rc_jp;
    while (rc_jp < rc_jlen) {
        char c = rc_js[rc_jp++];
        if (c == '"') return (rc_jp - 1) - off;
        if (c == '\\') {
            if (rc_jp < rc_jlen) rc_jp++;
        }
    }
    return -1;
}

static int rj_value(int depth);

static int rj_array(int depth)
{
    if (rc_jn >= RC_JMAX) return -1;
    int idx = rc_jn++;
    RcJ *n = &rc_j[idx];
    memset(n, 0, sizeof(*n));
    n->type = 4;
    n->child = -1;
    n->next = -1;
    rc_jp++; /* [ */
    int tail = -1;
    rj_ws();
    if (rc_jp < rc_jlen && rc_js[rc_jp] == ']') {
        rc_jp++;
        return idx;
    }
    for (;;) {
        int c = rj_value(depth + 1);
        if (c < 0) return -1;
        if (tail < 0) n->child = c;
        else rc_j[tail].next = c;
        tail = c;
        n->count++;
        rj_ws();
        if (rc_jp >= rc_jlen) return -1;
        char ch = rc_js[rc_jp];
        if (ch == ',') {
            rc_jp++;
            rj_ws();
            continue;
        }
        if (ch == ']') {
            rc_jp++;
            return idx;
        }
        return -1;
    }
}

static int rj_object(int depth)
{
    if (rc_jn >= RC_JMAX) return -1;
    int idx = rc_jn++;
    RcJ *n = &rc_j[idx];
    memset(n, 0, sizeof(*n));
    n->type = 5;
    n->child = -1;
    n->next = -1;
    rc_jp++; /* { */
    rj_ws();
    if (rc_jp < rc_jlen && rc_js[rc_jp] == '}') {
        rc_jp++;
        return idx;
    }
    int tail = -1;
    for (;;) {
        rj_ws();
        if (rj_str_raw() < 0) return -1;
        rj_ws();
        if (rc_jp >= rc_jlen || rc_js[rc_jp] != ':') return -1;
        rc_jp++;
        int c = rj_value(depth + 1);
        if (c < 0) return -1;
        if (tail < 0) n->child = c;
        else rc_j[tail].next = c;
        tail = c;
        n->count++;
        rj_ws();
        if (rc_jp >= rc_jlen) return -1;
        char ch = rc_js[rc_jp];
        if (ch == ',') {
            rc_jp++;
            continue;
        }
        if (ch == '}') {
            rc_jp++;
            return idx;
        }
        return -1;
    }
}

static int rj_number(void)
{
    if (rc_jn >= RC_JMAX) return -1;
    int idx = rc_jn++;
    RcJ *n = &rc_j[idx];
    memset(n, 0, sizeof(*n));
    n->type = 2;
    n->child = -1;
    n->next = -1;
    int neg = 0;
    if (rc_jp < rc_jlen && rc_js[rc_jp] == '-') {
        neg = 1;
        rc_jp++;
    }
    i64 v = 0;
    int digits = 0;
    while (rc_jp < rc_jlen && rc_js[rc_jp] >= '0' && rc_js[rc_jp] <= '9') {
        v = v * 10 + (rc_js[rc_jp] - '0');
        rc_jp++;
        digits++;
    }
    /* ignore fractional/exponent syntax if a server ever sends it */
    if (rc_jp < rc_jlen && rc_js[rc_jp] == '.') {
        rc_jp++;
        while (rc_jp < rc_jlen && rc_js[rc_jp] >= '0' && rc_js[rc_jp] <= '9')
            rc_jp++;
    }
    if (rc_jp < rc_jlen && (rc_js[rc_jp] == 'e' || rc_js[rc_jp] == 'E')) {
        rc_jp++;
        if (rc_jp < rc_jlen && (rc_js[rc_jp] == '+' || rc_js[rc_jp] == '-'))
            rc_jp++;
        while (rc_jp < rc_jlen && rc_js[rc_jp] >= '0' && rc_js[rc_jp] <= '9')
            rc_jp++;
    }
    if (!digits) return -1;
    n->num = neg ? -v : v;
    return idx;
}

static int rj_value(int depth)
{
    if (depth > 32) return -1;
    rj_ws();
    if (rc_jp >= rc_jlen) return -1;
    char c = rc_js[rc_jp];
    if (c == '[') return rj_array(depth);
    if (c == '{') return rj_object(depth);
    if (c == '"') {
        if (rc_jn >= RC_JMAX) return -1;
        int idx = rc_jn++;
        RcJ *n = &rc_j[idx];
        memset(n, 0, sizeof(*n));
        n->type = 3;
        n->child = -1;
        n->next = -1;
        int off = rc_jp + 1;
        int len = rj_str_raw();
        if (len < 0) return -1;
        n->off = off;
        n->len = len;
        return idx;
    }
    if (c == '-' || (c >= '0' && c <= '9')) return rj_number();
    if (rc_jp + 4 <= rc_jlen && rc_js[rc_jp] == 't' &&
        rc_js[rc_jp + 1] == 'r' && rc_js[rc_jp + 2] == 'u' &&
        rc_js[rc_jp + 3] == 'e') {
        if (rc_jn >= RC_JMAX) return -1;
        int idx = rc_jn++;
        memset(&rc_j[idx], 0, sizeof(RcJ));
        rc_j[idx].type = 1;
        rc_j[idx].num = 1;
        rc_j[idx].child = rc_j[idx].next = -1;
        rc_jp += 4;
        return idx;
    }
    if (rc_jp + 5 <= rc_jlen && rc_js[rc_jp] == 'f' &&
        rc_js[rc_jp + 1] == 'a' && rc_js[rc_jp + 2] == 'l' &&
        rc_js[rc_jp + 3] == 's' && rc_js[rc_jp + 4] == 'e') {
        if (rc_jn >= RC_JMAX) return -1;
        int idx = rc_jn++;
        memset(&rc_j[idx], 0, sizeof(RcJ));
        rc_j[idx].type = 1;
        rc_j[idx].num = 0;
        rc_j[idx].child = rc_j[idx].next = -1;
        rc_jp += 5;
        return idx;
    }
    if (rc_jp + 4 <= rc_jlen && rc_js[rc_jp] == 'n' &&
        rc_js[rc_jp + 1] == 'u' && rc_js[rc_jp + 2] == 'l' &&
        rc_js[rc_jp + 3] == 'l') {
        if (rc_jn >= RC_JMAX) return -1;
        int idx = rc_jn++;
        memset(&rc_j[idx], 0, sizeof(RcJ));
        rc_j[idx].type = 0;
        rc_j[idx].child = rc_j[idx].next = -1;
        rc_jp += 4;
        return idx;
    }
    return -1;
}

/* Parse the array that starts at the first '[' in rc_http_buf. */
static int rc_j_parse(void)
{
    int start = -1;
    for (int i = 0; i < rc_http_len; i++) {
        if (rc_http_buf[i] == '[') {
            start = i;
            break;
        }
    }
    if (start < 0) return -1;
    rc_js = rc_http_buf;
    rc_jlen = rc_http_len;
    rc_jp = start;
    rc_jn = 0;
    int root = rj_value(0);
    if (root < 0) return -1;
    return root;
}

static int rj_child(int node, int idx)
{
    if (node < 0 || node >= rc_jn || idx < 0) return -1;
    int c = rc_j[node].child;
    while (c >= 0 && idx > 0) {
        c = rc_j[c].next;
        idx--;
    }
    return c;
}

static int rj_str(int node, int idx, char *out, int max)
{
    int c = rj_child(node, idx);
    if (c < 0 || rc_j[c].type != 3) return 0;
    int off = rc_j[c].off;
    int len = rc_j[c].len;
    int o = 0;
    int i = 0;
    for (; i < len && o < max - 1; i++) {
        char ch = rc_js[off + i];
        if (ch == '\\' && i + 1 < len) {
            char e = rc_js[off + ++i];
            switch (e) {
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'u':
                if (i + 4 < len) {
                    int v = 0, ok = 1;
                    for (int k = 1; k <= 4; k++) {
                        char h = rc_js[off + i + k];
                        int d;
                        if (h >= '0' && h <= '9') d = h - '0';
                        else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                        else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                        else { ok = 0; break; }
                        v = v * 16 + d;
                    }
                    if (ok) {
                        i += 4;
                        ch = (v > 0 && v < 128) ? (char)v : '?';
                    } else {
                        ch = '?';
                    }
                } else {
                    ch = '?';
                }
                break;
            default: ch = e; break;
            }
        }
        if (out) out[o++] = ch;
    }
    if (out && max > 0) {
        out[o] = 0;
        /* Report failure instead of silently handing back a truncated token. */
        if (i < len) return 0;
    }
    return 1;
}

static int rj_int(int node, int idx, int def)
{
    int c = rj_child(node, idx);
    if (c < 0 || rc_j[c].type != 2) return def;
    return (int)rc_j[c].num;
}

static int rj_is_arr(int node, int idx)
{
    int c = rj_child(node, idx);
    return c >= 0 && rc_j[c].type == 4 ? c : -1;
}

static int rj_find_rresp(int root)
{
    if (root < 0 || root >= rc_jn || rc_j[root].type != 4) return -1;
    for (int c = rc_j[root].child; c >= 0; c = rc_j[c].next) {
        if (rc_j[c].type != 4) continue;
        char tag[16];
        if (rj_str(c, 0, tag, sizeof(tag)) && strcmp(tag, "rresp") == 0)
            return c;
    }
    return -1;
}

/* ---- form body builder --------------------------------------------------- */
static void form_init(Form *f, char *buf, int max)
{
    f->n = 0;
    f->max = max;
    if (buf && max > 0) buf[0] = 0;
}

/* The buffer is always rc_post; these helpers work on it directly. */
static void form_add(Form *f, const char *key, const char *val, int enc)
{
    if (f->n > 0) rc_ch(rc_post, &f->n, f->max, '&');
    rc_cat(rc_post, &f->n, f->max, key);
    rc_ch(rc_post, &f->n, f->max, '=');
    if (enc) rc_urlenc(rc_post, &f->n, f->max, val, -1);
    else rc_cat(rc_post, &f->n, f->max, val);
}

/* ---- cookies ------------------------------------------------------------- */
static void rc_cookie_update(const char *sc)
{
    if (!sc || !sc[0]) return;
    int nl = 0;
    while (sc[nl] && sc[nl] != '=' && sc[nl] != ';' && nl < 96) nl++;
    if (nl <= 0 || sc[nl] != '=') return;
    int vl = nl + 1;
    int ve = vl;
    while (sc[ve] && sc[ve] != ';' && ve - vl < 512) ve++;
    if (ve <= vl) return;

    char old[2048];
    rc_copy(old, rc_cookie_jar, sizeof(old));
    rc_cookie_jar[0] = 0;
    int out = 0;
    const char *p = old;
    while (*p) {
        while (*p == ' ' || *p == ';') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != ';') e++;
        const char *eq = p;
        while (eq < e && *eq != '=') eq++;
        int same = (eq - p == nl && memcmp(p, sc, (size_t)nl) == 0);
        if (!same) {
            if (out > 0) rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), ';');
            if (out < (int)sizeof(rc_cookie_jar) - 1)
                rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), ' ');
            for (const char *q = p; q < e && out < (int)sizeof(rc_cookie_jar) - 1; q++)
                rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), *q);
        }
        p = *e ? e + 1 : e;
    }
    if (out > 0) {
        rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), ';');
        rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), ' ');
    }
    for (int i = 0; i < nl && out < (int)sizeof(rc_cookie_jar) - 1; i++)
        rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), sc[i]);
    rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), '=');
    for (int i = vl; i < ve && out < (int)sizeof(rc_cookie_jar) - 1; i++)
        rc_ch(rc_cookie_jar, &out, sizeof(rc_cookie_jar), sc[i]);

    /* Refresh the ready-to-send header. */
    int hn = 0;
    rc_cookies_hdr[0] = 0;
    if (rc_cookie_jar[0]) {
        rc_cat(rc_cookies_hdr, &hn, sizeof(rc_cookies_hdr), "Cookie: ");
        rc_cat(rc_cookies_hdr, &hn, sizeof(rc_cookies_hdr), rc_cookie_jar);
        rc_cat(rc_cookies_hdr, &hn, sizeof(rc_cookies_hdr), "\r\n");
    }
}

/* ---- HTTP ----------------------------------------------------------------- */
static int rc_http(const char *method, const char *url, const char *ctype,
                   const char *extra, const u8 *body, int body_len)
{
    char hdr[4096];
    int hn = 0;
    hdr[0] = 0;
    if (ctype && ctype[0]) {
        rc_cat(hdr, &hn, sizeof(hdr), "Content-Type: ");
        rc_cat(hdr, &hn, sizeof(hdr), ctype);
        rc_cat(hdr, &hn, sizeof(hdr), "\r\n");
    }
    if (extra && extra[0]) rc_cat(hdr, &hn, sizeof(hdr), extra);
    if (rc_cookies_hdr[0]) rc_cat(hdr, &hn, sizeof(hdr), rc_cookies_hdr);
    rc_cat(hdr, &hn, sizeof(hdr), "Accept-Language: en-US,en;q=0.9\r\n");

    HttpRequest req;
    req.method = method;
    req.host = 0;
    req.path = 0;
    req.headers = hn ? hdr : 0;
    req.body = body;
    req.body_len = body && body_len > 0 ? (u32)body_len : 0;
    req.out = rc_http_buf;
    req.max = (int)sizeof(rc_http_buf) - 1;
    req.timeout_ms = 15000;

    char err[64];
    int status = 0;
    int rc = net_http_request_url(url, &req, &status, err, sizeof(err));
    const char *sc = net_http_set_cookie();
    if (sc && sc[0]) rc_cookie_update(sc);
    if (rc <= 0 || status < 200 || status >= 300) {
        rc_http_len = 0;
        return -1;
    }
    rc_http_len = rc;
    return rc;
}

/* ---- protocol helpers ----------------------------------------------------- */
static void rc_build_referer(void)
{
    int n = 0;
    rc_referer[0] = 0;
    rc_cat(rc_referer, &n, sizeof(rc_referer), RC_BASE "bframe?hl=en&v=");
    rc_cat(rc_referer, &n, sizeof(rc_referer), rc_version);
    rc_cat(rc_referer, &n, sizeof(rc_referer), "&k=");
    rc_cat(rc_referer, &n, sizeof(rc_referer), rc_sitekey);
    rc_cat(rc_referer, &n, sizeof(rc_referer), "&bft=");
    rc_cat(rc_referer, &n, sizeof(rc_referer), rc_bft);

    int hn = 0;
    rc_hdr_ref[0] = 0;
    rc_cat(rc_hdr_ref, &hn, sizeof(rc_hdr_ref), "Referer: ");
    rc_cat(rc_hdr_ref, &hn, sizeof(rc_hdr_ref), rc_referer);
    rc_cat(rc_hdr_ref, &hn, sizeof(rc_hdr_ref), "\r\n");

    rc_hdr_post[0] = 0;
    hn = 0;
    rc_cat(rc_hdr_post, &hn, sizeof(rc_hdr_post), "Origin: https://www.google.com\r\n");
    rc_cat(rc_hdr_post, &hn, sizeof(rc_hdr_post), "Referer: ");
    rc_cat(rc_hdr_post, &hn, sizeof(rc_hdr_post), rc_referer);
    rc_cat(rc_hdr_post, &hn, sizeof(rc_hdr_post), "\r\n");
}

static void rc_build_site_url(char *out, int max)
{
    char scheme[8];
    int sl = 0;
    const char *p = rc_page_url;
    while (p[sl] && p[sl] != ':' && sl < 7) {
        char c = p[sl];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        scheme[sl++] = c;
    }
    scheme[sl] = 0;
    int defport = 443;
    if (strcmp(scheme, "http") == 0) defport = 80;
    if (scheme[0] == 0) {
        rc_copy(scheme, "https", sizeof(scheme));
        sl = 5;
        defport = 443;
    }
    const char *h = p;
    if (*h) {
        while (*h && *h != ':') h++;
        if (h[0] == ':' && h[1] == '/' && h[2] == '/') h += 3;
        else h = p;
    }
    char host[160];
    int hl = 0;
    while (h[hl] && h[hl] != '/' && h[hl] != ':' && h[hl] != '?' &&
           h[hl] != '#' && hl < (int)sizeof(host) - 1) {
        char c = h[hl];
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        host[hl++] = c;
    }
    host[hl] = 0;
    int port = defport;
    const char *q = h + hl;
    if (*q == ':') {
        q++;
        int pv = 0, ok = 0;
        while (*q >= '0' && *q <= '9') {
            pv = pv * 10 + (*q - '0');
            q++;
            ok = 1;
        }
        if (ok) port = pv;
    }
    char num[12];
    rc_utoa(num, (u32)port);
    int n = 0;
    out[0] = 0;
    rc_cat(out, &n, max, scheme);
    rc_cat(out, &n, max, "://");
    rc_cat(out, &n, max, host);
    rc_cat(out, &n, max, ":");
    rc_cat(out, &n, max, num);
}

static int rc_parse_version(void)
{
    int pos = rc_findn(rc_http_buf, rc_http_len, "recaptcha/releases/");
    if (pos < 0) pos = rc_findn(rc_http_buf, rc_http_len, "releases/");
    if (pos < 0) return 0;
    const char *p = rc_http_buf + pos;
    int remain = rc_http_len - pos;
    int slash = rc_findn(p, remain, "releases/");
    if (slash < 0) return 0;
    p += slash + 9;
    remain -= slash + 9;
    int n = 0;
    while (n < remain && p[n] && p[n] != '/' && p[n] != '"' &&
           p[n] != '\'' && n < (int)sizeof(rc_version) - 1)
        n++;
    if (n < 4) return 0;
    memcpy(rc_version, p, (size_t)n);
    rc_version[n] = 0;
    return 1;
}

static int rc_fetch_version(void)
{
    if (rc_version[0]) return 1;
    if (rc_http("GET", "https://www.google.com/recaptcha/api.js",
                0, 0, 0, 0) > 0) {
        if (rc_parse_version()) return 1;
    }
    /* Captured production release; api.js usually names the same version. */
    rc_copy(rc_version, "HzvUlBBhftrPtgXS-eyBM8Au", sizeof(rc_version));
    return 1;
}

static int rc_extract_anchor(void)
{
    rc_anchor_token[0] = 0;
    rc_bft[0] = 0;
    int search = 0;
    while (search < rc_http_len) {
        int pos = rc_findn(rc_http_buf + search, rc_http_len - search,
                           "recaptcha-token");
        if (pos < 0) break;
        pos += search;
        int t = pos;
        while (t > 0 && rc_http_buf[t] != '<' && rc_http_buf[t] != '>') t--;
        if (rc_http_buf[t] != '<') {
            search = pos + 15;
            continue;
        }
        int e = pos;
        while (e < rc_http_len && rc_http_buf[e] != '>') e++;
        if (e >= rc_http_len) break;
        int vp = rc_findn(rc_http_buf + t, e - t, "value=\"");
        if (vp < 0) {
            search = pos + 15;
            continue;
        }
        int start = t + vp + 7;
        int n = 0;
        while (start + n < e && rc_http_buf[start + n] != '"' &&
               n < (int)sizeof(rc_anchor_token) - 1) {
            rc_anchor_token[n] = rc_http_buf[start + n];
            n++;
        }
        rc_anchor_token[n] = 0;
        if (n >= 16) break;
        rc_anchor_token[0] = 0;
        search = pos + 15;
    }
    if (!rc_anchor_token[0]) return 0;

    int bpos = rc_findn(rc_http_buf, rc_http_len, "0dAIVhk");
    if (bpos >= 0) {
        int bn = 0;
        while (bpos + bn < rc_http_len &&
               rc_is_b64url(rc_http_buf[bpos + bn]) &&
               bn < (int)sizeof(rc_bft) - 1) {
            rc_bft[bn] = rc_http_buf[bpos + bn];
            bn++;
        }
        rc_bft[bn] = 0;
    }
    if (rc_len(rc_bft) < 20) {
        int bn = 0;
        rc_cat(rc_bft, &bn, sizeof(rc_bft), "0dAIVhkDE");
        char hx[20];
        rc_hex(hx, 16);
        rc_cat(rc_bft, &bn, sizeof(rc_bft), hx);
    }
    return 1;
}

static int rc_do_anchor(void)
{
    char co_raw[128];
    int cl = 0;
    co_raw[0] = 0;
    rc_build_site_url(co_raw, sizeof(co_raw));
    cl = rc_len(co_raw);
    char b64[192];
    /* reCAPTCHA's co: URL-safe base64 with '=' replaced by '.'. */
    if (!rc_b64((const u8 *)co_raw, cl, b64, sizeof(b64), 1, 1, 0)) return 0;
    char cb[20];
    rc_hex(cb, 16);

    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "anchor?ar=1&k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&co=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), b64, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&hl=en&v=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_version, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&theme=");
    rc_cat(rc_url, &un, sizeof(rc_url), rc_dark ? "dark" : "light");
    rc_cat(rc_url, &un, sizeof(rc_url),
           "&size=normal&sa=action&anchor-ms=20000&execute-ms=30000&cb=");
    rc_cat(rc_url, &un, sizeof(rc_url), cb);

    if (rc_http("GET", rc_url, 0, 0, 0, 0) <= 0) return 0;
    return rc_extract_anchor();
}

static void rc_pb_varint(u8 *buf, int *n, u32 v)
{
    for (;;) {
        u8 b = (u8)(v & 0x7f);
        v >>= 7;
        if (v) {
            buf[(*n)++] = (u8)(b | 0x80);
        } else {
            buf[(*n)++] = b;
            return;
        }
    }
}

static void rc_pb_field(u8 *buf, int *n, int field, const char *data, int len)
{
    if (len < 0) len = rc_len(data);
    rc_pb_varint(buf, n, (u32)((field << 3) | 2));
    rc_pb_varint(buf, n, (u32)len);
    memcpy(buf + *n, data, (size_t)len);
    *n += len;
}

static int rc_do_reload(void)
{
    u8 pb[4096];
    int pn = 0;
    rc_pb_field(pb, &pn, 1, rc_version, -1);
    rc_pb_field(pb, &pn, 2, rc_anchor_token, -1);
    rc_pb_field(pb, &pn, 6, "fi", 2);
    rc_pb_field(pb, &pn, 14, rc_sitekey, -1);

    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "reload?k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);

    if (rc_http("POST", rc_url, "application/x-protobuffer", rc_hdr_post,
                pb, pn) <= 0)
        return 0;
    int root = rc_j_parse();
    return root >= 0 ? root : -1;
}

/* ---- metadata and challenge setup ---------------------------------------- */
static void rc_set_prompt(const char *id, const char *label)
{
    const char *m = 0;
    if (id) {
        if (strcmp(id, "/m/0pg52") == 0) m = "Select all images with taxis";
        else if (strcmp(id, "/m/01bjv") == 0) m = "Select all images with buses";
        else if (strcmp(id, "/m/02yvhj") == 0) m = "Select all images with school buses";
        else if (strcmp(id, "/m/04_sv") == 0) m = "Select all images with motorcycles";
        else if (strcmp(id, "/m/013xlm") == 0) m = "Select all images with tractors";
        else if (strcmp(id, "/m/01jk_4") == 0) m = "Select all images with chimneys";
        else if (strcmp(id, "/m/014xcs") == 0) m = "Select all images with crosswalks";
        else if (strcmp(id, "/m/015qff") == 0) m = "Select all images with traffic lights";
        else if (strcmp(id, "/m/0199g") == 0) m = "Select all images with bicycles";
        else if (strcmp(id, "/m/015qbp") == 0) m = "Select all images with parking meters";
        else if (strcmp(id, "/m/0k4j") == 0) m = "Select all images with cars";
        else if (strcmp(id, "/m/015kr") == 0) m = "Select all images with bridges";
        else if (strcmp(id, "/m/019jd") == 0) m = "Select all images with boats";
        else if (strcmp(id, "/m/0cdl1") == 0) m = "Select all images with palm trees";
        else if (strcmp(id, "/m/09d_r") == 0) m = "Select all images with mountains or hills";
        else if (strcmp(id, "/m/01pns0") == 0) m = "Select all images with fire hydrants";
        else if (strcmp(id, "/m/01lynh") == 0) m = "Select all images with stairs";
    }
    if (m) {
        rc_copy(rc_prompt, m, sizeof(rc_prompt));
        return;
    }
    if (label && label[0]) {
        int n = 0;
        rc_prompt[0] = 0;
        rc_cat(rc_prompt, &n, sizeof(rc_prompt), "Select all images with ");
        char first = label[0];
        if (first >= 'A' && first <= 'Z') first = (char)(first + 32);
        rc_ch(rc_prompt, &n, sizeof(rc_prompt), first);
        rc_cat(rc_prompt, &n, sizeof(rc_prompt), label + 1);
        if (strcmp(label, "bus") == 0) {
            rc_copy(rc_prompt, "Select all images with buses", sizeof(rc_prompt));
        } else {
            int l = rc_len(rc_prompt);
            if (l > 0 && rc_prompt[l - 1] != 's' && n < (int)sizeof(rc_prompt) - 1)
                rc_ch(rc_prompt, &n, sizeof(rc_prompt), 's');
        }
        return;
    }
    rc_copy(rc_prompt, "Select all matching images", sizeof(rc_prompt));
}

static int rc_parse_meta(int node, RcMeta *m)
{
    if (node < 0 || node >= rc_jn || rc_j[node].type != 4) return 0;
    memset(m, 0, sizeof(*m));
    rj_str(node, 0, m->id, sizeof(m->id));
    rj_str(node, 6, m->label, sizeof(m->label));
    m->rows = rj_int(node, 3, 0);
    m->cols = rj_int(node, 4, 0);
    if (m->rows < 1) m->rows = 1;
    if (m->cols < 1) m->cols = 1;
    if (m->rows > 6) m->rows = 6;
    if (m->cols > 6) m->cols = 6;
    if (m->rows * m->cols > RC_MAX_TILES)
        m->cols = RC_MAX_TILES / m->rows;
    if (m->cols < 1) m->cols = 1;
    return m->rows > 0 && m->cols > 0;
}

static int rc_find_meta_in_pmeta(int pmeta, int want_idx)
{
    if (pmeta < 0 || rc_j[pmeta].type != 4) return -1;
    int c = rj_child(pmeta, want_idx);
    if (c >= 0 && rc_j[c].type == 4) return c;
    for (int i = 0; i < rc_j[pmeta].count; i++) {
        c = rj_child(pmeta, i);
        if (c >= 0 && rc_j[c].type == 4) {
            /* a meta is an array whose first entry is a string id */
            int c0 = rj_child(c, 0);
            if (c0 >= 0 && rc_j[c0].type == 3) return c;
        }
    }
    return -1;
}

static void rc_clear_selection(void)
{
    rc_sel_n = 0;
    memset(rc_sel_on, 0, sizeof(rc_sel_on));
}

static int rc_apply_rresp(int root)
{
    if (root < 0 || root >= rc_jn || rc_j[root].type != 4) return 0;
    char tok[RC_TOK_MAX];
    if (!rj_str(root, 1, tok, sizeof(tok)) || !tok[0]) return 0;
    rc_copy(rc_c_token, tok, sizeof(rc_c_token));
    rc_token[0] = 0;
    rc_type[0] = 0;
    rj_str(root, 5, rc_type, sizeof(rc_type));
    rj_str(root, 9, rc_p, sizeof(rc_p));
    int pmeta = rj_is_arr(root, 4);
    rc_msg[0] = 0;
    rc_clear_selection();
    rc_dyn_sel_n = 0;
    rc_mc_groups_n = 0;
    rc_meta_count = 0;
    rc_meta_pos = 0;
    rc_t0_ms = timer_ms();

    if (strcmp(rc_type, "dynamic") == 0 || strcmp(rc_type, "imageselect") == 0) {
        RcMeta m;
        int mn = rc_find_meta_in_pmeta(pmeta, 1);
        if (mn < 0 || !rc_parse_meta(mn, &m)) return 0;
        rc_kind = strcmp(rc_type, "dynamic") == 0 ? RC_KIND_DYNAMIC : RC_KIND_STATIC;
        rc_rows = m.rows;
        rc_cols = m.cols;
        rc_set_prompt(m.id, m.label);
        serial_write("rc: challenge type=");
        serial_write(rc_type);
        serial_write(" prompt=");
        serial_write(rc_prompt);
        serial_write("\r\n");
        int tiles = rc_rows * rc_cols;
        if (tiles > RC_MAX_TILES) tiles = RC_MAX_TILES;
        for (int i = 0; i < tiles; i++) rc_tile_ids[i] = i;
        rc_latest_index = tiles - 1;
        return 1;
    }
    if (strcmp(rc_type, "multicaptcha") == 0) {
        if (pmeta < 0) return 0;
        int p5 = rj_is_arr(pmeta, 5);
        if (p5 < 0) return 0;
        int first = rj_child(p5, 0);
        int list = -1;
        if (first >= 0 && rc_j[first].type == 4) {
            int f0 = rj_child(first, 0);
            if (f0 >= 0 && rc_j[f0].type == 4) list = first;
            else list = p5;
        } else {
            list = p5;
        }
        if (list < 0) return 0;
        int count = 0;
        for (int c = rc_j[list].child; c >= 0 && count < RC_MAX_METAS;
             c = rc_j[c].next) {
            if (rc_j[c].type != 4) continue;
            RcMeta m;
            if (rc_parse_meta(c, &m)) {
                rc_metas[count++] = m;
            }
        }
        if (count <= 0) return 0;
        rc_kind = RC_KIND_MULTI;
        rc_meta_count = count;
        rc_meta_pos = 0;
        rc_rows = rc_metas[0].rows;
        rc_cols = rc_metas[0].cols;
        rc_set_prompt(rc_metas[0].id, rc_metas[0].label);
        serial_write("rc: challenge type=");
        serial_write(rc_type);
        serial_write(" prompt=");
        serial_write(rc_prompt);
        serial_write(" rounds=");
        char num[16];
        rc_utoa(num, (u32)count);
        serial_write(num);
        serial_write("\r\n");
        rc_copy(rc_mc_id, "2", sizeof(rc_mc_id));
        return 1;
    }
    return 0;
}

static int rc_decode_into(Img *out)
{
    if (rc_http_len <= 0 || !out) return 0;
    if (!img_decode((const u8 *)rc_http_buf, rc_http_len, rc_pixels,
                    RC_IMG_MAX_PX, out))
        return 0;
    return out->w > 0 && out->h > 0 && out->px != 0;
}

static int rc_decode_current(void)
{
    Img tmp;
    rc_img.w = 0;
    rc_img.h = 0;
    rc_img.px = 0;
    if (!rc_decode_into(&tmp)) return 0;
    rc_img = tmp;
    return 1;
}

static int rc_fetch_dynamic_first(void)
{
    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "payload?p=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_p, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (rc_http("GET", rc_url, 0, rc_hdr_ref, 0, 0) <= 0) return 0;
    Img tmp;
    if (!rc_decode_into(&tmp)) return 0;
    int px = tmp.w * tmp.h;
    if (px > RC_IMG_MAX_PX) px = RC_IMG_MAX_PX;
    memcpy(rc_grid_px, tmp.px, (size_t)px * sizeof(u32));
    rc_img = tmp;
    rc_img.px = rc_grid_px;
    return 1;
}

/* Paint a replacement tile image over one cell of the dynamic grid. */
static void rc_composite_tile(const Img *rep, int pos)
{
    if (!rep || rep->w <= 0 || rep->h <= 0 || !rep->px) return;
    if (rc_rows < 1 || rc_cols < 1) return;
    if (rc_img.w <= 0 || rc_img.h <= 0 || !rc_img.px) return;
    if (pos < 0 || pos >= rc_rows * rc_cols) return;
    int col = pos % rc_cols;
    int row = pos / rc_cols;
    int gw = rc_img.w, gh = rc_img.h;
    int x0 = col * gw / rc_cols;
    int x1 = (col + 1) * gw / rc_cols;
    int y0 = row * gh / rc_rows;
    int y1 = (row + 1) * gh / rc_rows;
    int tw = x1 - x0, th = y1 - y0;
    if (tw <= 0 || th <= 0) return;
    for (int y = 0; y < th; y++) {
        int sy = y * rep->h / th;
        if (sy >= rep->h) sy = rep->h - 1;
        for (int x = 0; x < tw; x++) {
            int sx = x * rep->w / tw;
            if (sx >= rep->w) sx = rep->w - 1;
            rc_img.px[(y0 + y) * gw + (x0 + x)] = rep->px[sy * rep->w + sx];
        }
    }
}

static int rc_fetch_multi_first(void)
{
    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "payload?c=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_c_token, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (rc_http("GET", rc_url, 0, rc_hdr_ref, 0, 0) <= 0) return 0;
    return rc_decode_current();
}

static int rc_fetch_payload_for(int kind)
{
    if (kind == RC_KIND_MULTI) return rc_fetch_multi_first();
    return rc_fetch_dynamic_first();
}

/* Elapsed milliseconds since the current challenge loaded.  The server
   expects t and ct on challenge POSTs. */
static void rc_timing(char *t, int tmax, char *ct, int ctmax)
{
    u64 now = timer_ms();
    u32 ms = now >= rc_t0_ms ? (u32)(now - rc_t0_ms) : 0;
    char num[16];
    rc_utoa(num, ms);
    int n = 0;
    t[0] = 0;
    rc_cat(t, &n, tmax, num);
    n = 0;
    ct[0] = 0;
    rc_cat(ct, &n, ctmax, num);
}

/* ---- challenge interaction ----------------------------------------------- */
static int rc_dynamic_select(int pos)
{
    int tiles = rc_rows * rc_cols;
    if (pos < 0 || pos >= tiles || pos >= RC_MAX_TILES) return 0;
    if (rc_dyn_sel_n >= RC_MAX_SEL) return 0;
    int real = rc_tile_ids[pos];
    char ds[32];
    int dn = 0;
    ds[0] = 0;
    rc_ch(ds, &dn, sizeof(ds), '[');
    char num[16];
    rc_utoa(num, (u32)real);
    rc_cat(ds, &dn, sizeof(ds), num);
    rc_ch(ds, &dn, sizeof(ds), ']');

    char tbuf[16], ctbuf[16];
    rc_timing(tbuf, sizeof(tbuf), ctbuf, sizeof(ctbuf));
    Form f;
    form_init(&f, rc_post, sizeof(rc_post));
    form_add(&f, "v", rc_version, 1);
    form_add(&f, "c", rc_c_token, 1);
    form_add(&f, "ds", ds, 1);
    form_add(&f, "t", tbuf, 1);
    form_add(&f, "ct", ctbuf, 1);

    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "replaceimage?k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (rc_http("POST", rc_url, "application/x-www-form-urlencoded;charset=utf-8",
                rc_hdr_post, (const u8 *)rc_post, f.n) <= 0) {
        rc_err("Network error. Try again.");
        return 0;
    }
    int root = rc_j_parse();
    char tok[RC_TOK_MAX], pbuf[RC_P_MAX], idbuf[RC_ID_MAX];
    if (root < 0 || !rj_str(root, 1, tok, sizeof(tok)) || !tok[0] ||
        !rj_str(root, 5, pbuf, sizeof(pbuf)) || !pbuf[0]) {
        rc_err("Could not update the challenge. Try again.");
        return 0;
    }
    idbuf[0] = 0;
    int idarr = rj_is_arr(root, 2);
    if (idarr >= 0) rj_str(idarr, 0, idbuf, sizeof(idbuf));
    if (!idbuf[0]) {
        rc_err("Could not update the challenge. Try again.");
        return 0;
    }
    rc_copy(rc_c_token, tok, sizeof(rc_c_token));
    rc_copy(rc_p, pbuf, sizeof(rc_p));
    rc_dyn_sel[rc_dyn_sel_n++] = real;
    rc_latest_index++;
    rc_tile_ids[pos] = rc_latest_index;

    un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "payload?p=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_p, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&id=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), idbuf, -1);
    if (rc_http("GET", rc_url, 0, rc_hdr_ref, 0, 0) <= 0) {
        rc_err("Could not load challenge image.");
        return 0;
    }
    Img rep;
    if (!rc_decode_into(&rep)) {
        rc_err("Could not load challenge image.");
        return 0;
    }
    rc_composite_tile(&rep, pos);
    serial_write("rc: dynamic sel real=");
    rc_utoa(num, (u32)real);
    serial_write(num);
    serial_write("\r\n");
    rc_msg[0] = 0;
    return 1;
}

static int rc_submit_verify(void);

static void rc_copy_current_group(void)
{
    int g = rc_meta_pos;
    if (g < 0 || g >= RC_MAX_METAS) return;
    int tiles = rc_rows * rc_cols;
    if (tiles > RC_MAX_TILES) tiles = RC_MAX_TILES;
    int n = 0;
    for (int i = 0; i < tiles; i++)
        if (rc_sel_on[i]) rc_mc_groups[g][n++] = i;
    /* reCAPTCHA expects each round's tile indices in ascending order.
       Sending them in click order makes the server reject the answer and
       issue another challenge, which looks like endless rounds. */
    for (int i = 1; i < n; i++) {
        int v = rc_mc_groups[g][i];
        int j = i - 1;
        while (j >= 0 && rc_mc_groups[g][j] > v) {
            rc_mc_groups[g][j + 1] = rc_mc_groups[g][j];
            j--;
        }
        rc_mc_groups[g][j + 1] = v;
    }
    rc_mc_group_n[g] = n;
    if (g + 1 > rc_mc_groups_n) rc_mc_groups_n = g + 1;
}

static int rc_multi_next(void)
{
    rc_copy_current_group();
    if (rc_meta_pos + 1 >= rc_meta_count) {
        return rc_submit_verify();
    }

    int g = rc_meta_pos;
    int gn = rc_mc_group_n[g];
    char ds[512];
    int dn = 0;
    ds[0] = 0;
    rc_ch(ds, &dn, sizeof(ds), '[');
    rc_ch(ds, &dn, sizeof(ds), '[');
    for (int i = 0; i < gn; i++) {
        if (i) rc_ch(ds, &dn, sizeof(ds), ',');
        char num[16];
        rc_utoa(num, (u32)rc_mc_groups[g][i]);
        rc_cat(ds, &dn, sizeof(ds), num);
    }
    rc_ch(ds, &dn, sizeof(ds), ']');
    rc_ch(ds, &dn, sizeof(ds), ']');

    char tbuf[16], ctbuf[16];
    rc_timing(tbuf, sizeof(tbuf), ctbuf, sizeof(ctbuf));
    Form f;
    form_init(&f, rc_post, sizeof(rc_post));
    form_add(&f, "v", rc_version, 1);
    form_add(&f, "c", rc_c_token, 1);
    form_add(&f, "ds", ds, 1);
    form_add(&f, "t", tbuf, 1);
    form_add(&f, "ct", ctbuf, 1);

    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "replaceimage?k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (rc_http("POST", rc_url, "application/x-www-form-urlencoded;charset=utf-8",
                rc_hdr_post, (const u8 *)rc_post, f.n) <= 0) {
        rc_err("Network error. Try again.");
        return 0;
    }
    int root = rc_j_parse();
    char tok[RC_TOK_MAX], newp[RC_P_MAX];
    if (root < 0 || !rj_str(root, 1, tok, sizeof(tok)) || !tok[0] ||
        !rj_str(root, 5, newp, sizeof(newp)) || !newp[0]) {
        rc_err("Could not start the next round. Try again.");
        return 0;
    }
    char old_p[RC_P_MAX], old_id[RC_ID_MAX], new_id[RC_ID_MAX];
    rc_copy(old_p, rc_p, sizeof(old_p));
    rc_copy(old_id, rc_mc_id, sizeof(old_id));
    new_id[0] = 0;
    int idarr = rj_is_arr(root, 2);
    if (idarr >= 0) rj_str(idarr, 0, new_id, sizeof(new_id));
    rc_copy(rc_c_token, tok, sizeof(rc_c_token));
    rc_copy(rc_p, newp, sizeof(rc_p));
    rc_copy(rc_mc_id, new_id, sizeof(rc_mc_id));

    un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "payload?p=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), old_p, -1);
    rc_cat(rc_url, &un, sizeof(rc_url), "&k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (old_id[0]) {
        rc_cat(rc_url, &un, sizeof(rc_url), "&id=");
        rc_urlenc(rc_url, &un, sizeof(rc_url), old_id, -1);
    }
    if (rc_http("GET", rc_url, 0, rc_hdr_ref, 0, 0) <= 0 ||
        !rc_decode_current()) {
        rc_err("Could not load challenge image.");
        return 0;
    }
    rc_meta_pos++;
    rc_rows = rc_metas[rc_meta_pos].rows;
    rc_cols = rc_metas[rc_meta_pos].cols;
    rc_t0_ms = timer_ms();
    rc_set_prompt(rc_metas[rc_meta_pos].id, rc_metas[rc_meta_pos].label);
    serial_write("rc: multi round ");
    char rnum[16];
    rc_utoa(rnum, (u32)rc_meta_pos);
    serial_write(rnum);
    serial_write(" prompt=");
    serial_write(rc_prompt);
    serial_write("\r\n");
    rc_clear_selection();
    rc_msg[0] = 0;
    return 1;
}

static int rc_build_response_json(char *out, int max)
{
    int n = 0;
    out[0] = 0;
    rc_cat(out, &n, max, "{\"response\":[");
    if (rc_kind == RC_KIND_DYNAMIC) {
        for (int i = 0; i < rc_dyn_sel_n; i++) {
            if (i) rc_ch(out, &n, max, ',');
            char num[16];
            rc_utoa(num, (u32)rc_dyn_sel[i]);
            rc_cat(out, &n, max, num);
        }
    } else if (rc_kind == RC_KIND_MULTI) {
        for (int g = 0; g < rc_mc_groups_n; g++) {
            if (g) rc_ch(out, &n, max, ',');
            rc_ch(out, &n, max, '[');
            for (int i = 0; i < rc_mc_group_n[g]; i++) {
                if (i) rc_ch(out, &n, max, ',');
                char num[16];
                rc_utoa(num, (u32)rc_mc_groups[g][i]);
                rc_cat(out, &n, max, num);
            }
            rc_ch(out, &n, max, ']');
        }
    } else {
        int tiles = rc_rows * rc_cols;
        if (tiles > RC_MAX_TILES) tiles = RC_MAX_TILES;
        int first = 1;
        for (int i = 0; i < tiles; i++) {
            if (!rc_sel_on[i]) continue;
            if (!first) rc_ch(out, &n, max, ',');
            first = 0;
            char num[16];
            rc_utoa(num, (u32)i);
            rc_cat(out, &n, max, num);
        }
    }
    rc_cat(out, &n, max, "],\"e\":\"\"}");
    return n;
}

static int rc_submit_verify(void)
{
    char json[4096];
    int jn = rc_build_response_json(json, sizeof(json));
    serial_write("rc: verify json=");
    serial_write(json);
    serial_write("\r\n");
    if (jn <= 0) {
        rc_err("Nothing selected.");
        return 0;
    }
    char resp[8192];
    if (!rc_b64((const u8 *)json, jn, resp, sizeof(resp), 1, 1, 0)) {
        rc_err("Verification failed. Try again.");
        return 0;
    }

    char tbuf[16], ctbuf[16];
    rc_timing(tbuf, sizeof(tbuf), ctbuf, sizeof(ctbuf));
    Form f;
    form_init(&f, rc_post, sizeof(rc_post));
    form_add(&f, "v", rc_version, 1);
    form_add(&f, "c", rc_c_token, 1);
    form_add(&f, "response", resp, 1);
    form_add(&f, "t", tbuf, 1);
    form_add(&f, "ct", ctbuf, 1);

    int un = 0;
    rc_url[0] = 0;
    rc_cat(rc_url, &un, sizeof(rc_url), RC_BASE "userverify?k=");
    rc_urlenc(rc_url, &un, sizeof(rc_url), rc_sitekey, -1);
    if (rc_http("POST", rc_url, "application/x-www-form-urlencoded;charset=utf-8",
                rc_hdr_post, (const u8 *)rc_post, f.n) <= 0) {
        rc_err("Verification failed. Please try again.");
        return 0;
    }
    int root = rc_j_parse();
    if (root < 0) {
        rc_err("Verification failed. Please try again.");
        return 0;
    }
    int okflag = rj_int(root, 2, 0);
    serial_write("rc: verify ok=");
    char num[16];
    rc_utoa(num, (u32)(okflag < 0 ? 0 : okflag));
    serial_write(num);
    serial_write(" t=");
    serial_write(tbuf);
    serial_write("\r\n");
    char tok[RC_TOK_MAX];
    if (okflag == 1 && rj_str(root, 1, tok, sizeof(tok)) && tok[0]) {
        rc_copy(rc_token, tok, sizeof(rc_token));
        rc_active = 0;
        rc_kind = RC_KIND_NONE;
        rc_msg[0] = 0;
        rc_dyn_sel_n = 0;
        rc_clear_selection();
        void (*hook)(void) = rc_notify;
        if (hook) hook();
        return 1;
    }
    int nested = rj_find_rresp(root);
    if (nested >= 0) {
        char ntype[32];
        ntype[0] = 0;
        rj_str(nested, 5, ntype, sizeof(ntype));
        serial_write("rc: nested rresp type=");
        serial_write(ntype);
        serial_write("\r\n");
        if (!rc_apply_rresp(nested)) {
            rc_err("Could not start the next challenge.");
            return 0;
        }
        if (!rc_fetch_payload_for(rc_kind)) {
            rc_err("Could not load challenge image.");
            return 0;
        }
        rc_active = 1;
        rc_msg[0] = 0;
        return 1;
    }
    rc_err("Verification failed. Please try again.");
    return 0;
}

/* ---- layout, painting and hit testing ------------------------------------ */
static int rc_text_lh(const FontDef *f)
{
    int lh = f ? (int)f->line_height : 18;
    return lh < 12 ? 18 : lh;
}

static void rc_layout(int x, int y, int w, int h, int scale, RcLayout *L)
{
    if (scale < 60) scale = 60;
    if (scale > 160) scale = 160;
    #define SV(v) (((v) * scale + 50) / 100)
    memset(L, 0, sizeof(*L));
    L->area_x = x;
    L->area_y = y;
    L->area_w = w;
    L->area_h = h;

    int pad = SV(18);
    if (pad < 8) pad = 8;
    int card_w = w - SV(24);
    if (card_w > SV(420)) card_w = SV(420);
    if (card_w < 120) card_w = w - SV(8);
    if (card_w < 120) card_w = 120;
    int inner = card_w - SV(32);
    if (inner < 40) inner = 40;

    int gap = SV(10);
    if (gap < 5) gap = 5;
    int btn_h = SV(38);
    if (btn_h < 26) btn_h = 26;
    int prompt_h = rc_text_lh(&g_font_ui15) * 2 + SV(8);
    int err_h = rc_msg[0] ? rc_text_lh(&g_font_ui13) + SV(4) : 0;

    int fixed = pad * 2 + prompt_h + gap * 3 + btn_h +
                (err_h ? err_h : 0);
    int max_img = h - fixed - SV(12);
    if (max_img < SV(120)) max_img = SV(120);
    int side = inner;
    if (side > SV(320)) side = SV(320);
    if (side > max_img) side = max_img;
    if (side < 80) side = 80;
    if (side > inner) side = inner;

    int img_w = side, img_h = side;
    if (rc_img.w > 0 && rc_img.h > 0 && rc_img.w != rc_img.h) {
        /* Fit preserving the server image's aspect inside the square. */
        int iw = rc_img.w, ih = rc_img.h;
        if (iw > ih) img_h = side * ih / iw;
        else img_w = side * iw / ih;
        if (img_w < 1) img_w = 1;
        if (img_h < 1) img_h = 1;
    }

    int card_h = fixed + img_h;
    if (card_h > h) card_h = h;

    int card_x = x + (w - card_w) / 2;
    if (card_x < x) card_x = x;
    int card_y = y + (h - card_h) / 2;
    if (card_y < y) card_y = y;
    if (card_y + card_h > y + h) card_y = y + h - card_h;
    if (card_y < y) card_y = y;

    L->card_x = card_x;
    L->card_y = card_y;
    L->card_w = card_w;
    L->card_h = card_h;

    int cy = card_y + pad;
    L->prompt_x = card_x + SV(16);
    L->prompt_y = cy;
    L->prompt_w = card_w - SV(32);
    if (L->prompt_w < 20) L->prompt_w = 20;
    L->prompt_h = prompt_h;
    cy += prompt_h + gap;

    L->img_x = card_x + (card_w - img_w) / 2;
    L->img_y = cy;
    L->img_w = img_w;
    L->img_h = img_h;
    cy += img_h;

    if (err_h) {
        cy += gap;
        L->err_x = L->prompt_x;
        L->err_y = cy;
        L->err_w = L->prompt_w;
        L->err_h = err_h;
        cy += err_h;
    }
    cy += gap;

    int bw = SV(110);
    if (bw > card_w - SV(32)) bw = card_w - SV(32);
    if (bw < 60) bw = 60;
    L->btn_x = card_x + card_w - pad - bw;
    L->btn_y = cy;
    L->btn_w = bw;
    L->btn_h = btn_h;
    #undef SV
}

static int rc_prompt_lines(char lines[2][160], int maxw, int *line_h)
{
    int lh = rc_text_lh(&g_font_ui15);
    *line_h = lh;
    lines[0][0] = 0;
    lines[1][0] = 0;
    if (!rc_prompt[0]) return 0;

    const char *p = rc_prompt;
    int li = 0, n = 0, out = 0;
    while (*p && li < 2) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *ws = p;
        while (*p && *p != ' ') p++;
        int wl = (int)(p - ws);
        if (wl > 150) wl = 150;

        char cand[160];
        int cn = 0;
        for (int i = 0; i < n; i++) cand[cn++] = lines[li][i];
        if (n > 0) cand[cn++] = ' ';
        for (int i = 0; i < wl && cn < 159; i++) cand[cn++] = ws[i];
        cand[cn] = 0;
        int cw = gfx_text_width ? gfx_text_width(&g_font_ui15, cand, 0)
                                : cn * 7;

        if (n > 0 && cw > maxw) {
            lines[li][n] = 0;
            out = li + 1;
            li++;
            if (li >= 2) break;
            n = 0;
            for (int i = 0; i < wl && n < 159; i++) lines[li][n++] = ws[i];
            lines[li][n] = 0;
        } else {
            for (int i = 0; i < cn && i < 159; i++) lines[li][i] = cand[i];
            n = cn;
            lines[li][n] = 0;
        }
    }
    if (n > 0 && li < 2) {
        lines[li][n] = 0;
        out = li + 1;
    }
    return out;
}

static int rc_button_enabled(void)
{
    if (rc_kind == RC_KIND_DYNAMIC) return rc_img.w > 0 && rc_img.h > 0;
    if (rc_kind == RC_KIND_MULTI) return rc_img.w > 0 && rc_img.h > 0;
    if (rc_kind == RC_KIND_STATIC) return rc_sel_n > 0;
    return 0;
}

static void rc_paint_tile_grid(const RcLayout *L)
{
    if (rc_rows < 1 || rc_cols < 1) return;
    int tw = L->img_w / rc_cols;
    int th = L->img_h / rc_rows;
    if (tw < 1 || th < 1) return;

    int tiles = rc_rows * rc_cols;
    if (tiles > RC_MAX_TILES) tiles = RC_MAX_TILES;

    /* Selection tint for multicaptcha / static grids. */
    if (rc_kind == RC_KIND_MULTI || rc_kind == RC_KIND_STATIC) {
        for (int i = 0; i < tiles; i++) {
            if (!rc_sel_on[i]) continue;
            int col = i % rc_cols, row = i / rc_cols;
            int tx = L->img_x + col * tw;
            int ty = L->img_y + row * th;
            gfx_fill_rect_a(tx + 1, ty + 1, tw - 2, th - 2, 0x4285F4, 92);
            gfx_fill_rect_a(tx, ty, tw, 2, 0x4285F4, 235);
            gfx_fill_rect_a(tx, ty + th - 2, tw, 2, 0x4285F4, 235);
            gfx_fill_rect_a(tx, ty, 2, th, 0x4285F4, 235);
            gfx_fill_rect_a(tx + tw - 2, ty, 2, th, 0x4285F4, 235);
        }
    }
    /* Subtle grid separators. */
    for (int c = 1; c < rc_cols; c++) {
        int lx = L->img_x + c * tw;
        gfx_fill_rect_a(lx - 1, L->img_y, 2, L->img_h, 0xFFFFFF, 120);
    }
    for (int r = 1; r < rc_rows; r++) {
        int ly = L->img_y + r * th;
        gfx_fill_rect_a(L->img_x, ly - 1, L->img_w, 2, 0xFFFFFF, 120);
    }
}

void recaptcha_paint(int x, int y, int w, int h, int scale)
{
    if (!rc_active || w <= 0 || h <= 0) return;
    RcLayout L;
    rc_layout(x, y, w, h, scale, &L);

    gfx_set_clip(x, y, w, h);
    gfx_fill_rect_a(x, y, w, h, 0x000000, 130);

    u32 card_bg = rc_dark ? 0x222222 : 0xFFFFFF;
    u32 card_bd = rc_dark ? 0x5F6368 : 0xD3D3D3;
    u32 ink = rc_dark ? 0xFFFFFF : 0x202124;
    int rad = (24 * scale + 50) / 100;
    if (rad < 8) rad = 8;
    gfx_panel(L.card_x, L.card_y, L.card_w, L.card_h, rad,
              card_bg, 255, card_bd, 255);

    /* Prompt, wrapped to at most two centered lines. */
    char lines[2][160];
    int line_h = 18;
    int nlines = rc_prompt_lines(lines, L.prompt_w, &line_h);
    int text_top = L.prompt_y + (L.prompt_h - nlines * line_h) / 2;
    if (text_top < L.prompt_y) text_top = L.prompt_y;
    for (int i = 0; i < nlines && i < 2; i++) {
        int lw = gfx_text_width ? gfx_text_width(&g_font_ui15, lines[i], 0)
                                : (int)strlen(lines[i]) * 7;
        int tx = L.prompt_x + (L.prompt_w - lw) / 2;
        if (tx < L.prompt_x) tx = L.prompt_x;
        int baseline = text_top + i * line_h + (int)g_font_ui15.ascent;
        if (gfx_text) gfx_text(&g_font_ui15, tx, baseline, lines[i], ink, 255, 0);
    }

    /* Challenge image. */
    if (rc_img.w > 0 && rc_img.h > 0 && rc_img.px && gfx_blit_scaled) {
        RvImage rv;
        rv.width = (u32)rc_img.w;
        rv.height = (u32)rc_img.h;
        rv.pixels = rc_img.px;
        gfx_blit_scaled(&rv, L.img_x, L.img_y, L.img_w, L.img_h);
        rc_paint_tile_grid(&L);
    }

    if (rc_msg[0] && gfx_text) {
        int lw = gfx_text_width ? gfx_text_width(&g_font_ui13, rc_msg, 0)
                                : (int)strlen(rc_msg) * 7;
        int tx = L.err_x + (L.err_w - lw) / 2;
        if (tx < L.err_x) tx = L.err_x;
        int baseline = L.err_y + (L.err_h - rc_text_lh(&g_font_ui13)) / 2 +
                       (int)g_font_ui13.ascent;
        gfx_text(&g_font_ui13, tx, baseline, rc_msg, 0xEA4335, 255, 0);
    }

    /* Verify button. */
    int enabled = rc_button_enabled();
    u32 btn_bg = enabled ? (rc_dark ? 0x4285F4 : 0x1A73E8) : 0x9AA0A6;
    int brad = (8 * scale + 50) / 100;
    if (brad < 4) brad = 4;
    gfx_fill_round(L.btn_x, L.btn_y, L.btn_w, L.btn_h, brad, btn_bg, 255);
    const char *label = "Verify";
    if (rc_kind == RC_KIND_MULTI && rc_sel_n == 0) label = "Skip";
    int lw = gfx_text_width ? gfx_text_width(&g_font_ui15sb, label, 0)
                            : (int)strlen(label) * 7;
    int tx = L.btn_x + (L.btn_w - lw) / 2;
    int baseline = L.btn_y + (L.btn_h + (int)g_font_ui15sb.ascent) / 2 - 2;
    if (gfx_text)
        gfx_text(&g_font_ui15sb, tx, baseline, label, 0xFFFFFF, 255, 0);

    gfx_reset_clip();
}

static int rc_hit_tile(const RcLayout *L, int mx, int my)
{
    if (rc_rows < 1 || rc_cols < 1) return -1;
    if (mx < L->img_x || my < L->img_y ||
        mx >= L->img_x + L->img_w || my >= L->img_y + L->img_h)
        return -1;
    int col = (mx - L->img_x) * rc_cols / L->img_w;
    int row = (my - L->img_y) * rc_rows / L->img_h;
    if (col < 0) col = 0;
    if (col >= rc_cols) col = rc_cols - 1;
    if (row < 0) row = 0;
    if (row >= rc_rows) row = rc_rows - 1;
    int idx = row * rc_cols + col;
    if (idx >= RC_MAX_TILES) return -1;
    return idx;
}

int recaptcha_click(int x, int y, int w, int h, int mx, int my, int scale)
{
    if (!rc_active) return 0;
    if (mx < x || my < y || mx >= x + w || my >= y + h) return 0;
    RcLayout L;
    rc_layout(x, y, w, h, scale, &L);

    int tile = rc_hit_tile(&L, mx, my);
    if (tile >= 0) {
        if (rc_kind == RC_KIND_DYNAMIC) {
            rc_dynamic_select(tile);
        } else {
            int tiles = rc_rows * rc_cols;
            if (tiles > RC_MAX_TILES) tiles = RC_MAX_TILES;
            if (tile < tiles) {
                if (rc_sel_on[tile]) {
                    rc_sel_on[tile] = 0;
                    if (rc_sel_n > 0) rc_sel_n--;
                } else {
                    rc_sel_on[tile] = 1;
                    rc_sel_n++;
                }
                rc_msg[0] = 0;
            }
        }
        return 1;
    }

    if (mx >= L.btn_x && mx < L.btn_x + L.btn_w &&
        my >= L.btn_y && my < L.btn_y + L.btn_h) {
        if (!rc_button_enabled()) return 1;
        if (rc_kind == RC_KIND_DYNAMIC) {
            rc_submit_verify();
        } else if (rc_kind == RC_KIND_MULTI) {
            rc_multi_next();
        } else if (rc_kind == RC_KIND_STATIC) {
            rc_submit_verify();
        }
        return 1;
    }
    return 1;
}

/* ---- public lifecycle ---------------------------------------------------- */
void recaptcha_set_notify(void (*fn)(void))
{
    rc_notify = fn;
}

void recaptcha_reset_challenge(void)
{
    rc_active = 0;
    rc_kind = RC_KIND_NONE;
    rc_msg[0] = 0;
    rc_anchor_token[0] = 0;
    rc_bft[0] = 0;
    rc_referer[0] = 0;
    rc_hdr_ref[0] = 0;
    rc_hdr_post[0] = 0;
    rc_c_token[0] = 0;
    rc_token[0] = 0;
    rc_p[0] = 0;
    rc_type[0] = 0;
    rc_mc_id[0] = 0;
    rc_prompt[0] = 0;
    rc_meta_count = 0;
    rc_meta_pos = 0;
    rc_rows = 0;
    rc_cols = 0;
    rc_dyn_sel_n = 0;
    rc_sel_n = 0;
    rc_mc_groups_n = 0;
    memset(rc_sel_on, 0, sizeof(rc_sel_on));
    rc_img.w = 0;
    rc_img.h = 0;
    rc_img.px = 0;
}

void recaptcha_reset(void)
{
    recaptcha_reset_challenge();
    rc_configured = 0;
    rc_sitekey[0] = 0;
    rc_page_url[0] = 0;
    rc_version[0] = 0;
    rc_cookie_jar[0] = 0;
    rc_cookies_hdr[0] = 0;
    rc_http_len = 0;
}

void recaptcha_configure(const char *sitekey, const char *page_url, int dark)
{
    recaptcha_reset_challenge();
    rc_copy(rc_sitekey, sitekey ? sitekey : "", sizeof(rc_sitekey));
    rc_copy(rc_page_url, page_url ? page_url : "", sizeof(rc_page_url));
    rc_dark = dark ? 1 : 0;
    rc_configured = rc_sitekey[0] != 0;
}

int recaptcha_begin(void)
{
    if (!rc_configured || !rc_sitekey[0]) return 0;
    recaptcha_reset_challenge();
    if (!rc_fetch_version() || !rc_do_anchor()) {
        rc_err("Could not reach reCAPTCHA.");
        return 0;
    }
    rc_build_referer();
    int root = rc_do_reload();
    if (root < 0 || !rc_apply_rresp(root)) {
        rc_err("Could not start the reCAPTCHA challenge.");
        return 0;
    }
    if (!rc_fetch_payload_for(rc_kind)) {
        rc_err("Could not load the reCAPTCHA image.");
        return 0;
    }
    rc_active = 1;
    rc_msg[0] = 0;
    return 1;
}

int recaptcha_active(void)
{
    return rc_active;
}

const char *recaptcha_token(void)
{
    return rc_token;
}
