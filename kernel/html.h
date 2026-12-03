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

#define HTML_TEXT_MAX   24576
#define HTML_RUNS_MAX    3072
#define HTML_LINES_MAX    512
#define HTML_BLOCKS_MAX    64
#define HTML_LINKS_MAX     32
#define HTML_URL_MAX      160

enum {
    HTML_FONT_BODY = 0,   /* 13 px regular */
    HTML_FONT_BOLD,       /* 15 px semibold */
    HTML_FONT_LARGE,      /* 15 px regular */
    HTML_FONT_TITLE,      /* 19 px display */
    HTML_FONT_COUNT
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
} HtmlBlock;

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
    char links[HTML_LINKS_MAX][HTML_URL_MAX];
} HtmlPage;

extern HtmlPage html_page;

/* Parse and lay out ``len`` bytes of HTML at ``width`` pixels.  Returns the
   number of lines produced. */
int  html_layout(const char *src, int len, int width);

/* Drawing helpers. */
const FontDef *html_font(int id);
int  html_font_ascent(int id);
int  html_font_height(int id);

/* Hit testing: coordinates are relative to the top-left of the page. */
int  html_hit_link(int px, int py);
const char *html_link_url(int index);

#endif
