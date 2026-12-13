#ifndef RVOS_GUI_H
#define RVOS_GUI_H

/* The kernel's view of the widget toolkit.
 *
 * The window frames and the widgets live in gui.lib (libs/gui), loaded at
 * boot from /System/Libs.  This header declares them as function pointers,
 * so the desktop shell keeps calling gui_button(...) and friends while the
 * code behind them is in the module.  kmain loads the library before the
 * desktop starts; without it there are no windows and no controls, and the
 * kernel panics.
 */

#include "types.h"
#include "assets.h"
#include "gui_types.h"

int gui_lib_load(void);

extern void (*gui_set_scale)(int percent);
extern int  (*gui_scale)(void);
extern int  (*gui_px)(int v);
extern void (*gui_fonts)(const FontDef *ui13, const FontDef *ui15,
                         const FontDef *ui15sb, const FontDef *title19);

extern const GuiTheme *(*gui_theme)(void);
extern void (*gui_theme_set)(const GuiTheme *theme);

/* Text and lines */
extern int  (*gui_text_width)(int face, const char *s);
extern void (*gui_text)(int face, int x, int baseline, const char *s,
                        u32 color, u8 alpha);
extern void (*gui_text_tracked)(int face, int x, int baseline, const char *s,
                                u32 color, u8 alpha, int tracking);
extern void (*gui_text_center)(int face, int cx, int baseline, const char *s,
                               u32 color, u8 alpha);
extern void (*gui_text_fit)(int face, int x, int baseline, const char *s,
                            int max_w, u32 color, u8 alpha);
extern void (*gui_rule)(int x0, int y0, int x1, int y1, u32 color, u8 alpha);

/* Surfaces */
extern void (*gui_panel)(GuiRect r, int radius, u32 fill, u8 fill_alpha,
                         u32 border, u8 border_alpha);
extern void (*gui_glass)(GuiRect r, int radius, int shadow);
extern void (*gui_shadow)(GuiRect r, int radius, int dy, int spread,
                          u8 alpha);
extern void (*gui_badge)(int cx, int cy, u32 color, int radius);
extern void (*gui_rainbow_border)(GuiRect r, int radius);

/* Window chrome */
extern void (*gui_window_frame)(GuiRect r, const char *title, u32 tint,
                                int min_hot, int close_hot);
extern void (*gui_window_button_rects)(GuiRect r, GuiRect *min,
                                       GuiRect *close);
extern void (*gui_min_button)(int cx, int cy, int hot);
extern void (*gui_close_button)(int cx, int cy, int hot);

/* Widgets */
extern void (*gui_button)(GuiRect r, const char *label, const GuiState *st,
                          const GuiStyle *style);
extern void (*gui_field)(GuiRect r, const char *text, const char *placeholder,
                         int password, const GuiState *st,
                         const GuiStyle *style);
extern void (*gui_switch)(GuiRect r, int on, int hot);
extern void (*gui_checkbox)(GuiRect r, const char *label, int checked,
                            int hot, const GuiState *st);
extern int  (*gui_checkbox_hit)(GuiRect r, const char *label, int mx,
                                int my);
extern void (*gui_progress)(GuiRect r, int permille, int state, int phase);

/* Colour picker */
extern void (*gui_hue_bar)(GuiRect r, int hue);
extern int  (*gui_hue_at)(GuiRect r, int mx, int my);
extern u32  (*gui_hue_rgb)(int hue);
extern void (*gui_swatch)(GuiRect r, u32 color, int selected);

/* Style presets */
extern void (*gui_style_primary)(GuiStyle *s);
extern void (*gui_style_secondary)(GuiStyle *s);
extern void (*gui_style_field)(GuiStyle *s);

#endif
