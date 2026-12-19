/* Host test for the HTML + CSS engine.
 *
 * Compiles kernel/html.c against small stubs for the display and resource
 * layers, then lays out small documents and checks styles, the cascade,
 * length expressions, selectors, media queries and box metrics.
 *
 *   cc -I kernel -o build/html_test tools/hosttest/html_test.c kernel/html.c
 *   ./build/html_test
 */

#include "html.h"
#include "gfx.h"
#include "font.h"
#include "res.h"
#include "string.h"

#include <stdio.h>
#include <stdlib.h>

/* ---- stubs -------------------------------------------------------------- */
static const GlyphMetric no_glyphs[1];

const FontDef g_font_ui13 = { 0, 12, 16, 0, no_glyphs };
const FontDef g_font_ui15 = { 0, 14, 18, 0, no_glyphs };
const FontDef g_font_ui15sb = { 0, 14, 18, 0, no_glyphs };
const FontDef g_font_title19 = { 0, 17, 22, 0, no_glyphs };

static int stub_text_width(const FontDef *font, const char *s, int bold)
{
    (void)font; (void)bold;
    int n = 0;
    while (s[n])
        n++;
    return n * 7;
}

int (*gfx_text_width)(const FontDef *, const char *, int) = stub_text_width;

const FontDef *font_def(int family)
{
    (void)family;
    return 0;
}

int font_family_id(const char *name, int len)
{
    (void)name; (void)len;
    return 0;
}

void res_join(const char *base, const char *rel, char *out, int max)
{
    (void)base;
    int n = 0;
    while (rel[n] && n < max - 1) {
        out[n] = rel[n];
        n++;
    }
    out[n] = 0;
}

int res_image_index(const char *url) { (void)url; return -1; }
int res_ensure_image(const char *url) { (void)url; return -1; }
const Img *res_image_get(int index) { (void)index; return 0; }
int res_sel_relevant(const char *sel, int n) { (void)sel; (void)n; return 1; }

/* ---- tests -------------------------------------------------------------- */
static int failures;

static void check(const char *name, int ok)
{
    printf("%-34s %s\n", name, ok ? "ok" : "FAIL");
    if (!ok)
        failures++;
}

static void layout(const char *html, int width)
{
    html_layout(html, (int)strlen(html), width);
    if (!getenv("DUMP"))
        return;
    printf("-- lines=%d runs=%d blocks=%d\n", html_page.line_count,
           html_page.run_count, html_page.block_count);
    for (int i = 0; i < html_page.run_count; i++) {
        const HtmlRun *r = &html_page.runs[i];
        printf("   run %d off=%d len=%d font=%d bits=%d color=%06x bg=%08x text='%.*s'\n",
               i, r->off, r->len, r->font, r->bits, r->color, r->bg,
               r->len, html_page.text + r->off);
    }
    for (int i = 0; i < html_page.line_count; i++) {
        const HtmlLine *l = &html_page.lines[i];
        printf("   line %d y=%d x=%d w=%d h=%d first=%d count=%d\n",
               i, l->y, l->x, l->w, l->h, l->first, l->count);
    }
    for (int i = 0; i < html_page.block_count; i++) {
        const HtmlBlock *b = &html_page.blocks[i];
        printf("   block %d x=%d y=%d w=%d h=%d bg=%08x r=%d\n", i, b->x,
               b->y, b->w, b->h, b->bg, b->radius);
    }
}

static const HtmlRun *find_run(const char *word)
{
    int wl = (int)strlen(word);
    for (int i = 0; i < html_page.run_count; i++) {
        const HtmlRun *r = &html_page.runs[i];
        if ((int)r->len < wl)
            continue;
        for (int s = 0; s + wl <= (int)r->len; s++) {
            int k = 0;
            while (k < wl && html_page.text[r->off + s + k] == word[k])
                k++;
            if (k == wl)
                return r;
        }
    }
    return 0;
}

static const HtmlBlock *first_block(void)
{
    return html_page.block_count > 0 ? &html_page.blocks[0] : 0;
}

