/* Host test for the in-kernel JavaScript engine and its live DOM binding.
 *
 * Compiles kernel/js.c and kernel/html.c against tiny stubs for the pieces
 * that only exist in the kernel (serial, timer, WebSocket, fonts).  It runs
 * scripts over a real laid-out document and checks the resulting DOM/fields.
 */

#include "types.h"
#include "html.h"
#include "ws.h"
#include "timer.h"
#include "serial.h"
#include "js.h"
#include "gfx.h"
#include "font.h"
#include "res.h"
#include "string.h"

#include <stdio.h>
#include <stdlib.h>

/* ---- native reCAPTCHA stub --------------------------------------------- */
/* The real module talks to Google.  Here a "challenge" completes at once so
   the host test can check that js.c hands a genuine-token callback to the
   page and clears it on reset. */
static void (*rc_notify)(void);
static char rc_stub_token[64];
void recaptcha_set_notify(void (*fn)(void)) { rc_notify = fn; }
void recaptcha_reset(void) { rc_notify = 0; rc_stub_token[0] = 0; }
void recaptcha_reset_challenge(void) { rc_stub_token[0] = 0; }
void recaptcha_configure(const char *sitekey, const char *page_url, int dark)
{
    (void)sitekey; (void)page_url; (void)dark;
}
int recaptcha_begin(void)
{
    int n = 0;
    const char *tok = "host-native-token";
    while (tok[n] && n < (int)sizeof(rc_stub_token) - 1) {
        rc_stub_token[n] = tok[n];
        n++;
    }
    rc_stub_token[n] = 0;
    if (rc_notify) rc_notify();
    return 1;
}
int recaptcha_active(void) { return 0; }
const char *recaptcha_token(void) { return rc_stub_token; }
void recaptcha_paint(int x, int y, int w, int h, int scale)
{
    (void)x; (void)y; (void)w; (void)h; (void)scale;
}
int recaptcha_click(int x, int y, int w, int h, int mx, int my, int scale)
{
    (void)x; (void)y; (void)w; (void)h; (void)mx; (void)my; (void)scale;
    return 0;
}

/* ---- kernel stubs ------------------------------------------------------- */
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
static char test_http_body[512];
static int test_http_status = 400;
int js_net_http_impl(const char *method, const char *url,
                     const char *headers, const char *body,
                     char *out, int max, int *status_out)
{
    (void)headers;
    snprintf(test_http_body, sizeof(test_http_body),
             "{\"detail\":\"Captcha verification failed\"}");
    if (status_out) *status_out = test_http_status;
    int n = 0;
    while (test_http_body[n] && n < max - 1) { out[n] = test_http_body[n]; n++; }
    out[n] = 0;
    (void)method; (void)url; (void)body;
    return 1;
}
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

static const GlyphMetric no_glyphs[1];
const FontDef g_font_ui13 = { 0, 12, 16, 0, no_glyphs };
const FontDef g_font_ui15 = { 0, 14, 18, 0, no_glyphs };
const FontDef g_font_ui15sb = { 0, 14, 18, 0, no_glyphs };
const FontDef g_font_title19 = { 0, 17, 22, 0, no_glyphs };
static int stub_text_width(const FontDef *f, const char *s, int b)
{
    (void)f; (void)b;
    int n = 0;
    while (s[n]) n++;
    return n * 7;
}
int (*gfx_text_width)(const FontDef *, const char *, int) = stub_text_width;
const FontDef *font_def(int f) { (void)f; return &g_font_ui13; }
int font_family_id(const char *s, int l) { (void)s; (void)l; return 0; }
void res_join(const char *b, const char *r, char *o, int m)
{
    (void)b;
    int n = 0;
    while (r && r[n] && n < m - 1) { o[n] = r[n]; n++; }
    o[n] = 0;
}
int res_image_index(const char *u) { (void)u; return -1; }
const Img *res_image_get(int i) { (void)i; return 0; }
int res_sel_relevant(const char *s, int n) { (void)s; (void)n; return 1; }

/* ---- tests -------------------------------------------------------------- */
static int failures;

static int comparison(const char *a, const char *b)
{
    int i = 0;
    while (a[i] && a[i] == b[i]) i++;
    return a[i] == b[i];
}

static int contains_str(const char *hay, const char *needle)
{
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (needle[k] && hay[i + k] == needle[k]) k++;
        if (!needle[k]) return 1;
    }
    return 0;
}

