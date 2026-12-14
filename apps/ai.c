/* ai.rvx - the Revertical AI window.
 *
 * The assistant is still a designed shell: a Groq API key dialog, welcome
 * state, suggestion chips and a composer.  It lives out here in a module so
 * the desktop kernel only keeps the dock icon and the launcher, not the
 * window contents.  The module builds a frame through the retained display
 * list and sleeps between repaints, so the rest of the desktop keeps running.
 *
 * The key is held in this process only: there is no module file API yet, so
 * it lasts until the window closes.  No model call is made - the chat itself
 * arrives with a later build.
 */

typedef unsigned int u32;

enum {
    RV_EV_NONE = 0,
    RV_EV_CLICK,
    RV_EV_KEY,
    RV_EV_CLOSE
};

typedef struct {
    int type;
    int x, y;
    int key;
} RvGuiEvent;

extern void rv_print(const char *s);
extern int  rv_gui_open(const char *title, int w, int h);
extern void rv_gui_close(void);
extern int  rv_gui_closed(void);
extern int  rv_gui_width(void);
extern int  rv_gui_height(void);
extern void rv_gui_clear(u32 color);
extern void rv_gui_rect(int x, int y, int w, int h, u32 color);
extern void rv_gui_round(int x, int y, int w, int h, int r, u32 color);
extern void rv_gui_line(int x0, int y0, int x1, int y1, u32 color);
extern void rv_gui_text(int x, int y, const char *s, u32 color);
extern void rv_gui_text_big(int x, int y, const char *s, u32 color);
extern void rv_gui_present(void);
extern int  rv_gui_event(RvGuiEvent *ev);
extern void rv_gui_client(int px, int py, int *x, int *y);
extern void rv_wait_ms(u32 ms);

#define C_PANEL  0xFFFFFFu
#define C_INK    0x16213Bu
#define C_SOFT   0x68748Fu
#define C_HINT   0x98A3BAu
#define C_LINE   0xCFDCFAu
#define C_TINT   0xF2F6FFu
#define C_ACCENT 0x3C74FFu
#define C_TEAL   0x16C6C8u
#define C_PURPLE 0x8A5CFFu
#define C_RED    0xC2353Bu
#define C_GREEN  0x1F8F5Fu

#define WIN_W 560
#define WIN_H 360
#define KEY_MAX 80

typedef struct {
    const char *label;
    u32 tint;
} Chip;

static const Chip chips[3] = {
    { "Summarise my day", C_TEAL },
    { "Write some code", C_ACCENT },
    { "Explain orbital mechanics", C_PURPLE },
};

/* The key the dialog saved, and the line being typed. */
static char saved_key[KEY_MAX + 1];
static int saved_len;
static char draft[KEY_MAX + 1];
static int draft_len;
static int dialog_open = 1;
static int reveal;
static char note[96];

