/* Compositor bootstrap.
 *
 * The drawing code is gfx.lib, loaded at boot from /System/Libs.  This file
 * keeps what cannot live in a module: the screen-sized buffers and the Gfx
 * state they are bound to, plus the function pointers every other kernel
 * file calls through.  kmain calls gfx_lib_load() once the RVFS volume is
 * mounted; a missing library is fatal, because nothing can be drawn after
 * that and the boot has nowhere to go.
 */

#include "gfx.h"
#include "rvmod.h"
#include "serial.h"

#define MAX_W BOOT_MAX_W
#define MAX_H BOOT_MAX_H

Gfx gfx;

/* Two full-screen buffers: the composition target and the wallpaper.  The
   boot animation draws into the composition buffer and uses the wallpaper
   buffer for its background image, so a third buffer is not needed; the
   cross-fade to the desktop keeps a half-scale snapshot instead (see
   gfx_fade_capture).  At 1920x1200 that is 20.7 MB instead of 27.6 MB. */
static u32 buffer_back[MAX_W * MAX_H];
static u32 buffer_wall[MAX_W * MAX_H];
static u32 buffer_fade[(MAX_W / GFX_FADE_DIV) * (MAX_H / GFX_FADE_DIV)];

void (*gfx_bind)(Gfx *state, u32 *back, u32 *wallpaper, u32 *fade);
void (*gfx_init)(const BootInfo *bi);
const char *(*gfx_mode_text)(void);
u32 (*gfx_framebuffer_mb)(void);
int  (*gfx_mode_count)(void);
int  (*gfx_mode_get)(int index, u32 *w, u32 *h);
int  (*gfx_mode_current)(void);
int  (*gfx_can_switch)(void);
int  (*gfx_set_mode)(int index);
void (*gfx_load_backgrounds)(void);
void (*gfx_fonts_init)(const FontDef *ui13, const FontDef *ui15,
                       const FontDef *ui15sb, const FontDef *title19);
void (*gfx_set_clip)(int x, int y, int w, int h);
void (*gfx_reset_clip)(void);
void (*gfx_set_root_clip)(int x, int y, int w, int h);
void (*gfx_clear_root_clip)(void);
void (*gfx_present)(void);
void (*gfx_present_rect)(int x, int y, int w, int h);
void (*gfx_fade_capture)(void);
void (*gfx_present_fade)(u8 t);
void (*gfx_reload_wallpaper)(void);
void (*gfx_copy_wallpaper)(void);
void (*gfx_copy_wallpaper_rect)(int x, int y, int w, int h);
void (*gfx_clear)(u32 color);
void (*gfx_pixel)(int x, int y, u32 color, u8 alpha);
void (*gfx_fill_rect)(int x, int y, int w, int h, u32 color);
void (*gfx_fill_rect_a)(int x, int y, int w, int h, u32 color, u8 alpha);
void (*gfx_fill_round)(int x, int y, int w, int h, int radius, u32 color,
                       u8 alpha);
void (*gfx_panel)(int x, int y, int w, int h, int radius, u32 fill,
                  u8 fill_alpha, u32 border, u8 border_alpha);
void (*gfx_shadow_round)(int x, int y, int w, int h, int radius, int spread,
                         u32 color, u8 max_alpha);
void (*gfx_fill_circle)(int cx, int cy, int radius, u32 color, u8 alpha);
void (*gfx_stamp_disc)(int cx, int cy, int radius, u32 color, u8 alpha);
void (*gfx_arc)(int cx, int cy, int radius, int thickness, int start_deg,
                int end_deg, u32 color, u8 start_alpha, u8 end_alpha);
void (*gfx_ellipse_dots)(int cx, int cy, int rx, int ry, u32 color, u8 alpha,
                         int phase);
void (*gfx_blit)(const RvImage *img, int x, int y);
void (*gfx_blit_alpha)(const RvImage *img, int x, int y, u8 alpha);
void (*gfx_blit_scaled)(const RvImage *img, int x, int y, int w, int h);
int  (*gfx_font_register)(const FontDef *def, u32 *pixels, u32 w, u32 h);
int  (*gfx_text)(const FontDef *font, int x, int baseline, const char *text,
                 u32 color, u8 alpha, int tracking);
int  (*gfx_text_width)(const FontDef *font, const char *text, int tracking);
void (*gfx_fade_buffers)(const u32 *a, const u32 *b, u32 *dst, u32 count,
                         u8 t);

#define BIND(name)                                                       \
    do {                                                                 \
        name = (__typeof__(name))rvmod_lookup(#name);                    \
        if (!(name))                                                     \
            return -1;                                                   \
    } while (0)

int gfx_lib_load(void)
{
    if (rvmod_load_lib("/System/Libs/gfx.lib") != 0)
        return -1;

    BIND(gfx_bind);
    BIND(gfx_init);
    BIND(gfx_mode_text);
    BIND(gfx_framebuffer_mb);
    BIND(gfx_mode_count);
    BIND(gfx_mode_get);
    BIND(gfx_mode_current);
    BIND(gfx_can_switch);
    BIND(gfx_set_mode);
    BIND(gfx_load_backgrounds);
    BIND(gfx_fonts_init);
    BIND(gfx_set_clip);
    BIND(gfx_reset_clip);
    BIND(gfx_set_root_clip);
    BIND(gfx_clear_root_clip);
    BIND(gfx_present);
    BIND(gfx_present_rect);
    BIND(gfx_fade_capture);
    BIND(gfx_present_fade);
    BIND(gfx_reload_wallpaper);
    BIND(gfx_copy_wallpaper);
    BIND(gfx_copy_wallpaper_rect);
    BIND(gfx_clear);
    BIND(gfx_pixel);
    BIND(gfx_fill_rect);
    BIND(gfx_fill_rect_a);
    BIND(gfx_fill_round);
    BIND(gfx_panel);
    BIND(gfx_shadow_round);
    BIND(gfx_fill_circle);
    BIND(gfx_stamp_disc);
    BIND(gfx_arc);
    BIND(gfx_ellipse_dots);
    BIND(gfx_blit);
    BIND(gfx_blit_alpha);
    BIND(gfx_blit_scaled);
    BIND(gfx_font_register);
    BIND(gfx_text);
    BIND(gfx_text_width);
    BIND(gfx_fade_buffers);

    gfx_bind(&gfx, buffer_back, buffer_wall, buffer_fade);
    serial_write("gfx: gfx.lib loaded\r\n");
    return 0;
}
