#include "gfx.h"
#include "serial.h"
#include "string.h"
#include "trig.h"

#define MAX_W BOOT_MAX_W
#define MAX_H BOOT_MAX_H

/* Two full-screen buffers: the composition target and the wallpaper.  The
   boot animation draws into the composition buffer and uses the wallpaper
   buffer for its background image, so a third buffer is not needed; the
   cross-fade to the desktop keeps a half-scale snapshot instead (see
   gfx_fade_capture).  At 1920x1200 that is 20.7 MB instead of 27.6 MB. */
static u32 buffer_back[MAX_W * MAX_H];
static u32 buffer_wall[MAX_W * MAX_H];
static u32 gfx_bpp = 32;

/* Firmware display table, captured by the UEFI loader. */
static u32 mode_w[64];
static u32 mode_h[64];
static int mode_count;
static int mode_order[64];   /* display order, largest first */
static u64 gop_proto;

/* Point the compositor at a firmware mode.  Buffers and backgrounds are the
   caller's business: gfx_init runs before the assets exist, gfx_set_mode
   after. */
static int gop_apply(int index);
static int display_switchable;
static int wallpaper_cached;
static RvImage wall_src;
static int bootbg_cached;
static RvImage boot_src;

/* Half-scale copy of the last boot frame, blended up into the desktop during
   the start-up fade.  Reading the boot frame back out of the framebuffer
   would be far too slow on write-combining memory, and a full copy would cost
   the third screen buffer this saves. */
#define FADE_DIV 2
static u32 fade_src[(MAX_W / FADE_DIV) * (MAX_H / FADE_DIV)];
static int fade_w, fade_h;

Gfx gfx;

static int clip_x0, clip_y0, clip_x1, clip_y1;
static int root_x0, root_y0, root_x1, root_y1;

/* ------------------------------------------------------------------------- */
/*  Low level colour helpers                                                  */
/* ------------------------------------------------------------------------- */
static inline u32 blend_rgb(u32 dst, u32 src, u32 a)
{
    if (a == 0) return dst;
    if (a >= 255) return src & 0xFFFFFFu;
    u32 inv = 255 - a;
    u32 rb = (((dst & 0xFF00FFu) * inv + (src & 0xFF00FFu) * a) >> 8) & 0xFF00FFu;
    u32 g  = ((((dst >> 8) & 0xFFu) * inv + ((src >> 8) & 0xFFu) * a) >> 8) & 0xFFu;
    return rb | (g << 8);
}

static inline void put_pixel(u32 *p, u32 color, u32 alpha)
{
    *p = blend_rgb(*p, color, alpha);
}

static inline int imin(int a, int b) { return a < b ? a : b; }
static inline int imax(int a, int b) { return a > b ? a : b; }
static inline u32 clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : (u32)v); }

static inline void plot(int x, int y, u32 color, u32 alpha)
{
    if (x < clip_x0 || y < clip_y0 || x >= clip_x1 || y >= clip_y1) return;
    if (!alpha) return;
    put_pixel(&gfx.back[(u32)y * gfx.width + (u32)x], color, alpha);
}

void gfx_set_clip(int x, int y, int w, int h)
{
    clip_x0 = imax(root_x0, imax(0, x));
    clip_y0 = imax(root_y0, imax(0, y));
    clip_x1 = imin(root_x1, imin((int)gfx.width, x + w));
    clip_y1 = imin(root_y1, imin((int)gfx.height, y + h));
    if (clip_x1 < clip_x0) clip_x1 = clip_x0;
    if (clip_y1 < clip_y0) clip_y1 = clip_y0;
}

void gfx_reset_clip(void)
{
    clip_x0 = root_x0;
    clip_y0 = root_y0;
    clip_x1 = root_x1;
    clip_y1 = root_y1;
}

/* A root clip limits every drawing operation to a rectangle, including code
   that sets and resets its own (nested) clip.  Partial repaints use it so a
   small update never touches the rest of the screen. */
void gfx_set_root_clip(int x, int y, int w, int h)
{
    root_x0 = imax(0, x);
    root_y0 = imax(0, y);
    root_x1 = imin((int)gfx.width, x + w);
    root_y1 = imin((int)gfx.height, y + h);
    if (root_x1 < root_x0) root_x1 = root_x0;
    if (root_y1 < root_y0) root_y1 = root_y0;
    gfx_reset_clip();
}

void gfx_clear_root_clip(void)
{
    root_x0 = 0;
    root_y0 = 0;
    root_x1 = (int)gfx.width;
    root_y1 = (int)gfx.height;
    gfx_reset_clip();
}