static int text_len(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static void copy_str(char *dst, const char *src, int max)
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

/* The window can be resized, so every layout asks for the size it has now.
   Below the smallest sensible size the layout keeps that size and the
   window clips it rather than squeezing the controls into nothing. */
static int win_w(void)
{
    int w = rv_gui_width();
    return w >= 320 ? w : 320;
}

static int win_h(void)
{
    int h = rv_gui_height();
    return h >= 240 ? h : 240;
}

static int in_rect(int x, int y, int w, int h, int px, int py)
{
    return px >= x && py >= y && px < x + w && py < y + h;
}

/* ------------------------------------------------------------- geometry --- */
static void dialog_rect(int *x, int *y, int *w, int *h)
{
    int ww = win_w();
    int hh = win_h();
    int cw = ww - 56;
    if (cw > 470) cw = 470;
    if (cw < 300) cw = 300;
    *w = cw;
    *h = 244;
    *x = (ww - cw) / 2;
    *y = (hh - 244) / 2;
    if (*y < 12) *y = 12;
}

static void field_rect(int *x, int *y, int *w, int *h)
{
    int dx, dy, dw, dh;
    dialog_rect(&dx, &dy, &dw, &dh);
    *x = dx + 24;
    *y = dy + 104;
    *w = dw - 48;
    *h = 34;
}

static void show_rect(int *x, int *y, int *w, int *h)
{
    int fx, fy, fw, fh;
    field_rect(&fx, &fy, &fw, &fh);
    *w = 54;
    *h = 24;
    *x = fx + fw - *w - 8;
    *y = fy + 5;
}

static void save_rect(int *x, int *y, int *w, int *h)
{
    int dx, dy, dw, dh;
    dialog_rect(&dx, &dy, &dw, &dh);
    *x = dx + 24;
    *y = dy + dh - 52;
    *w = 118;
    *h = 32;
}

static void cancel_rect(int *x, int *y, int *w, int *h)
{
    int sx, sy, sw, sh;
    save_rect(&sx, &sy, &sw, &sh);
    *x = sx + sw + 12;
    *y = sy;
    *w = 96;
    *h = 32;
}

static void key_pill_rect(int *x, int *y, int *w, int *h)
{
    *w = 132;
    *h = 30;
    *x = win_w() - *w - 20;
    *y = 22;
}

/* --------------------------------------------------------------- actions --- */
static void note_set(const char *text)
{
    copy_str(note, text, sizeof(note));
}

static void open_dialog(void)
{
    copy_str(draft, saved_key, sizeof(draft));
    draft_len = saved_len;
    dialog_open = 1;
    reveal = 0;
    note[0] = 0;
}

static void save_key(void)
{
    if (draft_len == 0) {
        note_set("Type your Groq API key first.");
        return;
    }
    if (!(draft[0] == 'g' && draft[1] == 's' && draft[2] == 'k' &&
          draft[3] == '_')) {
        note_set("A Groq key starts with gsk_.");
        return;
    }
    copy_str(saved_key, draft, sizeof(saved_key));
    saved_len = draft_len;
    dialog_open = 0;
    note[0] = 0;
    rv_print("ai: Groq key saved for this session\n");
}

static void dialog_key(int key)
{
    if (key == 0x1B) {              /* Esc: keep the saved key */
        dialog_open = 0;
        note[0] = 0;
        return;
    }
    if (key == '\n' || key == 13) {
        save_key();
        return;
    }
    if (key == '\b') {
        if (draft_len > 0)
            draft[--draft_len] = 0;
        return;
    }
    if (key >= 0x20 && key < 0x7F && draft_len < KEY_MAX) {
        draft[draft_len++] = (char)key;
        draft[draft_len] = 0;
    }
}

static void dialog_click(int px, int py)
{
    int x, y, w, h;

    show_rect(&x, &y, &w, &h);
    if (in_rect(x, y, w, h, px, py)) {
        reveal = !reveal;
        return;
    }
    save_rect(&x, &y, &w, &h);
    if (in_rect(x, y, w, h, px, py)) {
        save_key();
        return;
    }
    cancel_rect(&x, &y, &w, &h);
    if (in_rect(x, y, w, h, px, py)) {
        dialog_open = 0;
        note[0] = 0;
        return;
    }
}

/* ----------------------------------------------------------------- paint --- */
static void draw_key_pill(void)
{
    int x, y, w, h;
    key_pill_rect(&x, &y, &w, &h);
    const char *label = saved_len ? "Change key" : "Add Groq key";
    rv_gui_round(x, y, w, h, 15, C_LINE);
    rv_gui_round(x + 1, y + 1, w - 2, h - 2, 14, C_PANEL);
    rv_gui_text(x + 18, y + 8, label, C_ACCENT);
}

static void draw_main(void)
{
    int ww = win_w();
    int hh = win_h();

    rv_gui_clear(C_PANEL);

    /* Assistant badge. */
    rv_gui_round(20, 20, 46, 46, 23, C_PURPLE);
    rv_gui_text(34, 32, "AI", C_PANEL);

    rv_gui_text_big(82, 20, "Hello, Revertical.", C_INK);
    if (saved_len) {
        rv_gui_text(82, 48, "Groq key saved for this session. The model",
                    C_SOFT);
        rv_gui_text(82, 62, "link arrives with the next build.", C_SOFT);
    } else {
        rv_gui_text(82, 48, "No Groq API key yet. The model link",
                    C_SOFT);
        rv_gui_text(82, 62, "arrives with the next build.", C_SOFT);
    }

    draw_key_pill();

    /* Suggestion chips.  The module has no text metric, so the width comes
       from the label length; the desktop scales the frame as one piece. */
    for (int i = 0; i < 3; i++) {
        int cy = 106 + i * 40;
        int cw = text_len(chips[i].label) * 7 + 40;
        rv_gui_round(20, cy, cw, 30, 15, C_LINE);
        rv_gui_round(21, cy + 1, cw - 2, 28, 14, C_PANEL);
        rv_gui_round(33, cy + 11, 8, 8, 4, chips[i].tint);
        rv_gui_text(50, cy + 8, chips[i].label, C_INK);
    }

    /* Composer: still a shell, the chat is not wired up. */
    int iy = hh - 58;
    if (iy < 220) iy = 220;
    rv_gui_round(20, iy, ww - 40, 40, 20, C_LINE);
    rv_gui_round(21, iy + 1, ww - 42, 38, 19, C_PANEL);
    rv_gui_text(38, iy + 13, "Ask anything...", C_HINT);

    int sx = ww - 40;
    rv_gui_round(sx, iy + 6, 28, 28, 14, C_ACCENT);
    rv_gui_line(sx + 9, iy + 20, sx + 18, iy + 14, C_PANEL);
    rv_gui_line(sx + 18, iy + 14, sx + 16, iy + 23, C_PANEL);
    rv_gui_line(sx + 16, iy + 23, sx + 12, iy + 21, C_PANEL);
}

static void draw_dialog(void)
{
    int x, y, w, h;
    dialog_rect(&x, &y, &w, &h);

    /* The card sits over the welcome screen, so the window still reads as
       one surface.  There is no alpha in the display list: a solid card
       with a hairline border is the dialog. */
    rv_gui_round(x, y, w, h, 14, C_LINE);
    rv_gui_round(x + 1, y + 1, w - 2, h - 2, 13, C_PANEL);

    /* Badge and heading. */
    rv_gui_round(x + 24, y + 20, 40, 40, 20, C_PURPLE);
    rv_gui_text(x + 35, y + 30, "AI", C_PANEL);
    rv_gui_text_big(x + 76, y + 22, "Connect Revertical AI", C_INK);

    rv_gui_text(x + 24, y + 70,
                "Paste your Groq API key (it starts with gsk_). It is",
                C_SOFT);
    rv_gui_text(x + 24, y + 84,
                "used for model calls and kept only while this window",
                C_SOFT);

    /* The key field. */
    int fx, fy, fw, fh;
    field_rect(&fx, &fy, &fw, &fh);
    rv_gui_round(fx, fy, fw, fh, 9, C_LINE);
    rv_gui_round(fx + 1, fy + 1, fw - 2, fh - 2, 8, C_PANEL);

    int fit = (fw - 84) / 7;
    if (fit < 8) fit = 8;
    int start = 0;
    if (draft_len > fit)
        start = draft_len - fit;

    char shown[KEY_MAX + 1];
    int n = 0;
    for (int i = start; i < draft_len && n < KEY_MAX; i++) {
        shown[n] = reveal ? draft[i] : '*';
        n++;
    }
    shown[n] = 0;
    if (n == 0)
        rv_gui_text(fx + 12, fy + 10, "gsk_...", C_HINT);
    else
        rv_gui_text(fx + 12, fy + 10, shown, C_INK);

    if (!reveal && draft_len > 0) {
        /* A short caret after the last character. */
        int caret = fx + 12 + n * 7;
        rv_gui_rect(caret, fy + 9, 2, 17, C_ACCENT);
    }

    int sx, sy, sw, sh;
    show_rect(&sx, &sy, &sw, &sh);
    rv_gui_text(sx + 4, sy + 5, reveal ? "Hide" : "Show", C_ACCENT);

    /* Save and cancel. */
    int bx, by, bw, bh;
    save_rect(&bx, &by, &bw, &bh);
    rv_gui_round(bx, by, bw, bh, 9, C_ACCENT);
    rv_gui_text(bx + 22, by + 8, "Save key", C_PANEL);

    cancel_rect(&bx, &by, &bw, &bh);
    rv_gui_round(bx, by, bw, bh, 9, C_LINE);
    rv_gui_round(bx + 1, by + 1, bw - 2, bh - 2, 8, C_PANEL);
    rv_gui_text(bx + 22, by + 8, "Cancel", C_INK);

    if (note[0])
        rv_gui_text(x + 24, y + 152, note, C_RED);
    else if (saved_len) {
        rv_gui_text(x + 24, y + 152,
                    "A key is already saved. Save replaces it.", C_HINT);
    } else {
        rv_gui_text(x + 24, y + 152,
                    "The key is not written to disk yet.", C_HINT);
    }
}

static void draw(void)
{
    draw_main();
    if (dialog_open)
        draw_dialog();
}

/* ---------------------------------------------------------------- events --- */
static void on_click(int px, int py)
{
    if (dialog_open) {
        int x, y, w, h;
        dialog_rect(&x, &y, &w, &h);
        if (in_rect(x, y, w, h, px, py))
            dialog_click(px, py);
        return;                     /* the dialog is modal */
    }

    int kx, ky, kw, kh;
    key_pill_rect(&kx, &ky, &kw, &kh);
    if (in_rect(kx, ky, kw, kh, px, py))
        open_dialog();
}

int _start(void)
{
    rv_print("ai: window opening\n");
    if (!rv_gui_open("Revertical AI", WIN_W, WIN_H))
        return 1;

    open_dialog();

    int running = 1;
    while (running) {
        RvGuiEvent ev;
        while (rv_gui_event(&ev)) {
            if (ev.type == RV_EV_CLOSE) {
                running = 0;
                break;
            }
            if (ev.type == RV_EV_CLICK) {
                int x, y;
                rv_gui_client(ev.x, ev.y, &x, &y);
                on_click(x, y);
            } else if (ev.type == RV_EV_KEY && dialog_open) {
                dialog_key(ev.key);
            }
        }
        if (!running)
            break;

        draw();
        rv_gui_present();
        rv_wait_ms(250);
        if (rv_gui_closed())
            break;
    }

    rv_gui_close();
    rv_print("ai: closed\n");
    return 0;
}
