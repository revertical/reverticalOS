/* gui.lib - window frames and widgets.
 *
 * Everything here is stateless drawing.  The shell owns the geometry, the
 * hover and focus flags and the palette; the toolkit turns those into the
 * pixels a desktop is made of.  It draws through gfx.lib, which the kernel
 * loads first.
 */

#include "gui.h"
#include "gfx.h"
#include "string.h"
#include "trig.h"

static const FontDef *faces[GUI_FONT_COUNT];
static int scale_pct = 100;

/* The default palette matches the desktop: a pale panel, a blue accent and
   dark ink.  The shell replaces it when the user picks another accent. */
static GuiTheme theme = {
    0xF3F7FEu,      /* panel */
    0xDCE4F2u,      /* panel_line */
    0xF6F9FEu,      /* surface */
    0x16213Bu,      /* ink */
    0x5A6685u,      /* ink_soft */
    0x8792ACu,      /* muted */
    0x3C74FFu,      /* accent */
    0xFFFFFFu,      /* on_accent */
    0x2FBF71u,      /* ok */
    0xE8A33Du,      /* warn */
    0xE5484Du,      /* error */
    205             /* panel_alpha */
};

int gui_px(int v)
{
    return (v * scale_pct + 50) / 100;
}

int gui_scale(void)
{
    return scale_pct;
}

void gui_set_scale(int percent)
{
    scale_pct = percent > 0 ? percent : 100;
}

void gui_fonts(const FontDef *ui13, const FontDef *ui15,
               const FontDef *ui15sb, const FontDef *title19)
{
    faces[GUI_FONT_UI13] = ui13;
    faces[GUI_FONT_UI15] = ui15;
    faces[GUI_FONT_UI15SB] = ui15sb;
    faces[GUI_FONT_TITLE19] = title19;
}

const GuiTheme *gui_theme(void)
{
    return &theme;
}

void gui_theme_set(const GuiTheme *t)
{
    if (t)
        theme = *t;
}

static const FontDef *face_of(int face)
{
    if (face < 0 || face >= GUI_FONT_COUNT)
        return 0;
    return faces[face];
}

/* Mix b into a: k = 0 keeps a, k = 255 gives b. */
static u32 mixc(u32 a, u32 b, int k)
{
    int inv = 255 - k;
    int r = (((int)((a >> 16) & 0xFF) * inv) + (int)((b >> 16) & 0xFF) * k)
            / 255;
    int g = (((int)((a >> 8) & 0xFF) * inv) + (int)((b >> 8) & 0xFF) * k)
            / 255;
    int bl = (((int)(a & 0xFF) * inv) + (int)(b & 0xFF) * k) / 255;
    return ((u32)r << 16) | ((u32)g << 8) | (u32)bl;
}

/* ------------------------------------------------------------------------- */
/*  Text and lines                                                           */
/* ------------------------------------------------------------------------- */
int gui_text_width(int face, const char *s)
{
    const FontDef *f = face_of(face);
    if (!f || !s)
        return 0;
    return gfx_text_width(f, s, 0);
}

void gui_text(int face, int x, int baseline, const char *s, u32 color,
              u8 alpha)
{
    const FontDef *f = face_of(face);
    if (!f || !s)
        return;
    gfx_text(f, x, baseline, s, color, alpha, 0);
}

void gui_text_tracked(int face, int x, int baseline, const char *s,
                      u32 color, u8 alpha, int tracking)
{
    const FontDef *f = face_of(face);
    if (!f || !s)
        return;
    gfx_text(f, x, baseline, s, color, alpha, tracking);
}

void gui_text_center(int face, int cx, int baseline, const char *s,
                     u32 color, u8 alpha)
{
    gui_text(face, cx - gui_text_width(face, s) / 2, baseline, s,
             color, alpha);
}

void gui_text_fit(int face, int x, int baseline, const char *s, int max_w,
                  u32 color, u8 alpha)
{
    if (gui_text_width(face, s) <= max_w) {
        gui_text(face, x, baseline, s, color, alpha);
        return;
    }
    char buf[68];
    int len = (int)strlen(s);
    if (len > 63)
        len = 63;
    int n = 0;
    while (n < len) {
        buf[n] = s[n];
        buf[n + 1] = 0;
        if (gui_text_width(face, buf) > max_w - gui_text_width(face, "..."))
            break;
        n++;
    }
    buf[n] = 0;
    for (int k = 0; k < 3; k++)
        buf[n++] = '.';
    buf[n] = 0;
    gui_text(face, x, baseline, buf, color, alpha);
}

