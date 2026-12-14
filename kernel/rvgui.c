/* Module windows: a retained display list and an event queue per program. */

#include "rvgui.h"
#include "gfx.h"
#include "assets.h"
#include "string.h"
#include "serial.h"
#include "proc.h"

typedef struct {
    int used;                   /* a process owns this slot */
    int open;
    int closed;
    int owner_pid;
    char title[48];
    int w, h;                   /* the size the module draws in */
    int cmd_count;
    int content_w, content_h;   /* the client size of the last paint */
    RvGuiCmd cmds[RV_GUI_CMD_MAX];
    RvGuiEvent events[RV_GUI_EVENT_MAX];
    int ev_head, ev_count;
} ModWin;

static ModWin wins[RV_GUI_WINS];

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

static int clamp_size(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* The window of the process that is calling.  Every window call on the
   module side goes through here, so a program can only touch its own. */
static ModWin *cur(void)
{
    int pid = proc_current_id();
    if (pid <= 0)
        return 0;
    for (int i = 0; i < RV_GUI_WINS; i++)
        if (wins[i].used && wins[i].owner_pid == pid)
            return &wins[i];
    return 0;
}

static ModWin *slot_win(int slot)
{
    if (slot < 0 || slot >= RV_GUI_WINS)
        return 0;
    return &wins[slot];
}

static void clear_events(ModWin *w)
{
    w->ev_head = 0;
    w->ev_count = 0;
}

static void push_event(ModWin *w, int type, int x, int y, int key)
{
    if (!w)
        return;
    if (w->ev_count >= RV_GUI_EVENT_MAX) {
        /* Drop the oldest so the queue always holds the latest input. */
        w->ev_head = (w->ev_head + 1) % RV_GUI_EVENT_MAX;
        w->ev_count--;
    }
    int slot = (w->ev_head + w->ev_count) % RV_GUI_EVENT_MAX;
    w->events[slot].type = type;
    w->events[slot].x = x;
    w->events[slot].y = y;
    w->events[slot].key = key;
    w->ev_count++;
}

int rv_gui_slots(void)
{
    return RV_GUI_WINS;
}

int rv_gui_slot_state(int slot, RvGuiWinInfo *out)
{
    ModWin *w = slot_win(slot);
    if (!w || !w->used)
        return 0;
    if (out) {
        out->open = w->open;
        out->closed = w->closed;
        out->pid = w->owner_pid;
        out->title = w->title;
        out->w = w->w;
        out->h = w->h;
    }
    return 1;
}

int rv_gui_open(const char *title, int w, int h)
{
    int pid = proc_current_id();
    if (pid <= 0)
        return 0;

    w = clamp_size(w, 160, 1600);
    h = clamp_size(h, 100, 1000);

    ModWin *mine = cur();
    if (!mine) {
        for (int i = 0; i < RV_GUI_WINS; i++)
            if (!wins[i].used) {
                mine = &wins[i];
                break;
            }
        if (!mine)
            return 0;
        mine->used = 1;
        mine->owner_pid = pid;
    }

    mine->open = 1;
    mine->closed = 0;
    mine->w = w;
    mine->h = h;
    mine->cmd_count = 0;
    mine->content_w = w;
    mine->content_h = h;
    clear_events(mine);
    copy(mine->title, title && title[0] ? title : "Program",
         sizeof(mine->title));

    return (int)(mine - wins) + 1;
}

void rv_gui_close(void)
{
    ModWin *w = cur();
    if (!w)
        return;
    w->open = 0;
    w->closed = 1;
    w->used = 0;
    w->owner_pid = 0;
    w->cmd_count = 0;
    clear_events(w);
}

void rv_gui_close_pid(int pid)
{
    if (pid <= 0)
        return;
    for (int i = 0; i < RV_GUI_WINS; i++) {
        ModWin *w = &wins[i];
        if (!w->used || w->owner_pid != pid)
            continue;
        memset(w, 0, sizeof(*w));
        return;
    }
}

int rv_gui_active(void)
{
    ModWin *w = cur();
    return w ? w->open : 0;
}

int rv_gui_closed(void)
{
    ModWin *w = cur();
    return w ? w->closed : 1;
}

const char *rv_gui_title(void)
{
    ModWin *w = cur();
    return w ? w->title : "";
}

int rv_gui_width(void)
{
    ModWin *w = cur();
    return w ? w->w : 0;
}

int rv_gui_height(void)
{
    ModWin *w = cur();
    return w ? w->h : 0;
}

static RvGuiCmd *add_cmd(int type)
{
    ModWin *w = cur();
    if (!w || !w->open)
        return 0;
    if (w->cmd_count >= RV_GUI_CMD_MAX)
        return 0;
    RvGuiCmd *c = &w->cmds[w->cmd_count++];
    memset(c, 0, sizeof(*c));
    c->type = (u16)type;
    return c;
}

void rv_gui_clear(u32 color)
{
    ModWin *w = cur();
    if (!w || !w->open)
        return;
    /* A clear starts a new frame: everything before it is invisible. */
    w->cmd_count = 0;
    RvGuiCmd *c = add_cmd(RV_GUI_CLEAR);
    if (c) {
        c->x = 0;
        c->y = 0;
        c->w = (i16)w->w;
        c->h = (i16)w->h;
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
    c->len = (u16)radius;
    c->color = color;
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
    /* The desktop repaints the retained frame on its next pass; a program
       that already runs inside the desktop loop has nothing to flush. */
}

int rv_gui_event(RvGuiEvent *out)
{
    ModWin *w = cur();
    if (!w || w->ev_count <= 0)
        return 0;
    if (out)
        *out = w->events[w->ev_head];
    w->ev_head = (w->ev_head + 1) % RV_GUI_EVENT_MAX;
    w->ev_count--;
    return 1;
}

void rv_gui_slot_click(int slot, int px, int py)
{
    ModWin *w = slot_win(slot);
    if (!w || !w->used || !w->open || w->closed)
        return;
    /* The event carries client pixels; rv_gui_client() maps them into the
       module's own coordinates, so the shell must not pre-scale them. */
    push_event(w, RV_EV_CLICK, px, py, 0);
}

void rv_gui_slot_key(int slot, int key)
{
    ModWin *w = slot_win(slot);
    if (!w || !w->used || !w->open || w->closed)
        return;
    push_event(w, RV_EV_KEY, 0, 0, key);
}

void rv_gui_slot_close(int slot)
{
    ModWin *w = slot_win(slot);
    if (!w || !w->used || w->closed)
        return;
    w->closed = 1;
    push_event(w, RV_EV_CLOSE, 0, 0, 0);
}

void rv_gui_slot_resize(int slot, int w, int h)
{
    ModWin *mw = slot_win(slot);
    if (!mw || !mw->used)
        return;
    mw->w = clamp_size(w, 160, 2048);
    mw->h = clamp_size(h, 100, 1536);
}

/* The window is laid out in the desktop's scale, while a module draws in
   the coordinates it asked for.  Map one to the other. */
static int mx(int origin, int v, int have, int want)
{
    if (want <= 0)
        return origin;
    return origin + v * have / want;
}

/* Called by the shell inside the window's content clip. */
void rv_gui_slot_paint(int slot, int x, int y, int w, int h)
{
    ModWin *win = slot_win(slot);
    if (!win || !win->used || !win->open)
        return;
    int mw = win->w, mh = win->h;
    win->content_w = w;
    win->content_h = h;

    for (int i = 0; i < win->cmd_count; i++) {
        RvGuiCmd *c = &win->cmds[i];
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
    ModWin *w = cur();
    int cw = w ? w->content_w : 0;
    int ch = w ? w->content_h : 0;
    int mw = w ? w->w : 0;
    int mh = w ? w->h : 0;
    if (x)
        *x = (cw > 0 && mw > 0) ? px * mw / cw : px;
    if (y)
        *y = (ch > 0 && mh > 0) ? py * mh / ch : py;
}
