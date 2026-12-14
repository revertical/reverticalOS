/* Module window: a retained display list plus an event queue. */

#include "rvgui.h"
#include "ui.h"
#include "gfx.h"
#include "assets.h"
#include "string.h"
#include "serial.h"
#include "proc.h"

typedef struct {
    int open;
    int closed;
    char title[48];
    int w, h;
    int cmd_count;
} ModWin;

static ModWin win;
static int owner_pid;           /* the program that opened the window */
static RvGuiCmd cmds[RV_GUI_CMD_MAX];
static RvGuiEvent events[RV_GUI_EVENT_MAX];
static int ev_head, ev_count;
static int content_w, content_h;

static void copy(char *dst, const char *src, int max)
{
    int i = 0;
    if (!src)
        src = "";
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

int rv_gui_active(void)
{
    return win.open;
}

int rv_gui_closed(void)
{
    return win.closed;
}

const char *rv_gui_title(void)
{
    return win.title;
}

int rv_gui_width(void)  { return win.w; }
int rv_gui_height(void) { return win.h; }

int rv_gui_owner(void)
{
    return owner_pid;
}

int rv_gui_open(const char *title, int w, int h)
{
    /* One module window at a time.  A program cannot take the window from
       another that is still running; it gets 0 and can say so. */
    int pid = proc_current_id();
    if (win.open && owner_pid && owner_pid != pid &&
        proc_find(owner_pid) >= 0)
        return 0;

    if (w < 160) w = 160;
    if (h < 100) h = 100;
    if (w > 1600) w = 1600;
    if (h > 1000) h = 1000;

    owner_pid = pid;
    copy(win.title, title && title[0] ? title : "Program", sizeof(win.title));
    win.w = w;
    win.h = h;
    win.open = 1;
    win.closed = 0;
    win.cmd_count = 0;
    ev_head = ev_count = 0;

    ui_module_window(win.title, w, h);
    return 1;
}

void rv_gui_close(void)
{
    win.open = 0;
    win.closed = 1;
    win.cmd_count = 0;
    owner_pid = 0;
}

void rv_gui_notify_close(void)
{
    win.closed = 1;
    rv_gui_push_event(RV_EV_CLOSE, 0, 0, 0);
}

static RvGuiCmd *add_cmd(int type)
{
    if (!win.open)
        return 0;
    if (win.cmd_count >= RV_GUI_CMD_MAX)
        return 0;
    RvGuiCmd *c = &cmds[win.cmd_count++];
    memset(c, 0, sizeof(*c));
    c->type = (u16)type;
    return c;
}

void rv_gui_clear(u32 color)
{
    if (!win.open)
        return;
    /* A clear starts a new frame: everything before it is invisible. */
    win.cmd_count = 0;
    RvGuiCmd *c = add_cmd(RV_GUI_CLEAR);
    if (c) {
        c->x = 0;
        c->y = 0;
        c->w = (i16)win.w;
        c->h = (i16)win.h;
        c->color = color;
    }
}

void rv_gui_rect(int x, int y, int w, int h, u32 color)
{
    RvGuiCmd *c = add_cmd(RV_GUI_RECT);
    if (!c) return;
    c->x = (i16)x; c->y = (i16)y; c->w = (i16)w; c->h = (i16)h;
    c->color = color;
}

void rv_gui_frame(int x, int y, int w, int h, u32 color)
{
    RvGuiCmd *c = add_cmd(RV_GUI_FRAME);
    if (!c) return;
    c->x = (i16)x; c->y = (i16)y; c->w = (i16)w; c->h = (i16)h;
    c->color = color;
}

void rv_gui_round(int x, int y, int w, int h, int radius, u32 color)
{
    RvGuiCmd *c = add_cmd(RV_GUI_ROUND);
    if (!c) return;
    c->x = (i16)x; c->y = (i16)y; c->w = (i16)w; c->h = (i16)h;
    c->color = color;
    c->len = (u16)radius;
}

void rv_gui_line(int x0, int y0, int x1, int y1, u32 color)
{
    RvGuiCmd *c = add_cmd(RV_GUI_LINE);
    if (!c) return;
    c->x = (i16)x0; c->y = (i16)y0;
    c->w = (i16)x1; c->h = (i16)y1;
    c->color = color;
}

static void add_text(int type, int x, int y, const char *text, u32 color)
{
    if (!text)
        return;
    RvGuiCmd *c = add_cmd(type);
    if (!c) return;
    c->x = (i16)x;
    c->y = (i16)y;
    c->color = color;
    int n = 0;
    while (text[n] && n < RV_GUI_TEXT_MAX - 1) {
        c->text[n] = text[n];
        n++;
    }
    c->text[n] = 0;
    c->len = (u16)n;
}

void rv_gui_text(int x, int y, const char *text, u32 color)
{
    add_text(RV_GUI_TEXT, x, y, text, color);
}

void rv_gui_text_big(int x, int y, const char *text, u32 color)
{
    add_text(RV_GUI_TEXT_BIG, x, y, text, color);
}

void rv_gui_present(void)
{
    if (!win.open)
        return;
    ui_module_refresh();
}

int rv_gui_event(RvGuiEvent *out)
{
    if (ev_count <= 0)
        return 0;
    if (out)
        *out = events[ev_head];
    ev_head = (ev_head + 1) % RV_GUI_EVENT_MAX;
    ev_count--;
    return 1;
}

void rv_gui_push_event(int type, int x, int y, int key)
{
    if (ev_count >= RV_GUI_EVENT_MAX) {
        /* Drop the oldest so the queue always holds the latest input. */
        ev_head = (ev_head + 1) % RV_GUI_EVENT_MAX;
        ev_count--;
    }
    int slot = (ev_head + ev_count) % RV_GUI_EVENT_MAX;
    events[slot].type = type;
    events[slot].x = x;
    events[slot].y = y;
    events[slot].key = key;
    ev_count++;
}

/* The window is laid out in the desktop's scale, while a module draws in
   the coordinates it asked for.  Map one to the other. */
static int mx(int origin, int v, int have, int want)
{
    if (want <= 0)
        return origin;
    return origin + v * have / want;
}

/* Called by draw_window inside the window's content clip. */
void rv_gui_paint(int x, int y, int w, int h)
{
    if (!win.open)
        return;
    int mw = win.w, mh = win.h;
    content_w = w;
    content_h = h;

    for (int i = 0; i < win.cmd_count; i++) {
        RvGuiCmd *c = &cmds[i];
        switch (c->type) {
        case RV_GUI_CLEAR:
            gfx_fill_rect(x, y, w, h, c->color);
            break;
        case RV_GUI_RECT:
            gfx_fill_rect(mx(x, c->x, w, mw), mx(y, c->y, h, mh),
                          mx(0, c->w, w, mw), mx(0, c->h, h, mh), c->color);
            break;
        case RV_GUI_FRAME: {
            int fx0 = mx(x, c->x, w, mw), fy0 = mx(y, c->y, h, mh);
            int fw = mx(0, c->w, w, mw), fh = mx(0, c->h, h, mh);
            if (fw < 2) fw = 2;
            if (fh < 2) fh = 2;
            gfx_fill_rect(fx0, fy0, fw, 1, c->color);
            gfx_fill_rect(fx0, fy0 + fh - 1, fw, 1, c->color);
            gfx_fill_rect(fx0, fy0, 1, fh, c->color);
            gfx_fill_rect(fx0 + fw - 1, fy0, 1, fh, c->color);
            break;
        }
        case RV_GUI_ROUND:
            gfx_fill_round(mx(x, c->x, w, mw), mx(y, c->y, h, mh),
                           mx(0, c->w, w, mw), mx(0, c->h, h, mh),
                           c->len > 0 ? mx(0, c->len, w, mw) : 6,
                           c->color, 255);
            break;
        case RV_GUI_LINE: {
            int x0 = mx(x, c->x, w, mw), y0 = mx(y, c->y, h, mh);
            int x1 = mx(x, c->w, w, mw), y1 = mx(y, c->h, h, mh);
            int dx = x1 > x0 ? x1 - x0 : x0 - x1;
            int dy = y1 > y0 ? y1 - y0 : y0 - y1;
            int sx = x0 < x1 ? 1 : -1;
            int sy = y0 < y1 ? 1 : -1;
            int err = dx - dy;
            for (int guard = 0; guard < 4096; guard++) {
                gfx_pixel(x0, y0, c->color, 255);
                if (x0 == x1 && y0 == y1)
                    break;
                int e2 = err * 2;
                if (e2 > -dy) { err -= dy; x0 += sx; }
                if (e2 < dx)  { err += dx; y0 += sy; }
            }
            break;
        }
        case RV_GUI_TEXT:
            gfx_text(&g_font_ui13, mx(x, c->x, w, mw),
                     mx(y, c->y, h, mh) + (int)g_font_ui13.ascent,
                     c->text, c->color, 255, 0);
            break;
        case RV_GUI_TEXT_BIG:
            gfx_text(&g_font_ui15sb, mx(x, c->x, w, mw),
                     mx(y, c->y, h, mh) + (int)g_font_ui15sb.ascent,
                     c->text, c->color, 255, 0);
            break;
        default:
            break;
        }
    }
}

void rv_gui_client(int px, int py, int *x, int *y)
{
    if (x)
        *x = (content_w > 0 && win.w > 0) ? px * win.w / content_w : px;
    if (y)
        *y = (content_h > 0 && win.h > 0) ? py * win.h / content_h : py;
}

int rv_gui_cmd_count(void) { return win.open ? win.cmd_count : 0; }

const RvGuiCmd *rv_gui_cmd(int index)
{
    if (index < 0 || index >= win.cmd_count)
        return 0;
    return &cmds[index];
}
