#ifndef RVOS_GUI_LIB_H
#define RVOS_GUI_LIB_H

/* gui.lib - the ReverticalOS window and widget toolkit.
 *
 * The compositor (gfx.lib) knows how to put pixels down; this library knows
 * what a desktop is made of: window frames with close and minimise buttons,
 * buttons, text fields, switches, checkboxes, progress bars and a colour
 * picker.  It keeps no widget state: the shell passes a GuiState in and the
 * toolkit paints the right frame.
 *
 * kmain loads /System/Libs/gui.lib before the desktop starts.  A kernel
 * without it has no windows and no controls, so it stops with a panic.
 */

#include "types.h"
#include "assets.h"
#include "gui_types.h"

/* Scale factor for internal padding, radii and control sizes.  The shell
   sets it once from the screen height. */
void gui_set_scale(int percent);
int  gui_scale(void);
int  gui_px(int v);
/* Hand over the four built-in faces once the asset arena is ready. */
void gui_fonts(const FontDef *ui13, const FontDef *ui15,
               const FontDef *ui15sb, const FontDef *title19);

const GuiTheme *gui_theme(void);
void gui_theme_set(const GuiTheme *theme);

/* ------------------------------------------------------------------------- */
/*  Text and lines                                                           */
/* ------------------------------------------------------------------------- */
int  gui_text_width(int face, const char *s);
void gui_text(int face, int x, int baseline, const char *s, u32 color,
              u8 alpha);
void gui_text_tracked(int face, int x, int baseline, const char *s,
                      u32 color, u8 alpha, int tracking);
void gui_text_center(int face, int cx, int baseline, const char *s,
                     u32 color, u8 alpha);
/* Draw at the baseline, cut to max_w pixels with a trailing ellipsis. */
void gui_text_fit(int face, int x, int baseline, const char *s, int max_w,
                  u32 color, u8 alpha);
void gui_rule(int x0, int y0, int x1, int y1, u32 color, u8 alpha);

/* ------------------------------------------------------------------------- */
/*  Surfaces                                                                 */
/* ------------------------------------------------------------------------- */
void gui_panel(GuiRect r, int radius, u32 fill, u8 fill_alpha, u32 border,
               u8 border_alpha);
/* Frosted panel with the theme colours; dy pushes the drop shadow down. */
void gui_glass(GuiRect r, int radius, int shadow);
void gui_shadow(GuiRect r, int radius, int dy, int spread, u8 alpha);
void gui_badge(int cx, int cy, u32 color, int radius);
/* Iridescent hairline, used around the desktop's bottom card. */
void gui_rainbow_border(GuiRect r, int radius);

/* ------------------------------------------------------------------------- */
/*  Window chrome                                                            */
/* ------------------------------------------------------------------------- */
/* Frame, tinted app dot, title, the two window buttons and the rule under
   the title bar.  The body is the caller's: it starts at r.y + gui_px(58). */
void gui_window_frame(GuiRect r, const char *title, u32 tint,
                      int min_hot, int close_hot);
/* Hit boxes for the minimise and close buttons, in desktop pixels. */
void gui_window_button_rects(GuiRect r, GuiRect *min, GuiRect *close);
void gui_min_button(int cx, int cy, int hot);
void gui_close_button(int cx, int cy, int hot);

/* ------------------------------------------------------------------------- */
/*  Widgets                                                                  */
/* ------------------------------------------------------------------------- */
void gui_button(GuiRect r, const char *label, const GuiState *st,
                const GuiStyle *style);
void gui_field(GuiRect r, const char *text, const char *placeholder,
               int password, const GuiState *st, const GuiStyle *style);
/* A switch is its two-state box; draw_switch callers pass x, y, on. */
void gui_switch(GuiRect r, int on, int hot);
/* Box plus a label to its right.  The caller hit-tests with _hit. */
void gui_checkbox(GuiRect r, const char *label, int checked, int hot,
                  const GuiState *st);
int  gui_checkbox_hit(GuiRect r, const char *label, int mx, int my);
void gui_progress(GuiRect r, int permille, int state, int phase);

/* Colour picker: a hue strip plus a swatch preview.  gui_hue_bar paints the
   strip with the handle on hue; gui_hue_at maps a pointer to a hue (0..359)
   or -1 when the pointer is off the strip. */
void gui_hue_bar(GuiRect r, int hue);
int  gui_hue_at(GuiRect r, int mx, int my);
u32  gui_hue_rgb(int hue);
void gui_swatch(GuiRect r, u32 color, int selected);

/* Style presets, so call sites only name intent. */
void gui_style_primary(GuiStyle *s);
void gui_style_secondary(GuiStyle *s);
void gui_style_field(GuiStyle *s);

#endif