/* ------------------------------------------------------------------------- */
/*  Init / buffers                                                            */
/* ------------------------------------------------------------------------- */
void gfx_init(const BootInfo *bi)
{
    gfx.width = bi->width;
    gfx.height = bi->height;
    gfx.stride = bi->pitch / 4;
    gfx_bpp = bi->bpp ? bi->bpp : 32u;
    gfx.fb = (u32 *)(uintptr_t)bi->fb_phys;

    mode_count = 0;
    gop_proto = 0;
    display_switchable = 0;
    if ((bi->flags & BOOT_FLAG_UEFI) && bi->display_modes) {
        u32 n = bi->display_modes;
        if (n > 64) n = 64;
        for (u32 i = 0; i < n; i++) {
            mode_w[i] = bi->mode_w[i];
            mode_h[i] = bi->mode_h[i];
        }
        mode_count = (int)n;
        /* The display page shows a fixed number of rows and the firmware
           lists its modes smallest first, so sort the useful ones to the
           top.  mode_order keeps the firmware index, which SetMode needs. */
        for (int i = 0; i < mode_count; i++)
            mode_order[i] = i;
        for (int i = 1; i < mode_count; i++) {
            int v = mode_order[i];
            u32 va = mode_w[v] * mode_h[v];
            int j = i - 1;
            while (j >= 0 &&
                   mode_w[mode_order[j]] * mode_h[mode_order[j]] < va) {
                mode_order[j + 1] = mode_order[j];
                j--;
            }
            mode_order[j + 1] = v;
        }
        gop_proto = bi->gop_ptr;
        display_switchable = (bi->display_flags & BOOT_DISPLAY_SWITCHABLE) != 0;
    }
    gfx.back = buffer_back;
    gfx.wallpaper = buffer_wall;

    /* The loaders cap their search at BOOT_MAX_W/H, but a firmware that
       boots us straight into a larger mode (or a loader built with a bigger
       cap) must not leave the machine with no screen at all.  Pick the
       largest mode the firmware offers that fits and switch to it. */
    if (gfx.width > MAX_W || gfx.height > MAX_H) {
        int best = -1;
        u32 best_px = 0;
        for (int i = 0; i < mode_count; i++) {
            int k = mode_order[i];
            if (mode_w[k] > MAX_W || mode_h[k] > MAX_H)
                continue;
            u32 px = mode_w[k] * mode_h[k];
            if (px > best_px) {
                best_px = px;
                best = k;
            }
        }
        if (best >= 0 && gop_apply(best) == 0) {
            serial_write("gfx: mode too large, switched to ");
            serial_write(gfx_mode_text());
            serial_write("\r\n");
        }
    }

    /* After the mode is final, so the root clip matches the buffers: a clip
       left at the old, larger size would let a draw run past the end of
       buffer_back. */
    gfx_clear_root_clip();

    serial_write("gfx: ");
    serial_dec(gfx.width);
    serial_write("x");
    serial_dec(gfx.height);
    serial_write(" stride ");
    serial_dec(gfx.stride);
    serial_write("\r\n");

    if (gfx.width > MAX_W || gfx.height > MAX_H) {
        serial_write("gfx: resolution too large\r\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
}

static void scale_cover(const RvImage *src, u32 *dst, int dw, int dh)
{
    int sw = (int)src->width;
    int sh = (int)src->height;
    int src_w, src_h, sx0, sy0;

    if (sw * dh > sh * dw) {
        src_h = sh;
        src_w = (sh * dw) / dh;
        sx0 = (sw - src_w) / 2;
        sy0 = 0;
    } else {
        src_w = sw;
        src_h = (sw * dh) / dw;
        sx0 = 0;
        sy0 = (sh - src_h) / 2;
    }
    if (src_w < 1) src_w = 1;
    if (src_h < 1) src_h = 1;

    int stepx = (src_w << 16) / dw;
    int stepy = (src_h << 16) / dh;
    int fx = sx0 << 16;
    int fy = sy0 << 16;

    for (int y = 0; y < dh; y++) {
        int sy = fy >> 16;
        int wy = (fy >> 8) & 0xFF;
        int sy1 = sy + 1;
        if (sy1 >= sh) sy1 = sh - 1;
        u32 *row0 = src->pixels + (u32)sy * sw;
        u32 *row1 = src->pixels + (u32)sy1 * sw;
        u32 *out = dst + (u32)y * gfx.width;
        int xf = fx;
        for (int x = 0; x < dw; x++) {
            int sx = xf >> 16;
            int wx = (xf >> 8) & 0xFF;
            int sx1 = sx + 1;
            if (sx1 >= sw) sx1 = sw - 1;
            u32 c00 = row0[sx], c10 = row0[sx1];
            u32 c01 = row1[sx], c11 = row1[sx1];
            u32 a = blend_rgb(c00, c10, (u32)wx);
            u32 b = blend_rgb(c01, c11, (u32)wx);
            out[x] = blend_rgb(a, b, (u32)wy) | 0xFF000000u;
            xf += stepx;
        }
        fy += stepy;
    }
}

static void put_u32(char *out, int *n, int cap, u32 v)
{
    char digits[12];
    int d = 0;
    do {
        digits[d++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v);
    while (d-- > 0 && *n < cap - 1)
        out[(*n)++] = digits[d];
}

static void put_str(char *out, int *n, int cap, const char *s)
{
    while (*s && *n < cap - 1)
        out[(*n)++] = *s++;
}

const char *gfx_mode_text(void)
{
    static char text[40];
    int n = 0;
    put_u32(text, &n, (int)sizeof(text), gfx.width);
    put_str(text, &n, (int)sizeof(text), "x");
    put_u32(text, &n, (int)sizeof(text), gfx.height);
    put_str(text, &n, (int)sizeof(text), " ");
    put_u32(text, &n, (int)sizeof(text), gfx_bpp);
    put_str(text, &n, (int)sizeof(text), "bpp");
    text[n] = 0;
    return text;
}

u32 gfx_framebuffer_mb(void)
{
    u32 bytes = gfx.stride * (gfx_bpp / 8u) * gfx.height;
    return (bytes + (1024u * 1024u) - 1u) / (1024u * 1024u);
}

/* ------------------------------------------------------------------------- */
/*  Display modes                                                            */
/* ------------------------------------------------------------------------- */
/* Firmware structures, EFIAPI (Microsoft x64) calling convention.  Only the
   fields the kernel needs are declared; the layout matches EDK2. */
typedef struct {
    u32 version;
    u32 hres;
    u32 vres;
    u32 pixfmt;
    u32 mask[4];
    u32 ppsl;
    u32 pad;
} GopInfo;

typedef struct {
    u32 max_mode;
    u32 mode;
    GopInfo *info;
    u64 size_of_info;
    u64 fb_base;
    u64 fb_size;
} GopMode;

typedef struct {
    u64 (__attribute__((ms_abi)) *query_mode)(void *self, u32 num,
                                              u64 *size, GopInfo **info);
    u64 (__attribute__((ms_abi)) *set_mode)(void *self, u32 num);
    void *blt;
    GopMode *mode;
} GopProto;

int gfx_mode_count(void) { return mode_count; }

int gfx_mode_get(int index, u32 *w, u32 *h)
{
    if (index < 0 || index >= mode_count)
        return -1;
    int k = mode_order[index];
    if (w) *w = mode_w[k];
    if (h) *h = mode_h[k];
    return 0;
}

int gfx_mode_current(void)
{
    for (int i = 0; i < mode_count; i++) {
        int k = mode_order[i];
        if (mode_w[k] == gfx.width && mode_h[k] == gfx.height)
            return i;
    }
    return -1;
}

int gfx_can_switch(void) { return display_switchable && gop_proto != 0; }

static int gop_apply(int index)
{
    GopProto *gop = (GopProto *)(uintptr_t)gop_proto;
    if (!gop || !gop->set_mode || !gop->mode)
        return -1;
    if (gop->set_mode(gop, (u32)index) != 0) {
        serial_write("gfx: SetMode refused\r\n");
        return -1;
    }

    GopMode *m = gop->mode;
    if (!m || !m->info || m->fb_base == 0)
        return -1;
    if (m->info->hres == 0 || m->info->vres == 0 ||
        m->info->hres > MAX_W || m->info->vres > MAX_H)
        return -1;

    gfx.width = m->info->hres;
    gfx.height = m->info->vres;
    gfx.stride = m->info->ppsl ? m->info->ppsl : m->info->hres;
    gfx.fb = (u32 *)(uintptr_t)m->fb_base;
    gfx_bpp = 32;
    return 0;
}

int gfx_set_mode(int index)
{
    if (!gfx_can_switch() || index < 0 || index >= mode_count)
        return -1;
    int k = mode_order[index];
    if (mode_w[k] == gfx.width && mode_h[k] == gfx.height)
        return 0;
    if (gop_apply(k) != 0)
        return -1;

    gfx_clear_root_clip();
    gfx_reset_clip();
    gfx_reload_wallpaper();

    serial_write("gfx: mode -> ");
    serial_write(gfx_mode_text());
    serial_write("\r\n");
    return 0;
}

void gfx_load_backgrounds(void)
{
    /* The decoded images are kept from the first call.  Re-decoding on every
       mode change would leak the asset arena, and the source pixels do not
       change with the screen size. */
    if (!wallpaper_cached) {
        if (!asset_load(ASSET_WALLPAPER, &wall_src)) {
            serial_write("gfx: wallpaper missing\r\n");
            for (;;) __asm__ volatile ("cli; hlt");
        }
        wallpaper_cached = 1;
        if (asset_load(ASSET_BOOTBG, &boot_src))
            bootbg_cached = 1;
    }
    /* The single spare buffer carries the boot background while the splash
       runs; gfx_reload_wallpaper() replaces it with the desktop wallpaper
       before the UI starts, and on every later mode change. */
    if (bootbg_cached)
        scale_cover(&boot_src, gfx.wallpaper, (int)gfx.width, (int)gfx.height);
    else
        scale_cover(&wall_src, gfx.wallpaper, (int)gfx.width, (int)gfx.height);

    serial_write("gfx: backgrounds ready\r\n");
}

/* Copy one scanline of pixels to the framebuffer.  The store must be
   non-temporal for *every* size, not just large frames: the aperture is
   write-combining, and ordinary stores into a WC buffer can sit there until
   something else flushes them.  That is what made a cursor update visible
   only in bursts.  The caller issues one sfence after the whole rectangle. */
static void copy_row(u32 *dst, const u32 *src, int count)
{
    int i = 0;

    /* Align the destination to 8 bytes with ordinary stores. */
    while (i < count && (((uintptr_t)(dst + i)) & 7u)) {
        dst[i] = src[i];
        i++;
    }

    int remaining = count - i;
    if (remaining < 8) {
        for (; i < count; i++)
            dst[i] = src[i];
        return;
    }

    /* Pick up the source at the same offset so both sides stay 8-byte
       aligned; the framebuffer row and the back buffer row differ only by
       their strides. */
    const u64 *s = (const u64 *)(const void *)(src + i);
    u64 *d = (u64 *)(void *)(dst + i);
    int words = remaining / 2;
    int w = 0;
    for (; w + 4 <= words; w += 4) {
        u64 v0 = s[w], v1 = s[w + 1], v2 = s[w + 2], v3 = s[w + 3];
        __asm__ volatile (
            "movnti %0, 0(%4)\n\t"
            "movnti %1, 8(%4)\n\t"
            "movnti %2, 16(%4)\n\t"
            "movnti %3, 24(%4)"
            :
            : "r"(v0), "r"(v1), "r"(v2), "r"(v3), "r"(d + w)
            : "memory");
    }
    for (; w < words; w++) {
        u64 v = s[w];
        __asm__ volatile ("movnti %0, %1"
                          :
                          : "r"(v), "m"(d[w])
                          : "memory");
    }
    i += words * 2;
    for (; i < count; i++)
        dst[i] = src[i];
}

void gfx_present_rect(int x, int y, int w, int h)
{
    int x0 = imax(0, x);
    int y0 = imax(0, y);
    int x1 = imin((int)gfx.width, x + w);
    int y1 = imin((int)gfx.height, y + h);
    if (x0 >= x1 || y0 >= y1)
        return;

    for (int yy = y0; yy < y1; yy++)
        copy_row(gfx.fb + (u32)yy * gfx.stride + (u32)x0,
                 gfx.back + (u32)yy * gfx.width + (u32)x0,
                 x1 - x0);

    /* One fence after the update, including small cursor rectangles whose
       rows are too short to fill a write-combining buffer on their own. */
    __asm__ volatile ("sfence" ::: "memory");
}

void gfx_present(void)
{
    gfx_present_rect(0, 0, (int)gfx.width, (int)gfx.height);
}

void gfx_fade_capture(void)
{
    int sw = (int)gfx.width / FADE_DIV;
    int sh = (int)gfx.height / FADE_DIV;
    if (sw < 1) sw = 1;
    if (sh < 1) sh = 1;
    for (int y = 0; y < sh; y++) {
        const u32 *row = gfx.back + (u32)(y * FADE_DIV) * gfx.width;
        u32 *out = fade_src + (u32)y * sw;
        for (int x = 0; x < sw; x++)
            out[x] = row[x * FADE_DIV];
    }
    fade_w = sw;
    fade_h = sh;
}

/* Blend the captured boot frame towards the composition buffer and write the
   result straight to the screen.  Called once per fade step from kmain. */
void gfx_present_fade(u8 t)
{
    if (fade_w <= 0 || fade_h <= 0) {
        gfx_present();
        return;
    }
    u32 xstep = ((u32)fade_w << 16) / gfx.width;
    for (u32 y = 0; y < gfx.height; y++) {
        const u32 *src = fade_src +
                         (u32)((y * (u32)fade_h) / gfx.height) * (u32)fade_w;
        u32 *dst = gfx.fb + y * gfx.stride;
        const u32 *cur = gfx.back + y * gfx.width;
        u32 xf = 0;
        for (u32 x = 0; x < gfx.width; x++) {
            dst[x] = blend_rgb(src[xf >> 16], cur[x], t);
            xf += xstep;
        }
    }
}

void gfx_reload_wallpaper(void)
{
    /* Reuse the decoded source when there is one: asset_load() hands out
       fresh arena memory every call, and a mode switch would leak a copy of
       the wallpaper each time. */
    if (wallpaper_cached) {
        scale_cover(&wall_src, gfx.wallpaper, (int)gfx.width, (int)gfx.height);
        return;
    }
    RvImage img;
    if (asset_load(ASSET_WALLPAPER, &img)) {
        scale_cover(&img, gfx.wallpaper, (int)gfx.width, (int)gfx.height);
        wall_src = img;
        wallpaper_cached = 1;
    }
}

void gfx_copy_wallpaper(void)
{
    memcpy(gfx.back, gfx.wallpaper, gfx.width * gfx.height * 4);
}

void gfx_copy_wallpaper_rect(int x, int y, int w, int h)
{
    int x0 = imax(clip_x0, x);
    int y0 = imax(clip_y0, y);
    int x1 = imin(clip_x1, x + w);
    int y1 = imin(clip_y1, y + h);
    if (x0 >= x1 || y0 >= y1)
        return;
    for (int yy = y0; yy < y1; yy++) {
        memcpy(gfx.back + (u32)yy * gfx.width + (u32)x0,
               gfx.wallpaper + (u32)yy * gfx.width + (u32)x0,
               (size_t)(x1 - x0) * 4);
    }
}

void gfx_clear(u32 color)
{
    for (u32 i = 0; i < gfx.width * gfx.height; i++)
        gfx.back[i] = color;
}

/* ------------------------------------------------------------------------- */
/*  Rectangles                                                                */
/* ------------------------------------------------------------------------- */
void gfx_pixel(int x, int y, u32 color, u8 alpha)
{
    plot(x, y, color, alpha);
}

void gfx_fill_rect(int x, int y, int w, int h, u32 color)
{
    gfx_fill_rect_a(x, y, w, h, color, 255);
}

/* Opaque horizontal span.  Filling 8 bytes at a time roughly halves the
   store count for the large panels, which dominate a full repaint. */
static void fill_span(u32 *row, int x0, int x1, u32 color)
{
    int x = x0;
    while (x < x1 && (((uintptr_t)(row + x)) & 7u))
        row[x++] = color;

    u64 pair = ((u64)color << 32) | color;
    int words = (x1 - x) / 2;
    u64 *p = (u64 *)(void *)(row + x);
    for (int w = 0; w < words; w++)
        p[w] = pair;
    x += words * 2;
    while (x < x1)
        row[x++] = color;
}

void gfx_fill_rect_a(int x, int y, int w, int h, u32 color, u8 alpha)
{
    int x0 = imax(x, clip_x0);
    int y0 = imax(y, clip_y0);
    int x1 = imin(x + w, clip_x1);
    int y1 = imin(y + h, clip_y1);
    if (x0 >= x1 || y0 >= y1 || alpha == 0) return;
    u32 c = color & 0xFFFFFFu;
    if (alpha == 255) {
        for (int yy = y0; yy < y1; yy++)
            fill_span(gfx.back + (u32)yy * gfx.width, x0, x1, c);
    } else {
        for (int yy = y0; yy < y1; yy++) {
            u32 *row = gfx.back + (u32)yy * gfx.width;
            for (int xx = x0; xx < x1; xx++) put_pixel(&row[xx], c, alpha);
        }
    }
}

/* Anti-aliased corner coverage is expensive (16 subsamples with multiplies)
   and the same handful of radii is used by every panel, button and shadow, so
   the masks are computed once per radius and reused.  The cache is keyed by
   radius: a single shared mask would hand a panel the corners of whichever
   radius happened to be computed last. */
#define COV_MAX 64
#define COV_SLOTS 8
static u8 cov_cache[COV_SLOTS][COV_MAX * COV_MAX];
static u8 cov_radius[COV_SLOTS];
static u8 cov_used[COV_SLOTS];

static u8 corner_coverage_compute(int px, int py, int r)
{
    int inside = 0;
    int rr = r * 4;
    int limit = rr * rr;
    for (int sy = 0; sy < 4; sy++) {
        int dy = py * 4 + sy * 2 + 1 - rr;
        for (int sx = 0; sx < 4; sx++) {
            int dx = px * 4 + sx * 2 + 1 - rr;
            if (dx * dx + dy * dy <= limit)
                inside++;
        }
    }
    return (u8)(inside * 255 / 16);
}

static u8 corner_coverage(int px, int py, int r)
{
    if (r <= 0 || r >= COV_MAX)
        return corner_coverage_compute(px, py, r);

    int slot = r & (COV_SLOTS - 1);
    if (!cov_used[slot] || cov_radius[slot] != (u8)r) {
        for (int y = 0; y < r; y++)
            for (int x = 0; x < r; x++)
                cov_cache[slot][y * COV_MAX + x] =
                    corner_coverage_compute(x, y, r);
        cov_radius[slot] = (u8)r;
        cov_used[slot] = 1;
    }
    return cov_cache[slot][py * COV_MAX + px];
}

void gfx_fill_round(int x, int y, int w, int h, int radius, u32 color, u8 alpha)
{
    if (w <= 0 || h <= 0) return;
    int r = radius;
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    if (r <= 0) {
        gfx_fill_rect_a(x, y, w, h, color, alpha);
        return;
    }

    gfx_fill_rect_a(x + r, y, w - 2 * r, h, color, alpha);
    gfx_fill_rect_a(x, y + r, r, h - 2 * r, color, alpha);
    gfx_fill_rect_a(x + w - r, y + r, r, h - 2 * r, color, alpha);

    for (int py = 0; py < r; py++) {
        for (int px = 0; px < r; px++) {
            u8 cov = corner_coverage(px, py, r);
            if (!cov) continue;
            u32 a = (u32)alpha * cov / 255;
            if (!a) continue;
            plot(x + px, y + py, color, a);
            plot(x + w - 1 - px, y + py, color, a);
            plot(x + px, y + h - 1 - py, color, a);
            plot(x + w - 1 - px, y + h - 1 - py, color, a);
        }
    }
}

void gfx_panel(int x, int y, int w, int h, int radius, u32 fill, u8 fill_alpha,
               u32 border, u8 border_alpha)
{
    if (border_alpha) {
        gfx_fill_round(x, y, w, h, radius, border, border_alpha);
        gfx_fill_round(x + 1, y + 1, w - 2, h - 2, radius - 1, fill, fill_alpha);
    } else {
        gfx_fill_round(x, y, w, h, radius, fill, fill_alpha);
    }
}

/* A drop shadow is only visible outside the panel that covers its centre.
   Filling every layer as a full rectangle therefore blends hundreds of
   thousands of pixels per frame that are immediately overwritten.  For large
   elements the layers are clipped to the four bands around the panel and the
   centre tint is composited in one pass, which keeps the same look for a
   fraction of the work.  Small elements keep the simple path. */
void gfx_shadow_round(int x, int y, int w, int h, int radius, int spread,
                      u32 color, u8 max_alpha)
{
    int layers = 5;
    int bands = w * h > 4096;
    int sx0 = clip_x0, sy0 = clip_y0, sx1 = clip_x1, sy1 = clip_y1;
    u8 alphas[5];

    for (int i = layers; i >= 1; i--)
        alphas[i - 1] = (u8)((u32)max_alpha * (u32)(layers + 1 - i) /
                             ((u32)layers * 3));

    if (bands) {
        /* One flat pass reproduces the composited tint of all five layers
           under the (possibly translucent) panel. */
        u32 keep = 255;
        for (int i = 0; i < layers; i++)
            keep = keep * (u32)(255 - alphas[i]) / 255u;
        u8 centre = (u8)(255u - keep);
        if (centre)
            gfx_fill_round(x, y, w, h, radius, color, centre);
    }

    for (int i = layers; i >= 1; i--) {
        int e = spread * i / layers;
        int rx = x - e;
        int ry = y - e + 4;
        int rw = w + e * 2;
        int rh = h + e * 2;
        int rr = radius + e;
        u8 a = alphas[i - 1];

        if (!bands) {
            gfx_fill_round(rx, ry, rw, rh, rr, color, a);
            continue;
        }

        /* Above the panel, below it, then the two side bands. */
        gfx_set_clip(rx, ry, rw, y - ry);
        gfx_fill_round(rx, ry, rw, rh, rr, color, a);

        gfx_set_clip(rx, y + h, rw, ry + rh - (y + h));
        gfx_fill_round(rx, ry, rw, rh, rr, color, a);

        gfx_set_clip(rx, y, x - rx, h);
        gfx_fill_round(rx, ry, rw, rh, rr, color, a);

        gfx_set_clip(x + w, y, rx + rw - (x + w), h);
        gfx_fill_round(rx, ry, rw, rh, rr, color, a);

        clip_x0 = sx0; clip_y0 = sy0;
        clip_x1 = sx1; clip_y1 = sy1;
    }
}

/* ------------------------------------------------------------------------- */
/*  Circles and arcs                                                          */
/* ------------------------------------------------------------------------- */
static u32 isqrt32(u32 v)
{
    u32 r = 0;
    u32 bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) {
            v -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

void gfx_fill_circle(int cx, int cy, int radius, u32 color, u8 alpha)
{
    if (radius <= 0 || alpha == 0) return;
    int r = radius;
    u32 rr = (u32)(r * r);
    for (int dy = -r; dy <= r; dy++) {
        u32 rem = rr - (u32)(dy * dy);
        int wx = (int)isqrt32(rem);
        /* soft edge: the pixel just outside is given partial coverage */
        u32 edge = rem > (u32)(wx * wx + 2 * wx) ? alpha / 4 : 0;
        int x0 = cx - wx;
        int x1 = cx + wx;
        if (x0 < clip_x0) x0 = clip_x0;
        if (x1 >= clip_x1) x1 = clip_x1 - 1;
        int yy = cy + dy;
        if (yy < clip_y0 || yy >= clip_y1) continue;
        u32 *row = gfx.back + (u32)yy * gfx.width;
        for (int x = x0; x <= x1; x++) put_pixel(&row[x], color, alpha);
        if (edge) {
            int ex = cx + wx + 1;
            if (ex >= clip_x0 && ex < clip_x1) put_pixel(&row[ex], color, (u8)edge);
            ex = cx - wx - 1;
            if (ex >= clip_x0 && ex < clip_x1) put_pixel(&row[ex], color, (u8)edge);
        }
    }
}

void gfx_radial(int cx, int cy, int radius, u32 inner, u32 outer, u8 alpha)
{
    if (radius <= 0 || alpha == 0) return;
    int r = radius;
    int x0 = imax(clip_x0, cx - r), x1 = imin(clip_x1, cx + r + 1);
    int y0 = imax(clip_y0, cy - r), y1 = imin(clip_y1, cy + r + 1);
    u32 rr = (u32)(r * r);
    for (int y = y0; y < y1; y++) {
        int dy = y - cy;
        u32 *row = gfx.back + (u32)y * gfx.width;
        for (int x = x0; x < x1; x++) {
            int dx = x - cx;
            u32 d2 = (u32)(dx * dx + dy * dy);
            if (d2 > rr) continue;
            u32 d = isqrt32(d2);
            u32 t = d * 255u / (u32)r;
            u32 fall = 255u - t;
            u32 a = (u32)alpha * fall * fall / 255u / 255u;
            if (!a) continue;
            u32 c = blend_rgb(inner & 0xFFFFFF, outer & 0xFFFFFF, t);
            put_pixel(&row[x], c, a);
        }
    }
}

void gfx_stamp_disc(int cx, int cy, int radius, u32 color, u8 alpha)
{
    gfx_fill_circle(cx, cy, radius, color, alpha);
}

void gfx_arc(int cx, int cy, int radius, int thickness, int start_deg, int end_deg,
             u32 color, u8 start_alpha, u8 end_alpha)
{
    if (end_deg <= start_deg) return;
    int steps = (end_deg - start_deg) * 2;
    if (steps < 2) steps = 2;
    int rad = thickness / 2;
    if (rad < 1) rad = 1;
    for (int i = 0; i <= steps; i++) {
        int t = i * 255 / steps;
        int ang = (start_deg + (end_deg - start_deg) * i / steps) % 360;
        int idx = ang * 256 / 360;
        int x = cx + (radius * cos_i(idx)) / 65536;
        int y = cy + (radius * sin_i(idx)) / 65536;
        int a = (int)start_alpha + ((int)end_alpha - (int)start_alpha) * t / 255;
        gfx_stamp_disc(x, y, rad, color, (u8)(a < 0 ? 0 : (a > 255 ? 255 : a)));
    }
}

void gfx_ellipse_dots(int cx, int cy, int rx, int ry, u32 color, u8 alpha, int phase)
{
    for (int d = 0; d < 360; d += 7) {
        int idx = ((d + phase) % 360) * 256 / 360;
        int x = cx + rx * cos_i(idx) / 65536;
        int y = cy + ry * sin_i(idx) / 65536;
        gfx_fill_rect(x, y, 2, 2, color);
    }
}

/* ------------------------------------------------------------------------- */
/*  Sprites                                                                   */
/* ------------------------------------------------------------------------- */
void gfx_blit(const RvImage *img, int x, int y)
{
    gfx_blit_alpha(img, x, y, 255);
}

void gfx_blit_alpha(const RvImage *img, int x, int y, u8 alpha)
{
    if (!img || !img->pixels) return;
    int x0 = imax(clip_x0, x);
    int y0 = imax(clip_y0, y);
    int x1 = imin(clip_x1, x + (int)img->width);
    int y1 = imin(clip_y1, y + (int)img->height);
    if (x0 >= x1 || y0 >= y1) return;

    for (int yy = y0; yy < y1; yy++) {
        const u32 *src = img->pixels + (u32)(yy - y) * img->width;
        u32 *dst = gfx.back + (u32)yy * gfx.width;
        for (int xx = x0; xx < x1; xx++) {
            u32 p = src[xx - x];
            u32 a = (p >> 24) * alpha / 255;
            if (!a) continue;
            if (a >= 255) dst[xx] = p & 0xFFFFFFu;
            else put_pixel(&dst[xx], p & 0xFFFFFFu, a);
        }
    }
}

/* Draw an image scaled to w x h.  Nearest neighbour keeps this cheap; page
   images are usually shown near their natural size. */
void gfx_blit_scaled(const RvImage *img, int x, int y, int w, int h)
{
    if (!img || !img->pixels || w <= 0 || h <= 0 || !img->width || !img->height)
        return;
    int x0 = imax(clip_x0, x);
    int y0 = imax(clip_y0, y);
    int x1 = imin(clip_x1, x + w);
    int y1 = imin(clip_y1, y + h);
    if (x0 >= x1 || y0 >= y1) return;

    int iw = (int)img->width, ih = (int)img->height;
    for (int yy = y0; yy < y1; yy++) {
        int sy = (yy - y) * ih / h;
        if (sy < 0) sy = 0;
        if (sy >= ih) sy = ih - 1;
        const u32 *src = img->pixels + (u32)sy * img->width;
        u32 *dst = gfx.back + (u32)yy * gfx.width;
        for (int xx = x0; xx < x1; xx++) {
            int sx = (xx - x) * iw / w;
            if (sx < 0) sx = 0;
            if (sx >= iw) sx = iw - 1;
            u32 p = src[sx];
            u32 a = p >> 24;
            if (!a) continue;
            if (a >= 255) dst[xx] = p & 0xFFFFFFu;
            else put_pixel(&dst[xx], p & 0xFFFFFFu, a);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  Text                                                                      */
/* ------------------------------------------------------------------------- */
typedef struct {
    const FontDef *def;
    RvImage atlas;
    int loaded;
    u16 index[256];     /* codepoint -> glyph index, 0xFFFF when absent */
} FontCache;

static FontCache fonts[8];
static int font_count;

static void font_index(FontCache *fc)
{
    for (int c = 0; c < 256; c++)
        fc->index[c] = 0xFFFF;
    for (u16 i = 0; i < fc->def->count; i++) {
        u16 cp = fc->def->glyphs[i].cp;
        if (cp < 256 && fc->index[cp] == 0xFFFF)
            fc->index[cp] = i;
    }
}

/* A web font arrives with its atlas already rasterised: register it so the
   text path treats it exactly like a built-in face. */
int gfx_font_register(const FontDef *def, u32 *pixels, u32 w, u32 h)
{
    for (int i = 0; i < font_count; i++)
        if (fonts[i].def == def) return 1;
    if (font_count >= 8) return 0;
    FontCache *fc = &fonts[font_count++];
    fc->def = def;
    fc->atlas.width = w;
    fc->atlas.height = h;
    fc->atlas.pixels = pixels;
    fc->loaded = 1;
    font_index(fc);
    return 1;
}

static FontCache *font_cache(const FontDef *def)
{
    for (int i = 0; i < font_count; i++)
        if (fonts[i].def == def) return &fonts[i];
    if (font_count >= 8) return 0;
    FontCache *fc = &fonts[font_count++];
    fc->def = def;
    fc->atlas.width = fc->atlas.height = 0;
    fc->atlas.pixels = 0;
    fc->loaded = asset_load(def->asset, &fc->atlas);
    if (!fc->loaded) {
        serial_write("gfx: missing font atlas\r\n");
        for (;;) __asm__ volatile ("cli; hlt");
    }
    /* Text is ASCII, so a flat table removes the linear glyph scan that used
       to run for every character of every label on every frame. */
    font_index(fc);
    return fc;
}

void gfx_fonts_init(void)
{
    font_cache(&g_font_ui13);
    font_cache(&g_font_ui15);
    font_cache(&g_font_ui15sb);
    font_cache(&g_font_title19);
}

static const GlyphMetric *glyph_lookup(const FontDef *font, FontCache *fc,
                                       u16 cp)
{
    if (fc && cp < 256) {
        u16 i = fc->index[cp];
        return i == 0xFFFF ? 0 : &font->glyphs[i];
    }
    for (u16 i = 0; i < font->count; i++) {
        if (font->glyphs[i].cp == cp)
            return &font->glyphs[i];
    }
    return 0;
}

int gfx_text_width(const FontDef *font, const char *text, int tracking)
{
    FontCache *fc = font_cache(font);
    int w = 0;
    for (const char *p = text; *p; p++) {
        const GlyphMetric *g = glyph_lookup(font, fc, (u8)*p);
        if (!g) continue;
        w += g->adv + tracking;
    }
    if (w > 0) w -= tracking;
    return w;
}

int gfx_text(const FontDef *font, int x, int baseline, const char *text,
             u32 color, u8 alpha, int tracking)
{
    FontCache *fc = font_cache(font);
    if (!fc) return x;
    int aw = (int)fc->atlas.width;
    int pen = x;
    u32 c = color & 0xFFFFFFu;

    for (const char *p = text; *p; p++) {
        const GlyphMetric *g = glyph_lookup(font, fc, (u8)*p);
        if (!g) continue;
        if (g->w && g->h) {
            int gx = pen + g->ox;
            int gy = baseline + g->oy;
            int x0 = imax(clip_x0, gx);
            int y0 = imax(clip_y0, gy);
            int x1 = imin(clip_x1, gx + g->w);
            int y1 = imin(clip_y1, gy + g->h);
            for (int yy = y0; yy < y1; yy++) {
                const u32 *srow = fc->atlas.pixels + (u32)(g->y + (yy - gy)) * aw;
                u32 *drow = gfx.back + (u32)yy * gfx.width;
                for (int xx = x0; xx < x1; xx++) {
                    u32 cov = (srow[g->x + (xx - gx)] >> 16) & 0xFFu;
                    if (!cov) continue;
                    /* Glyph interiors are fully covered; skipping the blend
                       there keeps most of the text pixels single-store. */
                    if (cov == 255 && alpha == 255) {
                        drow[xx] = c;
                        continue;
                    }
                    u32 a = cov * alpha / 255;
                    put_pixel(&drow[xx], c, a);
                }
            }
        }
        pen += g->adv + tracking;
    }
    return pen;
}

/* ------------------------------------------------------------------------- */
/*  Cross-fade                                                                */
/* ------------------------------------------------------------------------- */
void gfx_fade_buffers(const u32 *a, const u32 *b, u32 *dst, u32 count, u8 t)
{
    for (u32 i = 0; i < count; i++) {
        dst[i] = blend_rgb(a[i], b[i], t) | 0xFF000000u;
    }
}
