#ifndef RVOS_GUI_TYPES_H
#define RVOS_GUI_TYPES_H

#include "types.h"

/* Types shared by the kernel and gui.lib: the toolkit draws, the shell keeps
   the state.  Every widget takes a rectangle and, when it is interactive, a
   GuiState the caller fills in from the pointer and the focus. */

typedef struct {
    int x, y, w, h;
} GuiRect;

typedef struct {
    int hot;        /* the pointer is over the control */
    int pressed;    /* button 1 went down on it and is still held */
    int focused;    /* it owns the keyboard focus */
    int enabled;    /* 0 draws the disabled look */
    int caret;      /* the text caret is lit this frame (text fields) */
} GuiState;

enum {
    GUI_FONT_UI13 = 0,
    GUI_FONT_UI15,
    GUI_FONT_UI15SB,
    GUI_FONT_TITLE19,
    GUI_FONT_COUNT
};

/* Per-widget colours.  A NULL style means "take everything from the theme". */
typedef struct {
    int radius;
    int face;       /* GUI_FONT_* */
    u32 fill;
    u32 fill_hot;
    u32 ink;
    int shadow;
} GuiStyle;

/* The desktop palette.  The shell owns it, so a colour picked at runtime
   reaches every control drawn through the toolkit at once. */
typedef struct {
    u32 panel;          /* window and panel fill */
    u32 panel_line;     /* hairline and control border */
    u32 surface;        /* unfocused input fill */
    u32 ink;            /* primary text */
    u32 ink_soft;
    u32 muted;
    u32 accent;
    u32 on_accent;      /* text on an accent fill */
    u32 ok;
    u32 warn;
    u32 error;
    u8  panel_alpha;    /* 255 makes the glass panels opaque */
} GuiTheme;

/* Progress states.  A running bar with negative progress is indeterminate
   and animates from the phase the caller advances every frame. */
enum {
    GUI_PROGRESS_IDLE = 0,
    GUI_PROGRESS_RUNNING,
    GUI_PROGRESS_DONE,
    GUI_PROGRESS_FAILED
};

#endif