static void test_vars_and_calc(void)
{
    layout(
        "<style>"
        ":root{--gap:10px;--ink:#ff0000}"
        ".box{color:var(--ink);background:rgba(0,0,255,.5);"
        "box-sizing:border-box;"
        "padding:calc(var(--gap) * 2) 5px;border-radius:50%;"
        "width:calc(100% - 40px);text-transform:uppercase}"
        ".miss{color:var(--nope)}"
        "</style><html><body><div class=\"box miss\">hello</div></body></html>", 800);
    const HtmlRun *r = find_run("HELLO");
    const HtmlBlock *b = first_block();
    check("var(): colour expanded", r && (r->color & 0xFFFFFFu) == 0xFF0000u && (r->color >> 24) == 255);
    check("var(): missing keeps old value", r && (r->color & 0xFFFFFFu) != 0u);
    check("calc(): width box", b && b->w == 760);
    check("rgba(): background", b && b->has_bg &&
          (b->bg & 0xFFFFFFu) == 0x0000FFu && (b->bg >> 24) >= 120 && (b->bg >> 24) <= 136);
    check("border-radius: 50%", b && b->radius != 0);
    check("padding-top: calc(10px*2)",
          html_page.lines[0].y == 20);
}

static void test_cascade_boxes(void)
{
    layout(
        "<style>"
        "p{margin:10px 20px 30px 40px;padding:1px 2px 3px 4px;color:blue}"
        "#x{color:green !important}"
        ".a{color:red}"
        "p.a{color:orange}"
        "</style><html><body><p id=\"x\" class=\"a\">hi</p></body></html>", 800);
    const HtmlRun *r = find_run("hi");
    const HtmlBlock *b = first_block();
    check("!important beats later specificity", r && (r->color & 0xFFFFFFu) == 0x2E7D32u);
    check("margin-left offsets block", b && b->x == 40);
    check("margin-left/right shrink width", b && b->w == 740);
    check("padding-left offsets text", html_page.lines[0].x == 44);
    check("margin-top becomes line y", html_page.lines[0].y >= 10);
}

static void test_selectors(void)
{
    layout(
        "<style>"
        "ul > li:nth-child(2){color:#00ff00}"
        "li[data-k=\"v\"]{font-weight:bold}"
        ".x:not(.y){background:#0000ff}"
        ":is(.z,.w){color:#112233}"
        "</style>"
        "<ul><li class=\"a\">one</li><li data-k=\"v\">two</li></ul>"
        "<html><body><div class=\"x\">XX</div><div class=\"z\">ZZ</div></body></html>", 800);
    const HtmlRun *two = find_run("two");
    const HtmlRun *one = find_run("one");
    const HtmlRun *xx = find_run("XX");
    const HtmlRun *zz = find_run("ZZ");
    check("child + nth-child(2)", two && (two->color & 0xFFFFFFu) == 0x00FF00u);
    check("[attr=value] => bold", two && two->font == HTML_FONT_BOLD);
    check(":not(.y) excludes nothing", xx && (xx->bits & 8) &&
          (xx->bg & 0xFFFFFFu) == 0x0000FFu);
    check(":is(.z,.w) matches", zz && (zz->color & 0xFFFFFFu) == 0x112233u);
    check("first child not matched by nth-2", one && (one->color & 0xFFFFFFu) != 0x00FF00u);
}

static void test_media(void)
{
    const char *src =
        "<style>@media (max-width: 500px){p{color:red}}"
        "@media (min-width: 500px){p{color:blue}}"
        "p{text-transform:lowercase}</style><html><body><p>Hi</p></body></html>";
    layout(src, 800);
    const HtmlRun *r = find_run("hi");
    check("media query at 800px", r && (r->color & 0xFFFFFFu) == 0x1565C0u);
    layout(src, 400);
    r = find_run("hi");
    check("media query at 400px", r && (r->color & 0xFFFFFFu) == 0xD32F2Fu);
}

static void test_line_height_nowrap(void)
{
    layout(
        "<style>p{line-height:2;font-size:20px;white-space:nowrap}</style>"
        "<html><body><p>aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa</p></body></html>", 100);
    check("line-height: 2 => 40px", html_page.line_count == 1 &&
          html_page.lines[0].h == 40);
}

