#ifndef RVOS_GFX_TYPES_H
#define RVOS_GFX_TYPES_H

#include "types.h"

/* Screen state shared by the kernel and gfx.lib: the kernel owns the struct
   and the pixel buffers, the library is handed both at boot (gfx_bind). */
typedef struct {
    u32 width;
    u32 height;
    u32 stride;      /* pixels per scanline */
    u32 *fb;         /* hardware framebuffer */
    u32 *back;       /* composition buffer */
    u32 *wallpaper;  /* desktop wallpaper, scaled to the screen; holds the
                        boot background until the desktop starts */
} Gfx;

/* Start-up cross-fade snapshots the last boot frame at half scale, so its
   buffer is a quarter of a screen. */
#define GFX_FADE_DIV 2

#endif