static void check(const char *name, int ok)
{
    printf("%-34s %s\n", name, ok ? "ok" : "FAIL");
    if (!ok) failures++;
}

static void setup_html(const char *html)
{
    html_layout(html, (int)strlen(html), 800);
}

static void run(const char *src)
{
    js_load(src, (int)strlen(src), "http://test/");
    if (!js_active())
        printf("   error: %s\n", js_error_text());
}

static const char *attr_of(int node, const char *name)
{
    static char buf[4][512];
    static int slot;
    char *out = buf[slot++ & 3];
    out[0] = 0;
    if (node >= 0)
        html_dom_get_attr(node, name, out, 512);
    return out;
}

static const char *text_of(int node)
{
    static char buf[4][512];
    static int slot;
    char *out = buf[slot++ & 3];
    out[0] = 0;
    if (node >= 0)
        html_dom_all_text(node, out, 512);
    return out;
}

static int find_id(const char *id)
{
    return html_dom_find_id(id);
}

int main(void)
{
    /* Arithmetic, loops, functions, closures. */
    setup_html("<html><body><div id='root'></div></body></html>");
    run("var t = 0;"
        "for (var i = 1; i <= 10; i++) t += i;"
        "function sq(x) { return x * x; }"
        "document.getElementById('root').textContent = '' + (t + sq(7));");
    check("arithmetic and loops", js_active());
    check("arithmetic result", comparison(text_of(find_id("root")), "104"));

    /* Strings and arrays. */
    run("var s = 'Revertical';"
        "var parts = s.split('t');"
        "document.getElementById('root').setAttribute('data-out',"
        "  parts.join('-') + ' ' + s.toUpperCase() + ' ' + s.length);");
    check("strings and arrays", js_active());
    check("string/array result",
          comparison(attr_of(find_id("root"), "data-out"), "Rever-ical REVERTICAL 10"));

    /* Objects, methods, 'this'. */
    run("var o = { n: 3, twice: function() { return this.n * 2; } };"
        "document.getElementById('root').setAttribute('data-out', o.twice());");
    check("objects and this", js_active());
    check("object method result",
          comparison(attr_of(find_id("root"), "data-out"), "6"));

    /* DOM binding: read a field, write it, listen for an event. */
    setup_html("<html><head><title>Old</title></head><body>"
               "<input id='name' value='abc'>"
               "<div id='out'></div><button id='btn'>Go</button></body></html>");
    run("var el = document.getElementById('name');"
        "document.getElementById('out').setAttribute('data-seen', el.value);"
        "el.value = 'typed';"
        "el.addEventListener('input', function(e) {"
        "  document.getElementById('out').setAttribute('data-ev', e.target.id);"
        "});"
        "var n = 0;"
        "setTimeout(function() { console.log('timer', ++n); }, 10);");
    check("dom lookup and timers", js_active());
    check("dom read reaches script",
          comparison(attr_of(find_id("out"), "data-seen"), "abc"));
    check("dom write reaches field",
          html_page.field_count > 0 &&
          comparison(html_page.fields[0].value, "typed"));
    js_dom_input(0, "typed");
    check("input event listener", js_active() &&
          comparison(attr_of(find_id("out"), "data-ev"), "name"));

    fake_now = 100;
    js_pump();
    check("timer fired after pump", js_active());

    /* Document structure, title and HTML parsing. */
    run("var d = document.getElementById('name');"
        "document.title = 'Fresh';"
        "var root = document.getElementById('out');"
        "root.innerHTML = '<em id=\"em\">E</em><span class=\"mark\">M</span>';"
        "document.body.setAttribute('data-tree',"
        "  document.documentElement.tagName + '|' + d.tagName + '|' +"
        "  root.children.length + '|' + document.querySelector('#em').textContent + '|' +"
        "  document.querySelectorAll('.mark').length);");
    check("document structure", js_active());
    check("documentElement/body/query",
          comparison(attr_of(html_dom_query(0, "body"), "data-tree"),
                     "HTML|INPUT|2|E|1"));
    int title = html_dom_query(0, "title");
    check("document.title setter",
          title >= 0 && comparison(text_of(title), "Fresh"));

    /* createElement, classList, dataset, style, attributes, fragments. */
    setup_html("<html><body><div id='host'></div><div id='a1'></div></body></html>");
    run("var h = document.getElementById('host');"
        "var x = document.createElement('span');"
        "x.id = 'made';"
        "x.className = 'one';"
        "x.classList.add('two', 'three');"
        "x.classList.remove('two');"
        "x.classList.toggle('four');"
        "x.classList.toggle('one');"
        "x.classList.replace('four', 'five');"
        "x.textContent = 'hello';"
        "x.dataset.userId = '42';"
        "x.style.color = 'red';"
        "x.style.setProperty('font-size', '19px');"
        "x.setAttribute('title', 'tip');"
        "var frag = document.createDocumentFragment();"
        "var c1 = document.createElement('i'); c1.textContent = 'a';"
        "var c2 = document.createElement('i'); c2.textContent = 'b';"
        "frag.appendChild(c1); frag.appendChild(c2);"
        "h.appendChild(x); h.prepend(frag);"
        "document.body.setAttribute('data-cls',"
        "  x.classList.contains('one') + '|' + x.classList.contains('five') + '|' +"
        "  x.classList.contains('three') + '|' + x.classList.length);"
        "document.body.setAttribute('data-style',"
        "  x.style.color + '|' + x.style.getPropertyValue('font-size') + '|' +"
        "  x.style.cssText);");
    check("createElement/classList/dataset/style", js_active());
    int made = find_id("made");
    check("created element appended", made >= 0);
    check("element text", made >= 0 && comparison(text_of(made), "hello"));
    check("dataset reflected", made >= 0 &&
          comparison(attr_of(made, "data-user-id"), "42"));
    check("classList result",
          comparison(attr_of(html_dom_query(0, "body"), "data-cls"),
                     "false|true|true|2"));
    check("style result",
          contains_str(attr_of(html_dom_query(0, "body"), "data-style"),
                       "red|19px|") &&
          contains_str(attr_of(made, "style"), "font-size:19px"));
    int host = find_id("host");
    int first = host >= 0 ? html_dom_first_child(host) : -1;
    check("fragment prepended children",
          first >= 0 && comparison(html_dom_tag(first), "i") &&
          comparison(text_of(first), "a") &&
          html_dom_next(first) >= 0 && comparison(text_of(html_dom_next(first)), "b"));

    /* remove / replaceChildren / insertBefore / replaceWith / cloneNode. */
    run("var h = document.getElementById('host');"
        "h.replaceChildren();"
        "var a = document.createElement('p'); a.id = 'p1'; a.textContent = '1';"
        "var b = document.createElement('p'); b.id = 'p2'; b.textContent = '2';"
        "h.appendChild(b); h.insertBefore(a, b);"
        "var c = a.cloneNode(true); c.id = 'p3';"
        "b.replaceWith(c);"
        "document.getElementById('a1').remove();");
    check("tree mutation", js_active());
    int p1 = find_id("p1"), p2 = find_id("p2"), p3 = find_id("p3");
    check("insertBefore order",
          p1 >= 0 && p3 >= 0 && html_dom_parent(p1) == host &&
          html_dom_next(p1) == p3);
    check("replaceWith/remove", p2 < 0 && find_id("a1") < 0);

    /* Events: bubbling, stopPropagation, onclick property, click(). */
    setup_html("<html><body><div id='outer'><button id='btn'>B</button></div>"
               "<div id='evout'></div></body></html>");
    run("var log = '';"
        "var b = document.getElementById('btn');"
        "var o = document.getElementById('outer');"
        "b.addEventListener('click', function(e) { log += 'b1:' + e.target.id + ';'; });"
        "b.onclick = function(e) { log += 'on;'; };"
        "o.addEventListener('click', function(e) { log += 'outer;'; e.stopPropagation(); });"
        "document.body.addEventListener('click', function(e) { log += 'body;'; });"
        "b.click();"
        "document.getElementById('evout').setAttribute('data-log', log);");
    check("event dispatch", js_active());
    check("bubbling and stopPropagation",
          comparison(attr_of(find_id("evout"), "data-log"),
                     "b1:btn;on;outer;"));

    run("var log = '';"
        "document.getElementById('btn').addEventListener('click', function() {"
        "  log += 'handled=' + this.id + ';';"
        "});"
        "document.getElementById('btn').addEventListener('click', function(e) {"
        "  log += 'stopped;'; e.stopPropagation();"
        "});"
        "document.getElementById('outer').addEventListener('click', function() {"
        "  log += 'outer;';"
        "});"
        "document.getElementById('btn').click();"
        "document.getElementById('evout').setAttribute('data-log', log);");
    check("second listener stop", js_active());
    check("listener stop result",
          comparison(attr_of(find_id("evout"), "data-log"), "stopped;handled=btn;"));

    run("document.addEventListener('DOMContentLoaded', function() {"
        "  document.body.setAttribute('data-dcl', 'yes');"
        "});");
    check("DOMContentLoaded", js_active() &&
          comparison(attr_of(html_dom_query(0, "body"), "data-dcl"), "yes"));

    /* focus/activeElement, getBoundingClientRect, selectors. */
    setup_html("<html><body style='margin:0'><div id='box' class='a b' "
               "style='width:120px;height:40px;background:#123456'></div>"
               "<input id='inp' value='x'></body></html>");
    run("var inp = document.getElementById('inp');"
        "inp.focus();"
        "var ae = document.activeElement === inp;"
        "var r = document.getElementById('box').getBoundingClientRect();"
        "var box = document.getElementById('box');"
        "document.body.setAttribute('data-rel',"
        "  ae + '|' + box.matches('.a.b') + '|' + box.closest('body').id + '|' +"
        "  box.nextElementSibling.id + '|' + (r.width > 0) + '|' + (r.height > 0));");
    check("focus/selectors/rect", js_active());
    check("focus and rect result",
          comparison(attr_of(html_dom_query(0, "body"), "data-rel"),
                     "true|true||inp|true|true"));

    /* JSON and Math. */
    setup_html("<html><body><div id='root'></div></body></html>");
    run("document.getElementById('root').setAttribute('data-out',"
        " JSON.stringify({a: 1, b: [2, 3]}) + ' ' + Math.max(4, 9, 2));");
    check("json and math", js_active());
    check("json/math result",
          comparison(attr_of(find_id("root"), "data-out"),
                     "{\"a\":1,\"b\":[2,3]} 9"));

    /* location and window are derived from the page URL. */
    run("document.getElementById('root').setAttribute('data-out',"
        " location.hostname + ' ' + location.protocol + ' ' + location.pathname + ' ' +"
        " typeof window.document);");
    check("location from url", js_active());
    check("location result",
          comparison(attr_of(find_id("root"), "data-out"),
                     "test http: / object"));

    /* Dynamic script loading + grecaptcha host path (the Nysara gate). */
    {
        static const char gate_html[] =
            "<html><head></head><body>"
            "<div id='box'><span id='load'>CAPTCHA is loading...</span></div>"
            "<div id='err'></div>"
            "<script>var KEY='test';"
            "window.onGate = function() {"
            "  document.getElementById('load').remove();"
            "  grecaptcha.render('box', { sitekey: KEY, theme: 'dark',"
            "    callback: async function(token) {"
            "      try {"
            "        const r = await fetch('/api/human', { method: 'POST',"
            "          headers: { 'Content-Type': 'application/json' },"
            "          body: JSON.stringify({ captcha_token: token }) });"
            "        if (!r.ok) throw new Error((await r.json()).detail || 'Verification failed');"
            "        location.reload();"
            "      } catch (e) {"
            "        document.getElementById('err').textContent = e.message;"
            "        grecaptcha.reset();"
            "      }"
            "    } });"
            "};</script>"
            "<script>(function() {"
            "  var s = document.createElement('script');"
            "  s.src = 'https://www.google.com/recaptcha/api.js?onload=onGate&render=explicit';"
            "  s.async = true; s.defer = true;"
            "  document.head.appendChild(s);"
            "})();</script></body></html>";
        setup_html(gate_html);
        js_load(html_scripts(), html_script_len(), "https://example.test/login");
        check("gate script runs", js_active());
        check("gate loading removed", find_id("load") < 0);
        int rb = find_id("recaptcha-box");
        check("gate widget rendered", rb >= 0);
        int bx = 0, by = 0, bw = 0, bh = 0;
        if (rb >= 0) html_dom_box(rb, &bx, &by, &bw, &bh);
        test_http_status = 400;
        int hit = js_dom_click_at(bx + bw / 2, by + bh / 2);
        check("gate click handled", hit == 1);
        int er = find_id("err");
        check("gate error shown", er >= 0 &&
              contains_str(text_of(er), "Captcha verification failed"));
        test_http_status = 200;
        hit = js_dom_click_at(bx + bw / 2, by + bh / 2);
        check("gate success reloads", hit == 1 && js_reload_requested() == 1);
        js_clear_reload_request();
        test_http_status = 400;
    }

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