static void test_inherit_and_reset(void)
{
    layout(
        "<style>body{color:#ff0000}.b{text-transform:capitalize;"
        "margin-top:5px}</style>"
        "<html><body><div class=\"b\">one two</div><p>plain</p></body></html>", 800);
    const HtmlRun *a = find_run("One");
    const HtmlRun *b = find_run("Two");
    const HtmlRun *p = find_run("plain");
    check("capitalize each word", a && b);
    check("colour inherits to children", p && (p->color & 0xFFFFFFu) == 0xFF0000u);
    check("block margin after previous", p && html_page.line_count >= 2);
}

static const HtmlBlock *find_block_rgb(u32 rgb)
{
    for (int i = 0; i < html_page.block_count; i++) {
        const HtmlBlock *b = &html_page.blocks[i];
        if (b->has_bg && (b->bg & 0xFFFFFFu) == rgb)
            return b;
    }
    return 0;
}

static void test_flex_layout(void)
{
    layout(
        "<style>"
        ".row{display:flex;gap:10px;background:#111}"
        ".a{width:100px;background:#f00}"
        ".b{flex:1;background:#0f0}"
        ".c{width:100px;background:#00f}"
        "</style><div class=\"row\"><div class=\"a\">A</div>"
        "<div class=\"b\">B</div><div class=\"c\">C</div></div>", 600);
    const HtmlBlock *a = find_block_rgb(0xFF0000);
    const HtmlBlock *b = find_block_rgb(0x00FF00);
    const HtmlBlock *c = find_block_rgb(0x0000FF);
    check("flex row: fixed start", a && a->x == 0 && a->w == 100);
    check("flex row: flex-grow fills", b && b->x == 110 && b->w == 380);
    check("flex row: gap before fixed end", c && c->x == 500 && c->w == 100);

    layout(
        "<style>"
        ".col{display:flex;flex-direction:column;gap:8px;"
        "align-items:center;background:#111}"
        ".a{height:20px;width:100px;background:#f00}"
        ".b{height:30px;width:200px;background:#0f0}"
        "</style><div class=\"col\"><div class=\"a\">A</div>"
        "<div class=\"b\">B</div></div>", 600);
    a = find_block_rgb(0xFF0000);
    b = find_block_rgb(0x00FF00);
    check("flex column: align center", a && a->x == 250 && a->y == 0);
    check("flex column: row gap", b && b->x == 200 && b->y == 28);

    layout(
        "<style>"
        ".r{display:flex;justify-content:space-between;align-items:center;"
        "height:60px;background:#111}"
        ".a{width:50px;height:20px;background:#f00}"
        ".b{width:50px;height:40px;background:#0f0}"
        "</style><div class=\"r\"><div class=\"a\">A</div>"
        "<div class=\"b\">B</div></div>", 600);
    a = find_block_rgb(0xFF0000);
    b = find_block_rgb(0x00FF00);
    check("flex space-between", a && a->x == 0 && b && b->x == 550);
    check("flex align-items center", a && a->y == 20 && b && b->y == 10);

    layout(
        "<style>"
        ".r{display:flex;flex-direction:row-reverse;background:#111}"
        ".a{width:50px;height:20px;background:#f00}"
        ".b{width:50px;height:20px;background:#0f0}"
        "</style><div class=\"r\"><div class=\"a\">A</div>"
        "<div class=\"b\">B</div></div>", 600);
    a = find_block_rgb(0xFF0000);
    b = find_block_rgb(0x00FF00);
    check("flex row-reverse order", a && a->x == 550 && b && b->x == 500);
}

