#ifndef RVOS_GFX_H
#define RVOS_GFX_H

/* The kernel's view of the compositor.
 *
 * The drawing code lives in gfx.lib (libs/gfx), loaded at boot from
 * /System/Libs.  This header declares the calls as function pointers: the
 * rest of the kernel keeps writing gfx_fill_rect(...) and friends exactly as
 * before, but the code behind them is in the module.  kmain calls
 * gfx_lib_load() before gfx_init(); if the library is absent the kernel has
 * no way to draw and panics.
 */

#include "types.h"
#include "bootinfo.h"
#include "assets.h"
#include "gfx_types.h"

extern Gfx gfx;

int  gfx_lib_load(void);

extern void (*gfx_bind)(Gfx *state, u32 *back, u32 *wallpaper, u32 *fade);
extern void (*gfx_init)(const BootInfo *bi);
/* Active framebuffer mode as text, e.g. "1920x1080 32bpp". */
extern const char *(*gfx_mode_text)(void);
extern u32 (*gfx_framebuffer_mb)(void);

/* Display modes reported by the firmware.  Only the UEFI path can switch
   them: the BIOS VBE path writes a mode once at boot and has no runtime
   entry back into the firmware video BIOS. */
extern int  (*gfx_mode_count)(void);
extern int  (*gfx_mode_get)(int index, u32 *w, u32 *h);
extern int  (*gfx_mode_current)(void);
extern int  (*gfx_can_switch)(void);
extern int  (*gfx_set_mode)(int index);
extern void (*gfx_load_backgrounds)(void);
extern void (*gfx_fonts_init)(const FontDef *ui13, const FontDef *ui15,
                              const FontDef *ui15sb, const FontDef *title19);

extern void (*gfx_set_clip)(int x, int y, int w, int h);
extern void (*gfx_reset_clip)(void);
extern void (*gfx_set_root_clip)(int x, int y, int w, int h);
extern void (*gfx_clear_root_clip)(void);
extern void (*gfx_present)(void);
extern void (*gfx_present_rect)(int x, int y, int w, int h);
/* Start-up cross-fade: snapshot the last boot frame, then blend it towards
   the composed desktop on each step (0 = boot frame, 255 = desktop). */
extern void (*gfx_fade_capture)(void);
extern void (*gfx_present_fade)(u8 t);
extern void (*gfx_reload_wallpaper)(void);
extern void (*gfx_copy_wallpaper)(void);
extern void (*gfx_copy_wallpaper_rect)(int x, int y, int w, int h);
extern void (*gfx_clear)(u32 color);

extern void (*gfx_pixel)(int x, int y, u32 color, u8 alpha);
extern void (*gfx_fill_rect)(int x, int y, int w, int h, u32 color);
extern void (*gfx_fill_rect_a)(int x, int y, int w, int h, u32 color,
                               u8 alpha);
extern void (*gfx_fill_round)(int x, int y, int w, int h, int radius,
                              u32 color, u8 alpha);
extern void (*gfx_panel)(int x, int y, int w, int h, int radius, u32 fill,
                         u8 fill_alpha, u32 border, u8 border_alpha);
extern void (*gfx_shadow_round)(int x, int y, int w, int h, int radius,
                                int spread, u32 color, u8 max_alpha);
extern void (*gfx_fill_circle)(int cx, int cy, int radius, u32 color,
                               u8 alpha);
extern void (*gfx_stamp_disc)(int cx, int cy, int radius, u32 color, u8 alpha);
extern void (*gfx_arc)(int cx, int cy, int radius, int thickness,
                       int start_deg, int end_deg, u32 color, u8 start_alpha,
                       u8 end_alpha);
extern void (*gfx_ellipse_dots)(int cx, int cy, int rx, int ry, u32 color,
                                u8 alpha, int phase);

extern void (*gfx_blit)(const RvImage *img, int x, int y);
extern void (*gfx_blit_alpha)(const RvImage *img, int x, int y, u8 alpha);
extern void (*gfx_blit_scaled)(const RvImage *img, int x, int y, int w, int h);

/* Register a font whose glyph atlas was produced at runtime (web fonts). */
extern int  (*gfx_font_register)(const FontDef *def, u32 *pixels, u32 w,
                                 u32 h);

extern int  (*gfx_text)(const FontDef *font, int x, int baseline,
                        const char *text, u32 color, u8 alpha, int tracking);
extern int  (*gfx_text_width)(const FontDef *font, const char *text,
                              int tracking);

extern void (*gfx_fade_buffers)(const u32 *a, const u32 *b, u32 *dst,
                                u32 count, u8 t);

#endif
