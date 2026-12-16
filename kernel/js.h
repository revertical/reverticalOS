#ifndef RVOS_JS_H
#define RVOS_JS_H

#include "types.h"

/* A small JavaScript engine with a DOM-lite binding.
 *
 * The engine parses ECMAScript-shaped source into an AST and evaluates it
 * against a persistent global environment.  It is deliberately a subset:
 *
 *   numbers are 64-bit integers (the kernel has no floating point support),
 *   so 7/2 is 3 and Math.floor() is the identity;
 * strings, arrays, objects, functions and closures work as expected;
 * statements: var/let/const, function, if, for, while, do, return, break,
 *   continue;
 *   WebSocket, setTimeout/setInterval and getElementById() are host objects.
 *
 * The browser runs the page's inline <script> after layout, then calls
 * js_pump() from the desktop loop so timers and sockets keep running.
 */

/* Run the script of a freshly loaded page.  Resets the previous page's heap,
   globals, timers and any open socket first. */
void js_load(const char *src, int len, const char *url);
void js_reset(void);
/* Timers and WebSocket events.  Safe to call every pass of the desktop loop. */
void js_pump(void);
int  js_active(void);
const char *js_error_text(void);

/* DOM events from the browser. */
void js_dom_click(int field_index);
void js_dom_input(int field_index, const char *value);
void js_dom_submit(int field_index);
/* Hit-test a page-space click against the grecaptcha widget and onclick
   handlers.  Returns 1 when the click was consumed by the page. */
int  js_dom_click_at(int px, int py);

/* Page navigation requests: 0 none, 1 reload, 2 location.assign()/href. */
int  js_reload_requested(void);
void js_clear_reload_request(void);
const char *js_location_url(void);

/* Cookie jar used by fetch() and the browser's own navigation. */
const char *js_cookie_header(void);
void js_set_cookie(const char *name, const char *value);
void js_set_cookie_from_header(const char *set_cookie);

#endif
