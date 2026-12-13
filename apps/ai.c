/* ai.rvx - the Revertical AI window.
 *
 * The assistant is still a designed shell: welcome state, suggestion chips
 * and a composer.  It lives out here in a module so the desktop kernel only
 * keeps the dock icon and the launcher, not the window contents.  The module
 * builds a frame through the retained display list and sleeps between
 * repaints, so the rest of the desktop keeps running.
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
extern void rv_gui_clear(u32 color);
extern void rv_gui_round(int x, int y, int w, int h, int r, u32 color);
extern void rv_gui_line(int x0, int y0, int x1, int y1, u32 color);
extern void rv_gui_text(int x, int y, const char *s, u32 color);
extern void rv_gui_text_big(int x, int y, const char *s, u32 color);
extern void rv_gui_present(void);
extern int  rv_gui_event(RvGuiEvent *ev);
extern void rv_wait_ms(u32 ms);

#define C_PANEL  0xFFFFFFu
#define C_INK    0x16213Bu
#define C_SOFT   0x68748Fu
#define C_HINT   0x98A3BAu
#define C_LINE   0xCFDCFAu
#define C_ACCENT 0x3C74FFu
#define C_TEAL   0x16C6C8u
#define C_PURPLE 0x8A5CFFu

#define WIN_W 560
#define WIN_H 360

typedef struct {
    const char *label;
    u32 tint;
} Chip;

static const Chip chips[3] = {
    { "Summarise my day", C_TEAL },
    { "Write some code", C_ACCENT },
    { "Explain orbital mechanics", C_PURPLE },
};

static int text_len(const char *s)
{
    int n = 0;
    while (s && s[n])
        n++;
    return n;
}

static void draw(void)
{
    rv_gui_clear(C_PANEL);

    /* Assistant badge. */
    rv_gui_round(20, 20, 46, 46, 23, C_PURPLE);
    rv_gui_text(34, 32, "AI", C_PANEL);

    rv_gui_text_big(82, 20, "Hello, Revertical.", C_INK);
    rv_gui_text(82, 48, "Your assistant is almost online. The model",
                C_SOFT);
    rv_gui_text(82, 62, "link arrives with the next build.", C_SOFT);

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

    /* Composer. */
    int iy = WIN_H - 58;
    rv_gui_round(20, iy, WIN_W - 40, 40, 20, C_LINE);
    rv_gui_round(21, iy + 1, WIN_W - 42, 38, 19, C_PANEL);
    rv_gui_text(38, iy + 13, "Ask anything...", C_HINT);

    int sx = WIN_W - 40;
    rv_gui_round(sx, iy + 6, 28, 28, 14, C_ACCENT);
    rv_gui_line(sx + 9, iy + 20, sx + 18, iy + 14, C_PANEL);
    rv_gui_line(sx + 18, iy + 14, sx + 16, iy + 23, C_PANEL);
    rv_gui_line(sx + 16, iy + 23, sx + 12, iy + 21, C_PANEL);
}

int _start(void)
{
    rv_print("ai: window opening\n");
    if (!rv_gui_open("Revertical AI", WIN_W, WIN_H))
        return 1;

    int running = 1;
    while (running) {
        RvGuiEvent ev;
        while (rv_gui_event(&ev)) {
            if (ev.type == RV_EV_CLOSE) {
                running = 0;
                break;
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
