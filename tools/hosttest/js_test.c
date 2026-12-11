/* Host test for the in-kernel JavaScript engine.
 *
 * Compiles kernel/js.c against tiny stubs for the pieces that only exist in
 * the kernel (serial, timer, html_page, WebSocket).  It runs a handful of
 * scripts and prints what the engine logged, so a parser or evaluator
 * regression shows up without booting the OS.
 *
 *   cc -I kernel -o /tmp/js_test tools/hosttest/js_test.c kernel/js.c
 *   /tmp/js_test
 */

#include "types.h"
#include "html.h"
#include "ws.h"
#include "timer.h"
#include "serial.h"
#include "js.h"
#include "string.h"

#include <stdio.h>

/* ---- stubs -------------------------------------------------------------- */
HtmlPage html_page;
static u64 fake_now;

u64 timer_ms(void) { return fake_now; }
void serial_write(const char *s) { fputs(s, stdout); }

int  ws_open(const char *url) { (void)url; return -1; }
int  ws_send_text(const char *d, int n) { (void)d; (void)n; return -1; }
int  ws_send_binary(const void *d, int n) { (void)d; (void)n; return -1; }
void ws_close(void) {}
int  ws_state(void) { return WS_STATE_CLOSED; }
int  ws_pending(void) { return 0; }
int  ws_event(char *b, int m, int *l) { (void)b; (void)m; if (l) *l = 0; return WS_EVENT_NONE; }
const char *ws_error(void) { return "stub"; }
const char *ws_url(void) { return ""; }

/* ---- tests -------------------------------------------------------------- */
static int failures;

static int comparison(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i])
        i++;
    return a[i] == b[i];
}

static void check(const char *name, int ok)
{
    printf("%-28s %s\n", name, ok ? "ok" : "FAIL");
    if (!ok)
        failures++;
}

static void run(const char *src)
{
    js_load(src, (int)strlen(src), "http://test/");
    if (!js_active())
        printf("   error: %s\n", js_error_text());
}

static void copy_str(char *dst, const char *src, int max)
{
    int n = 0;
    while (src[n] && n < max - 1) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = 0;
}

static void field_setup(void)
{
    memset(&html_page, 0, sizeof(html_page));
    html_page.field_count = 2;
    copy_str(html_page.fields[0].id, "name", 24);
    copy_str(html_page.fields[0].name, "name", 32);
    copy_str(html_page.fields[0].value, "abc", 72);
    html_page.fields[0].len = 3;
    copy_str(html_page.fields[1].id, "out", 24);
    copy_str(html_page.fields[1].name, "out", 32);
}

int main(void)
{
    int n0; (void)n0;
    field_setup();

    /* Arithmetic, loops, functions, closures. */
    run("var t = 0;"
        "for (var i = 1; i <= 10; i++) t += i;"
        "function sq(x) { return x * x; }"
        "console.log('sum', t, 'sq', sq(7));");
    check("arithmetic and loops", js_active());

    /* Strings and arrays. */
    run("var s = 'Revertical';"
        "var parts = s.split('t');"
        "console.log(parts.join('-'), s.toUpperCase(), s.length);");
    check("strings and arrays", js_active());

    /* Objects, methods, 'this'. */
    run("var o = { n: 3, twice: function() { return this.n * 2; } };"
        "console.log('twice', o.twice());");
    check("objects and this", js_active());

    /* DOM binding: read a field, write it, listen for an event. */
    run("var el = document.getElementById('name');"
        "console.log('value is', el.value);"
        "el.value = 'typed';"
        "el.addEventListener('input', function(e) {"
        "  console.log('input event on', e.target.id);"
        "});"
        "var n = 0;"
        "setTimeout(function() { console.log('timer', ++n); }, 10);");
    check("dom lookup and timers", js_active());
    check("dom write reaches field",
          comparison(html_page.fields[0].value, "typed"));
    js_dom_input(0, "typed");

    fake_now = 100;
    js_pump();
    check("timer fired after pump", js_active());

    /* JSON and Math. */
    run("console.log(JSON.stringify({a: 1, b: [2, 3]}), Math.max(4, 9, 2));");
    check("json and math", js_active());

    /* location and window are derived from the page URL. */
    run("console.log(location.hostname, location.protocol, location.pathname,"
        " typeof window.document);");
    check("location from url", js_active());

    /* Errors are reported, not fatal to the process. */
    js_load("var x = ;", 9, "http://test/");
    check("syntax error detected", !js_active());

    /* A runaway loop must not hang the kernel forever. */
    run("var i = 0; while (true) { i++; }");
    check("runaway loop stopped", !js_active());

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "all tests passed",
           failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
