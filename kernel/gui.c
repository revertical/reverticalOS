/* Widget toolkit bootstrap.
 *
 * The window frames and the widgets are gui.lib, loaded at boot from
 * /System/Libs.  This file only holds the call table: the desktop shell keeps
 * writing gui_button(...) and gui_progress(...) as before, while the drawing
 * happens in the module (which draws through gfx.lib, loaded just before it).
 * kmain calls gui_lib_load() once the volume is mounted; a missing library is
 * fatal, because a desktop without windows cannot be started.
 */

#include "gui.h"
#include "rvmod.h"
#include "serial.h"

void (*gui_set_scale)(int percent);
int  (*gui_scale)(void);
int  (*gui_px)(int v);
void (*gui_fonts)(const FontDef *ui13, const FontDef *ui15,
                  const FontDef *ui15sb, const FontDef *title19);

const GuiTheme *(*gui_theme)(void);
void (*gui_theme_set)(const GuiTheme *theme);

int  (*gui_text_width)(int face, const char *s);
void (*gui_text)(int face, int x, int baseline, const char *s, u32 color,
                 u8 alpha);
void (*gui_text_tracked)(int face, int x, int baseline, const char *s,
                         u32 color, u8 alpha, int tracking);
void (*gui_text_center)(int face, int cx, int baseline, const char *s,
                        u32 color, u8 alpha);
void (*gui_text_fit)(int face, int x, int baseline, const char *s, int max_w,
                     u32 color, u8 alpha);
void (*gui_rule)(int x0, int y0, int x1, int y1, u32 color, u8 alpha);

void (*gui_panel)(GuiRect r, int radius, u32 fill, u8 fill_alpha, u32 border,
                  u8 border_alpha);
void (*gui_glass)(GuiRect r, int radius, int shadow);
void (*gui_shadow)(GuiRect r, int radius, int dy, int spread, u8 alpha);
void (*gui_badge)(int cx, int cy, u32 color, int radius);
void (*gui_rainbow_border)(GuiRect r, int radius);

void (*gui_window_frame)(GuiRect r, const char *title, u32 tint, int min_hot,
                         int close_hot);
void (*gui_window_button_rects)(GuiRect r, GuiRect *min, GuiRect *close);
void (*gui_min_button)(int cx, int cy, int hot);
void (*gui_close_button)(int cx, int cy, int hot);

void (*gui_button)(GuiRect r, const char *label, const GuiState *st,
                   const GuiStyle *style);
void (*gui_field)(GuiRect r, const char *text, const char *placeholder,
                  int password, const GuiState *st, const GuiStyle *style);
void (*gui_switch)(GuiRect r, int on, int hot);
void (*gui_checkbox)(GuiRect r, const char *label, int checked, int hot,
                     const GuiState *st);
int  (*gui_checkbox_hit)(GuiRect r, const char *label, int mx, int my);
void (*gui_progress)(GuiRect r, int permille, int state, int phase);

void (*gui_hue_bar)(GuiRect r, int hue);
int  (*gui_hue_at)(GuiRect r, int mx, int my);
u32  (*gui_hue_rgb)(int hue);
void (*gui_swatch)(GuiRect r, u32 color, int selected);

void (*gui_style_primary)(GuiStyle *s);
void (*gui_style_secondary)(GuiStyle *s);
void (*gui_style_field)(GuiStyle *s);

#define BIND(name)                                                       \
    do {                                                                 \
        name = (__typeof__(name))rvmod_lookup(#name);                    \
        if (!(name))                                                     \
            return -1;                                                   \
    } while (0)

int gui_lib_load(void)
{
    if (rvmod_load_lib("/System/Libs/gui.lib") != 0)
        return -1;

    BIND(gui_set_scale);
    BIND(gui_scale);
    BIND(gui_px);
    BIND(gui_fonts);
    BIND(gui_theme);
    BIND(gui_theme_set);
    BIND(gui_text_width);
    BIND(gui_text);
    BIND(gui_text_tracked);
    BIND(gui_text_center);
    BIND(gui_text_fit);
    BIND(gui_rule);
    BIND(gui_panel);
    BIND(gui_glass);
    BIND(gui_shadow);
    BIND(gui_badge);
    BIND(gui_rainbow_border);
    BIND(gui_window_frame);
    BIND(gui_window_button_rects);
    BIND(gui_min_button);
    BIND(gui_close_button);
    BIND(gui_button);
    BIND(gui_field);
    BIND(gui_switch);
    BIND(gui_checkbox);
    BIND(gui_checkbox_hit);
    BIND(gui_progress);
    BIND(gui_hue_bar);
    BIND(gui_hue_at);
    BIND(gui_hue_rgb);
    BIND(gui_swatch);
    BIND(gui_style_primary);
    BIND(gui_style_secondary);
    BIND(gui_style_field);

    serial_write("gui: gui.lib loaded\r\n");
    return 0;
}
