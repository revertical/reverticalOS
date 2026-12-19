#ifndef RVOS_RES_H
#define RVOS_RES_H

#include "types.h"
#include "img.h"

/* Sub-resources of a page: images, external stylesheets and web fonts.

   The browser scans a document before layout, fetches what it found and
   decodes it, then the HTML engine asks for an image by URL while it lays
   out.  Everything is bounded: a fixed number of images, one shared pixel
   pool, one CSS buffer and a couple of font families. */

#define RES_MAX_IMAGES 12

void res_reset(void);

/* Scan ``len`` bytes of HTML served from ``base_url`` for resources. */
void res_scan(const char *html, int len, const char *base_url);

/* Fetch and decode everything the scan found.  Returns the number of images
   that decoded.  ``step`` is called before each fetch so the caller can
   paint progress. */
int  res_load(void (*step)(int done, int total));

/* Decode a fetched image file for viewing, outside any page. */
const Img *res_view_image(const u8 *data, int len);

/* Decoded image index for a URL, or -1. */
int  res_image_index(const char *url);

/* Fetch and decode an image on demand if it is not already in the pool.
   Returns its image index, or -1 on failure. */
int  res_ensure_image(const char *url);
const Img *res_image_get(int index);
const char *res_image_url(int index);
int  res_image_count(void);

/* Whether any comma-separated part of a selector names only classes the
   scanned document uses.  The CSS parser uses it to skip rules that cannot
   match; a full site stylesheet is mostly rules for other pages. */
int  res_sel_relevant(const char *sel, int n);

/* The URL of the first linked stylesheet: relative references inside it
   resolve against that, not against the page. */
const char *res_css_base(void);

/* CSS collected from <link rel=stylesheet>, for html_layout. */
const char *res_css(int *len);

/* JavaScript collected from <script src=...>, for evaluation after layout. */
const char *res_scripts(int *len);

/* Resolve a relative reference against the page URL. */
void res_join(const char *base, const char *rel, char *out, int max);

/* Iframes collected by res_scan: source URL and fetched document body. */
#define RES_MAX_IFRAMES 8
int  res_iframe_count(void);
const char *res_iframe_src(int index);
const char *res_iframe_html(int index, int *len);

#endif