void gui_rule(int x0, int y0, int x1, int y1, u32 color, u8 alpha)
{
    int dx = x1 - x0, dy = y1 - y0;
    int sx = dx > 0 ? 1 : -1;
    int sy = dy > 0 ? 1 : -1;
    dx = dx > 0 ? dx : -dx;
    dy = dy > 0 ? dy : -dy;
    if (dx >= dy) {
        int e = -dx;
        for (int i = 0; i <= dx; i++) {
            gfx_pixel(x0, y0, color, alpha);
            e += 2 * dy;
            if (e >= 0) {
                y0 += sy;
                e -= 2 * dx;
            }
            x0 += sx;
        }
    } else {
        int e = -dy;
        for (int i = 0; i <= dy; i++) {
            gfx_pixel(x0, y0, color, alpha);
            e += 2 * dx;
            if (e >= 0) {
                x0 += sx;
                e -= 2 * dy;
            }
            y0 += sy;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  Surfaces                                                                 */
/* ------------------------------------------------------------------------- */
void gui_panel(GuiRect r, int radius, u32 fill, u8 fill_alpha, u32 border,
               u8 border_alpha)
{
    gfx_panel(r.x, r.y, r.w, r.h, radius, fill, fill_alpha, border,
              border_alpha);
}

void gui_shadow(GuiRect r, int radius, int dy, int spread, u8 alpha)
{
    gfx_shadow_round(r.x, r.y + dy, r.w, r.h, radius, spread, 0x050B18,
                     alpha);
}

void gui_glass(GuiRect r, int radius, int shadow)
{
    if (shadow)
        gfx_shadow_round(r.x, r.y + gui_px(3), r.w, r.h, radius,
                         gui_px(15), 0x060D1C, 80);
    gfx_panel(r.x, r.y, r.w, r.h, radius, theme.panel, theme.panel_alpha,
              0xFFFFFF, 150);
}

void gui_badge(int cx, int cy, u32 color, int radius)
{
    gfx_fill_circle(cx, cy, radius, color, 70);
    gfx_fill_circle(cx, cy, radius - gui_px(2), color, 255);
    gfx_fill_circle(cx - radius / 3, cy - radius / 3, radius / 3,
                    0xFFFFFF, 90);
}

static u32 iridescent(int t)
{
    static const u32 stops[5] = {
        0x59E6D6u, 0x3C74FFu, 0x9A5CFFu, 0xF05FAEu, 0x59E6D6u
    };
    t &= 255;
    int seg = t * 4 / 256;
    int k = (t * 4) % 256;
    return mixc(stops[seg], stops[seg + 1], k);
}

void gui_rainbow_border(GuiRect r, int radius)
{
    int steps_edge_x = (r.w - 2 * radius) / 2;
    int steps_edge_y = (r.h - 2 * radius) / 2;
    int corner_steps = 16;
    int total = 2 * steps_edge_x + 2 * steps_edge_y + 4 * corner_steps;
    if (total < 4)
        total = 4;
    int step = 0;

    for (int i = 0; i < steps_edge_x; i++, step++)
        gfx_fill_rect(r.x + radius + i * 2, r.y, 2, 2,
                      iridescent(step * 255 / total));
    for (int i = 0; i <= corner_steps; i++, step++) {
        int a = (270 + i * 90 / corner_steps) * 256 / 360;
        int px = r.x + r.w - 1 - radius + radius * cos_i(a) / 65536;
        int py = r.y + radius + radius * sin_i(a) / 65536;
        gfx_fill_rect(px, py, 2, 2, iridescent(step * 255 / total));
    }
    for (int i = 0; i < steps_edge_y; i++, step++)
        gfx_fill_rect(r.x + r.w - 2, r.y + radius + i * 2, 2, 2,
                      iridescent(step * 255 / total));
    for (int i = 0; i <= corner_steps; i++, step++) {
        int a = (i * 90 / corner_steps) * 256 / 360;
        int px = r.x + r.w - 1 - radius + radius * cos_i(a) / 65536;
        int py = r.y + r.h - 1 - radius + radius * sin_i(a) / 65536;
        gfx_fill_rect(px, py, 2, 2, iridescent(step * 255 / total));
    }
    for (int i = 0; i < steps_edge_x; i++, step++)
        gfx_fill_rect(r.x + r.w - radius - 2 - i * 2, r.y + r.h - 2, 2, 2,
                      iridescent(step * 255 / total));
    for (int i = 0; i <= corner_steps; i++, step++) {
        int a = (90 + i * 90 / corner_steps) * 256 / 360;
        int px = r.x + radius + radius * cos_i(a) / 65536;
        int py = r.y + r.h - 1 - radius + radius * sin_i(a) / 65536;
        gfx_fill_rect(px, py, 2, 2, iridescent(step * 255 / total));
    }
    for (int i = 0; i < steps_edge_y; i++, step++)
        gfx_fill_rect(r.x, r.y + r.h - radius - 2 - i * 2, 2, 2,
                      iridescent(step * 255 / total));
    for (int i = 0; i <= corner_steps; i++, step++) {
        int a = (180 + i * 90 / corner_steps) * 256 / 360;
        int px = r.x + radius + radius * cos_i(a) / 65536;
        int py = r.y + radius + radius * sin_i(a) / 65536;
        gfx_fill_rect(px, py, 2, 2, iridescent(step * 255 / total));
    }
}

/* ------------------------------------------------------------------------- */
/*  Window chrome                                                            */
/* ------------------------------------------------------------------------- */
void gui_window_button_rects(GuiRect r, GuiRect *min, GuiRect *close)
{
    int d = gui_px(20);
    int cy = r.y + gui_px(14);
    if (min) {
        min->x = r.x + r.w - gui_px(70);
        min->y = cy;
        min->w = d;
        min->h = d;
    }
    if (close) {
        close->x = r.x + r.w - gui_px(40);
        close->y = cy;
        close->w = d;
        close->h = d;
    }
}

void gui_min_button(int cx, int cy, int hot)
{
    gfx_fill_circle(cx, cy, gui_px(10), hot ? 0xE2E9F6u : 0xEDF1F9u, 255);
    gfx_fill_round(cx - gui_px(4), cy - gui_px(1), gui_px(9), gui_px(2),
                   gui_px(1), 0x93A0B8, 255);
}

void gui_close_button(int cx, int cy, int hot)
{
    u32 dot = hot ? theme.error : 0x93A0B8;
    gfx_fill_circle(cx, cy, gui_px(10), hot ? 0xFFDDE0u : 0xE9EEF8u, 255);
    gui_rule(cx - gui_px(3), cy - gui_px(3), cx + gui_px(3), cy + gui_px(3),
             dot, 255);
    gui_rule(cx - gui_px(3), cy + gui_px(3), cx + gui_px(3), cy - gui_px(3),
             dot, 255);
}

void gui_window_frame(GuiRect r, const char *title, u32 tint,
                      int min_hot, int close_hot)
{
    int radius = gui_px(17);

    gfx_shadow_round(r.x, r.y + gui_px(7), r.w, r.h, radius, gui_px(18),
                     0x050B18, 95);
    /* Windows stay nearly opaque: the panels behind them are the glass. */
    gfx_panel(r.x, r.y, r.w, r.h, radius, theme.panel, 247, 0xFFFFFF, 200);

    gui_badge(r.x + gui_px(24), r.y + gui_px(26), tint, gui_px(6));
    if (title && title[0])
        gui_text(GUI_FONT_UI15SB, r.x + gui_px(40), r.y + gui_px(31),
                 title, theme.ink, 250);

    gui_min_button(r.x + r.w - gui_px(60), r.y + gui_px(24), min_hot);
    gui_close_button(r.x + r.w - gui_px(30), r.y + gui_px(24), close_hot);

    gfx_fill_rect(r.x + gui_px(16), r.y + gui_px(50), r.w - gui_px(32), 1,
                  theme.panel_line);
}

/* ------------------------------------------------------------------------- */
/*  Widgets                                                                  */
/* ------------------------------------------------------------------------- */
void gui_button(GuiRect r, const char *label, const GuiState *st,
                const GuiStyle *style)
{
    int hot = st && st->hot;
    int down = st && st->pressed;
    int enabled = !st || st->enabled;
    int face = style ? style->face : GUI_FONT_UI15SB;
    int radius = style && style->radius ? style->radius : gui_px(12);
    u32 base = style ? style->fill : theme.accent;
    u32 ink = style ? style->ink : theme.on_accent;
    u32 hover = style && style->fill_hot ? style->fill_hot
                                         : mixc(base, 0xFFFFFF, 46);

    if (!enabled) {
        base = 0xC9D4E6u;
        hover = base;
        down = 0;
        hot = 0;
    }

    if (style && style->shadow)
        gfx_shadow_round(r.x, r.y + gui_px(3), r.w, r.h, radius, gui_px(8),
                         0x050B18, 55);
    gfx_fill_round(r.x, r.y, r.w, r.h, radius,
                   down ? base : (hot ? hover : base), 255);
    if (label && label[0])
        gui_text_center(face, r.x + r.w / 2, r.y + r.h / 2 + gui_px(6),
                        label, ink, 250);
}

void gui_field(GuiRect r, const char *text, const char *placeholder,
               int password, const GuiState *st, const GuiStyle *style)
{
    int focused = st && st->focused;
    int enabled = !st || st->enabled;
    int face = style ? style->face : GUI_FONT_UI13;
    int radius = style && style->radius ? style->radius : gui_px(9);
    u32 fill = focused ? 0xFFFFFFu : theme.surface;
    u32 ink = enabled ? theme.ink : theme.muted;

    gfx_panel(r.x, r.y, r.w, r.h, radius, fill, 255,
              focused ? theme.accent : theme.panel_line,
              focused ? 220 : 170);

    char shown[64];
    const char *s = text ? text : "";
    if (password) {
        int n = (int)strlen(s);
        if (n > 63)
            n = 63;
        for (int i = 0; i < n; i++)
            shown[i] = '*';
        shown[n] = 0;
        s = shown;
    }

    int baseline = r.y + r.h / 2 + gui_px(5);
    int tx = r.x + gui_px(12);
    if (!s[0]) {
        if (placeholder)
            gui_text(face, tx, baseline, placeholder, 0x9AA5BBu, 210);
    } else {
        gui_text(face, tx, baseline, s, ink, 242);
    }

    if (focused && st->caret) {
        int cx = tx + gui_text_width(face, s);
        if (cx > r.x + r.w - gui_px(8))
            cx = r.x + r.w - gui_px(8);
        gfx_fill_rect(cx + 1, r.y + gui_px(9), 1, r.h - gui_px(18),
                      theme.accent);
    }
}

void gui_switch(GuiRect r, int on, int hot)
{
    int radius = r.h / 2;
    u32 track = on ? theme.accent : 0xC9D4E6u;

    if (hot)
        gfx_fill_round(r.x - gui_px(2), r.y - gui_px(2), r.w + gui_px(4),
                       r.h + gui_px(4), radius + gui_px(2), theme.accent, 40);
    gfx_fill_round(r.x, r.y, r.w, r.h, radius, track, 255);

    int kx = on ? r.x + r.w - radius - gui_px(1) : r.x + radius + gui_px(1);
    gfx_fill_circle(kx, r.y + radius, radius - gui_px(2), 0xFFFFFF, 255);
    if (on)
        gfx_fill_circle(kx, r.y + radius, radius - gui_px(6), theme.accent,
                        255);
}

int gui_checkbox_hit(GuiRect r, const char *label, int mx, int my)
{
    int w = r.w;
    if (label && label[0])
        w += gui_px(9) + gui_text_width(GUI_FONT_UI13, label);
    return mx >= r.x && mx < r.x + w && my >= r.y && my < r.y + r.h;
}

void gui_checkbox(GuiRect r, const char *label, int checked, int hot,
                  const GuiState *st)
{
    int enabled = !st || st->enabled;
    int radius = gui_px(5);
    u32 fill = checked ? theme.accent : 0xFFFFFFu;
    u32 border = checked ? theme.accent : theme.panel_line;

    if (!enabled) {
        fill = 0xF1F4FAu;
        border = 0xE2E8F2u;
    } else if (hot && !checked) {
        fill = 0xF0F5FFu;
        border = theme.accent;
    }

    gfx_panel(r.x, r.y, r.w, r.h, radius, fill, 255, border, 235);
    if (checked) {
        int cx = r.x + r.w / 2;
        int cy = r.y + r.h / 2;
        gui_rule(cx - gui_px(4), cy, cx - gui_px(1), cy + gui_px(3),
                 0xFFFFFF, 255);
        gui_rule(cx - gui_px(1), cy + gui_px(3), cx + gui_px(4),
                 cy - gui_px(3), 0xFFFFFF, 255);
    }
    if (label && label[0])
        gui_text(GUI_FONT_UI13, r.x + r.w + gui_px(9),
                 r.y + r.h / 2 + gui_px(5), label,
                 enabled ? theme.ink : theme.muted, 240);
}

void gui_progress(GuiRect r, int permille, int state, int phase)
{
    int radius = r.h / 2;

    if (state == GUI_PROGRESS_IDLE) {
        gfx_fill_round(r.x, r.y, r.w, r.h, radius, 0xE6ECF6u, 255);
        return;
    }

    u32 color = theme.accent;
    if (state == GUI_PROGRESS_DONE)
        color = theme.ok;
    else if (state == GUI_PROGRESS_FAILED)
        color = theme.error;

    gfx_fill_round(r.x, r.y, r.w, r.h, radius, 0xD8E1F0u, 255);

    if (state == GUI_PROGRESS_RUNNING && permille < 0) {
        int seg = r.w / 5;
        if (seg < gui_px(24))
            seg = gui_px(24);
        if (seg > r.w)
            seg = r.w;
        int span = r.w + seg;
        int x0 = r.x - seg + (int)(((u32)(phase & 255) * (u32)span) / 256u);
        int x1 = x0 + seg;
        if (x0 < r.x)
            x0 = r.x;
        if (x1 > r.x + r.w)
            x1 = r.x + r.w;
        if (x1 > x0)
            gfx_fill_round(x0, r.y, x1 - x0, r.h, radius, color, 235);
        return;
    }

    int p = permille;
    if (p < 0)
        p = 0;
    if (p > 1000)
        p = 1000;
    int w = r.w * p / 1000;
    if (w > 0) {
        if (w < r.h)
            w = r.h;
        gfx_fill_round(r.x, r.y, w, r.h, radius, color, 255);
    }
}

u32 gui_hue_rgb(int hue)
{
    hue %= 360;
    if (hue < 0)
        hue += 360;
    int seg = hue / 60;
    int f = (hue % 60) * 255 / 60;
    int q = 255 - f;
    int r, g, b;
    switch (seg) {
    case 0:  r = 255; g = f;   b = 0;   break;
    case 1:  r = q;   g = 255; b = 0;   break;
    case 2:  r = 0;   g = 255; b = f;   break;
    case 3:  r = 0;   g = q;   b = 255; break;
    case 4:  r = f;   g = 0;   b = 255; break;
    default: r = 255; g = 0;   b = q;   break;
    }
    return ((u32)r << 16) | ((u32)g << 8) | (u32)b;
}

void gui_hue_bar(GuiRect r, int hue)
{
    if (r.w <= 0 || r.h <= 0)
        return;
    for (int i = 0; i < r.w; i++)
        gfx_fill_rect(r.x + i, r.y, 1, r.h, gui_hue_rgb(i * 360 / r.w));

    int sel = hue % 360;
    if (sel < 0)
        sel += 360;
    int sx = r.x + sel * r.w / 360;
    gfx_fill_rect_a(sx - gui_px(1), r.y - gui_px(2), gui_px(3),
                    r.h + gui_px(4), 0xFFFFFF, 255);
    gfx_fill_rect_a(sx, r.y - gui_px(1), 1, r.h + gui_px(2), 0x16213Bu, 160);
}

int gui_hue_at(GuiRect r, int mx, int my)
{
    if (r.w <= 0 || r.h <= 0)
        return -1;
    if (mx < r.x || mx >= r.x + r.w || my < r.y || my >= r.y + r.h)
        return -1;
    return (mx - r.x) * 360 / r.w;
}

void gui_swatch(GuiRect r, u32 color, int selected)
{
    int radius = gui_px(7);
    if (selected)
        gfx_panel(r.x - gui_px(3), r.y - gui_px(3), r.w + gui_px(6),
                  r.h + gui_px(6), radius + gui_px(2), 0xFFFFFF, 255,
                  theme.accent, 255);
    else
        gfx_panel(r.x - gui_px(1), r.y - gui_px(1), r.w + gui_px(2),
                  r.h + gui_px(2), radius, 0xFFFFFF, 255, theme.panel_line,
                  200);
    gfx_fill_round(r.x, r.y, r.w, r.h, radius, color, 255);
}

/* ------------------------------------------------------------------------- */
/*  Style presets                                                            */
/* ------------------------------------------------------------------------- */
void gui_style_primary(GuiStyle *s)
{
    s->radius = gui_px(12);
    s->face = GUI_FONT_UI15SB;
    s->fill = theme.accent;
    s->fill_hot = mixc(theme.accent, 0xFFFFFF, 46);
    s->ink = theme.on_accent;
    s->shadow = 1;
}

void gui_style_secondary(GuiStyle *s)
{
    s->radius = gui_px(8);
    s->face = GUI_FONT_UI13;
    s->fill = 0xE9EEF8u;
    s->fill_hot = 0xDCE6F6u;
    s->ink = theme.ink;
    s->shadow = 0;
}

void gui_style_field(GuiStyle *s)
{
    s->radius = gui_px(9);
    s->face = GUI_FONT_UI13;
    s->fill = theme.surface;
    s->fill_hot = 0xFFFFFFu;
    s->ink = theme.ink;
    s->shadow = 0;
}