static void test_grid_layout(void)
{
    layout(
        "<style>"
        ".g{display:grid;grid-template-columns:100px 1fr 50px;gap:10px;"
        "background:#111}"
        ".a{height:20px;background:#f00}"
        ".b{height:40px;background:#0f0}"
        ".c{height:10px;background:#00f}"
        ".full{grid-column:1 / -1;height:15px;background:#ff0}"
        "</style><div class=\"g\"><div class=\"a\">A</div>"
        "<div class=\"b\">B</div><div class=\"c\">C</div>"
        "<div class=\"full\">F</div></div>", 600);
    const HtmlBlock *a = find_block_rgb(0xFF0000);
    const HtmlBlock *b = find_block_rgb(0x00FF00);
    const HtmlBlock *c = find_block_rgb(0x0000FF);
    const HtmlBlock *f = find_block_rgb(0xFFFF00);
    check("grid: fixed column", a && a->x == 0 && a->w == 100);
    check("grid: 1fr column", b && b->x == 110 && b->w == 430);
    check("grid: third column", c && c->x == 550 && c->w == 50);
    check("grid: row gap + span", f && f->x == 0 && f->y == 50 && f->w == 600);

    layout(
        "<style>"
        ".g{display:grid;grid-template-columns:repeat(auto-fill,minmax(100px,1fr));"
        "gap:10px;background:#111}"
        ".i{height:20px;background:#f00}"
        "</style><div class=\"g\"><div class=\"i\">1</div>"
        "<div class=\"i\">2</div><div class=\"i\">3</div>"
        "<div class=\"i\">4</div></div>", 450);
    const HtmlBlock *i4 = 0;
    int seen = 0;
    for (int k = 0; k < html_page.block_count; k++) {
        const HtmlBlock *blk = &html_page.blocks[k];
        if (blk->has_bg && (blk->bg & 0xFFFFFFu) == 0xFF0000u && ++seen == 4)
            i4 = blk;
    }
    check("grid auto-fill: four columns", i4 && i4->x == 345 && i4->w == 105);
}

static void test_gradient_backgrounds(void)
{
    layout(
        "<html><head><style>"
        "html,body{margin:0;min-height:100%}"
        "body{min-height:100vh;padding:16px;background:"
        "radial-gradient(2px 2px at 12% 22%,rgba(255,255,255,.55),transparent 60%),"
        "radial-gradient(circle at 8% 40%,rgba(150,120,255,.35),transparent 22%),"
        "linear-gradient(135deg,#190a4a 0%,#231470 40%,#1b2d9c 75%,#1a6be0 100%)}"
        ".card{background:#313338;border-radius:8px;height:100px}"
        "</style></head><body><div class=\"card\">x</div></body></html>", 1100);
    const HtmlBlock *body = 0, *card = 0;
    for (int k = 0; k < html_page.block_count; k++) {
        HtmlBlock *blk = &html_page.blocks[k];
        if (blk->grad_n == 3)
            body = blk;
        if (blk->has_bg && (blk->bg & 0xFFFFFFu) == 0x313338u)
            card = blk;
    }
    check("gradient: body layers parsed", body && body->w == 1100);
    check("gradient: card has solid bg only", card && card->grad_n == 0);
    if (!body)
        return;
    HtmlGrad *star = &html_page.grads[body->grad[0]];
    HtmlGrad *glow = &html_page.grads[body->grad[1]];
    HtmlGrad *lin = &html_page.grads[body->grad[2]];
    check("gradient: radial star size/centre",
          star->kind == 2 && star->rx == 2 && star->ry == 2 &&
          star->cx == 12 && star->cy == 22 && star->stop_n == 2);
    check("gradient: circle glow farthest-corner",
          glow->kind == 1 && glow->rx == 0 && glow->cx == 8 &&
          glow->cy == 40 && glow->stop_n == 2);
    check("gradient: linear angle and stops",
          lin->kind == 0 && lin->angle == 135 && lin->stop_n == 4 &&
          lin->stops[0].pos == 0 && lin->stops[0].color == 0xFF190a4au &&
          lin->stops[1].pos == 1638 && lin->stops[3].pos == 4096 &&
          lin->stops[3].color == 0xFF1a6be0u);
    check("gradient: transparent stop keeps alpha 0",
          (star->stops[1].color >> 24) == 0);
}

int main(void)
{
    test_vars_and_calc();
    test_cascade_boxes();
    test_selectors();
    test_media();
    test_line_height_nowrap();
    test_inherit_and_reset();
    test_flex_layout();
    test_grid_layout();
    test_gradient_backgrounds();
    printf("%s (%d failures)\n", failures ? "FAILED" : "all tests passed",
           failures);
    return failures ? 1 : 0;
}
