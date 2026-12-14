#ifndef RVOS_RVGUI_H
#define RVOS_RVGUI_H

#include "types.h"

/* Window API for RVEX modules.
 *
 * A module that wants a live window instead of the text output window calls
 * rv_gui_open(), draws a frame with the calls below and then rv_gui_present().
 * The frame is kept as a small display list, so the desktop can repaint the
 * window at any time (after a drag, another window opening, a display mode
 * change) without the module being involved.  A module that wants a timer
 * loop calls rv_proc_sleep() between frames; the process scheduler keeps the
 * rest of the desktop alive.
 *
 * Only one module window exists at a time, which matches the single module
 * arena and keeps the frame list in static storage.
 */

#define RV_GUI_CMD_MAX   384
#define RV_GUI_TEXT_MAX   96
#define RV_GUI_EVENT_MAX  24

enum {
    RV_GUI_CLEAR = 1,
    RV_GUI_RECT,
    RV_GUI_FRAME,
    RV_GUI_ROUND,
    RV_GUI_LINE,
    RV_GUI_TEXT,
    RV_GUI_TEXT_BIG
};

enum {
    RV_EV_NONE = 0,
    RV_EV_CLICK,          /* button 1 pressed: x, y relative to the window */
    RV_EV_KEY,            /* key: ASCII or a KEY_* code */
    RV_EV_CLOSE,          /* the window's close box was clicked */
    RV_EV_TICK            /* reserved: a repaint is due */
};

typedef struct {
    int type;
    int x, y;
    int key;
} RvGuiEvent;

typedef struct {
    u16 type;
    i16 x, y;
    i16 w, h;
    u32 color;
    u16 len;
    char text[RV_GUI_TEXT_MAX];
} RvGuiCmd;

/* Open (or reuse) the module window.  Returns 1 on success. */
int  rv_gui_open(const char *title, int w, int h);
void rv_gui_close(void);
/* The process that opened the module window, or 0. */
int  rv_gui_owner(void);
int  rv_gui_active(void);
int  rv_gui_closed(void);          /* the user clicked the close box */

const char *rv_gui_title(void);
int  rv_gui_width(void);
int  rv_gui_height(void);
/* Translate a desktop pixel from a click event into window coordinates. */
void rv_gui_client(int px, int py, int *x, int *y);

void rv_gui_clear(u32 color);
void rv_gui_rect(int x, int y, int w, int h, u32 color);
void rv_gui_frame(int x, int y, int w, int h, u32 color);
void rv_gui_round(int x, int y, int w, int h, int radius, u32 color);
void rv_gui_line(int x0, int y0, int x1, int y1, u32 color);
void rv_gui_text(int x, int y, const char *text, u32 color);
void rv_gui_text_big(int x, int y, const char *text, u32 color);

void rv_gui_present(void);

/* Event queue: filled by the desktop, drained by the module. */
int  rv_gui_event(RvGuiEvent *out);
void rv_gui_push_event(int type, int x, int y, int key);

/* Desktop side. */
void rv_gui_paint(int x, int y, int w, int h);   /* replay the frame list */
void rv_gui_notify_close(void);
int  rv_gui_cmd_count(void);
const RvGuiCmd *rv_gui_cmd(int index);

#endif
