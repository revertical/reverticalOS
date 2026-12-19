#ifndef RVOS_HTML_H
#define RVOS_HTML_H

#include "types.h"
#include "assets.h"

/* A small HTML + CSS engine: it parses a document, applies the handful of
   CSS properties a desktop browser really needs (colour, background, text
   alignment, font size and weight, margins, padding, borders) and lays the
   result out as styled lines.  The browser draws the display list.

   The whole thing is bounded: a page is at most HTML_TEXT_MAX bytes of
   visible text and HTML_RUNS_MAX styled words, so a hostile page cannot
   exhaust memory. */

#define HTML_TEXT_MAX   49152
#define HTML_RUNS_MAX   16384
#define HTML_LINES_MAX   4096
#define HTML_BLOCKS_MAX   640
#define HTML_LINKS_MAX     96
#define HTML_IMAGES_MAX    24
#define HTML_IFRAMES_MAX     8
#define HTML_FIELDS_MAX     8
#define HTML_URL_MAX      192

/* CSS gradient backgrounds.  Stops are kept as fixed-point positions in
   0..4096 along the gradient line; colours are 0xAARRGGBB. */
#define HTML_GRAD_LAYERS    6
#define HTML_GRAD_STOPS     8
#define HTML_GRAD_MAX     128

typedef struct {
    u16 pos;      /* stop offset, 0..4096 */
    u32 color;
} HtmlGradStop;

typedef struct {
    u8  kind;     /* 0 linear, 1 radial circle, 2 radial ellipse */
    u16 angle;    /* linear angle in degrees, CSS: 0 = to top, 90 = right */
    u16 cx, cy;   /* radial centre as a percentage 0..100 */
    u16 rx, ry;   /* explicit radius in px, 0 = farthest-corner */
    u8  stop_n;
    HtmlGradStop stops[HTML_GRAD_STOPS];
} HtmlGrad;

enum {
    HTML_FONT_BODY = 0,   /* 13 px regular */
    HTML_FONT_BOLD,       /* 15 px semibold */
    HTML_FONT_LARGE,      /* 15 px regular */
    HTML_FONT_TITLE,      /* 19 px display */
    HTML_FONT_COUNT,
    /* Ids from here up are web fonts registered at runtime. */
    HTML_FONT_CUSTOM = 8
};

enum {
    HTML_ALIGN_LEFT = 0,
    HTML_ALIGN_CENTER,
    HTML_ALIGN_RIGHT
};

typedef struct {
    u16 off;      /* into HtmlPage.text */
    u16 len;
    u8  font;
    u8  bits;     /* 1 underline, 2 link, 4 boxed field, 8 background */
    u16 link;     /* 1-based index into links, 0 = none */
    u32 color;
    u32 bg;       /* inline background, when bit 8 is set */
} HtmlRun;

typedef struct {
    u16 first;    /* first run */
    u16 count;
    i32 y;        /* top, from the top of the page */
    u16 x;        /* left edge of the first run */
    u16 w;        /* laid out width, for rules */
    u8  h;        /* line height */
    u8  ascent;
    u8  block;    /* 1-based background block, 0 = none */
    u8  align;
    u8  rule;     /* <hr> */
} HtmlLine;

typedef struct {
    i32 y, h;
    u16 x, w;
    u32 bg;
    u32 border;
    u16 pad_l, pad_r;
    u8  has_bg;
    u8  has_border;
    u8  bsides;    /* 1 top, 2 bottom, 4 left, 8 right */
    u8  bg_img;    /* 1-based resource image painted behind the block */
    u16 radius;    /* corner radius in px, 0xFFFF = pill/percentage */
    u8  bg_repeat; /* 0 repeat, 1 no-repeat, 2 repeat-x, 3 repeat-y */
    u8  bg_pos_x, bg_pos_y; /* background position in percent */
    u8  bg_fit;    /* 0 stretch, 1 contain, 2 cover, 3 full width, 1 px high */
    u8  overflow;  /* 0 visible, 1 hidden, 2 auto, 3 scroll */
    u8  has_shadow;
    i16 shadow_x, shadow_y;
    u8  shadow_blur, shadow_spread;
    u32 shadow_color;
    i16 z_index;
    u8  grad_n;    /* CSS gradient background layers, topmost first */
    u8  grad[HTML_GRAD_LAYERS]; /* indices into HtmlPage.grads */
} HtmlBlock;

typedef struct {
    i32 x, y;      /* top-left, relative to the page */
    u16 w, h;
    u16 img;       /* index into the resource image table */
    u8  fit;       /* 0 fill, 1 contain, 2 cover */
    u8  pos_x, pos_y; /* object position in percent */
} HtmlImage;

/* An embedded frame: a sub-document rendered into a box on the page.  The
   engine records its geometry and source URL here; fetching and laying out
   the sub-document is a later stage. */
typedef struct {
    i32 x, y;      /* top-left, relative to the page */
    u16 w, h;
    u32 node;      /* owning DOM node, 0 = none */
    char src[HTML_URL_MAX];
    u8 loaded;     /* 1 once its sub-document has been fetched */
} HtmlIframe;

/* A text field of a form, kept so that a click can focus it and typing can
   change what it holds.  The box itself is an ordinary block. */
typedef struct {
    i32 y;
    u16 x, w, h;
    u8  len;                 /* bytes of value */
    u8  password;
    char id[24];
    char name[32];
    char value[72];
    char action[HTML_URL_MAX];   /* the form's action, as written */
    u32 node;                    /* owning DOM node, 0 = none */
} HtmlField;

typedef struct {
    char text[HTML_TEXT_MAX];
    int  text_len;
    int  width;
    int  height;
    int  line_count;
    int  run_count;
    int  block_count;
    int  link_count;
    HtmlLine  lines[HTML_LINES_MAX];
    HtmlRun   runs[HTML_RUNS_MAX];
    HtmlBlock blocks[HTML_BLOCKS_MAX];
    HtmlImage images[HTML_IMAGES_MAX];
    int  image_count;
    HtmlIframe iframes[HTML_IFRAMES_MAX];
    int  iframe_count;
    HtmlField fields[HTML_FIELDS_MAX];
    int  field_count;
    char links[HTML_LINKS_MAX][HTML_URL_MAX];
    HtmlGrad grads[HTML_GRAD_MAX];
    int  grad_count;
} HtmlPage;

extern HtmlPage html_page;

/* JavaScript source collected from <script> elements of the current page.
   The browser evaluates it after layout, once the document is on screen. */
const char *html_scripts(void);
int  html_script_len(void);
void html_script_reset(void);

/* Parse and lay out ``len`` bytes of HTML at ``width`` pixels.  Returns the
   number of lines produced. */
int  html_layout(const char *src, int len, int width);

/* Base URL used to resolve <img src> and stylesheet references, and the CSS
   collected from <link rel=stylesheet> (applied before the document's own
   <style> blocks). */
void html_set_base(const char *url);
void html_set_css_base(const char *url);
void html_set_external_css(const char *css, int len);
void html_append_script(const char *src, int len);

/* Drawing helpers. */
const FontDef *html_font(int id);
int  html_font_ascent(int id);
int  html_font_height(int id);

/* Hit testing: coordinates are relative to the top-left of the page. */
int  html_hit_link(int px, int py);
const char *html_link_url(int index);
/* 0-based index of the text field under a point, or -1. */
int  html_field_at(int px, int py);

/* ---- live DOM (Stage 3) -------------------------------------------------
   The document parsed by html_layout() stays available to the JavaScript
   engine.  Nodes are small integer handles; -1 means "none".  Every mutator
   marks the layout dirty so the browser repaints on the next pass. */

#define HTML_DOM_DOC      0
#define HTML_DOM_ELEMENT  1
#define HTML_DOM_TEXT     2

int  html_dom_count(void);
int  html_dom_type(int node);
int  html_dom_parent(int node);          /* -1 for document or detached */
int  html_dom_first_child(int node);
int  html_dom_last_child(int node);
int  html_dom_next(int node);
int  html_dom_prev(int node);
const char *html_dom_tag(int node);      /* element tag, "" otherwise */
int  html_dom_text(int node, char *out, int max);
int  html_dom_all_text(int node, char *out, int max);
int  html_dom_child_count(int node);
int  html_dom_elem_children(int node, int *out, int max);

int  html_dom_get_attr(int node, const char *name, char *out, int max);
int  html_dom_has_attr(int node, const char *name);
int  html_dom_set_attr(int node, const char *name, const char *value);
int  html_dom_remove_attr(int node, const char *name);
int  html_dom_attr_count(int node);
int  html_dom_attr_at(int node, int index, char *name, int name_max,
                      char *value, int value_max);

int  html_dom_find_id(const char *id);
int  html_dom_find_tag(const char *tag, int nth);
int  html_dom_find_class(const char *cls, int nth);
int  html_dom_query(int root, const char *selector);
int  html_dom_query_list(int root, const char *selector, int *out, int max);
int  html_dom_matches(int node, const char *selector);

int  html_dom_create(int type, const char *tag);      /* detached node */
int  html_dom_append(int parent, int node);
int  html_dom_insert(int parent, int node, int before);
int  html_dom_remove(int node);
int  html_dom_set_text(int node, const char *text, int len);
int  html_dom_set_html(int node, const char *html, int len);
int  html_dom_get_html(int node, char *out, int max);
int  html_dom_get_inner_html(int node, char *out, int max);
int  html_dom_clear_children(int node);
int  html_dom_clone(int node, int deep);

int  html_dom_get_value(int node, char *out, int max);
int  html_dom_set_value(int node, const char *value);
int  html_dom_field_node(int field_index);
int  html_dom_box(int node, int *x, int *y, int *w, int *h);
int  html_dom_hit(int px, int py);

void html_relayout(int width);
int  html_dom_dirty(void);
void html_dom_clear_dirty(void);

#endif
