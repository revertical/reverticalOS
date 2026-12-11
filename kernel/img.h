#ifndef RVOS_IMG_H
#define RVOS_IMG_H

#include "types.h"

/* Image decoding for the browser: PNG, GIF (first frame), BMP, baseline
   JPEG, SVG and WebP, all writing packed 0xAARRGGBB pixels into a
   caller-provided scratch buffer.  Nothing allocates; an image that does not
   fit is refused instead of truncating.

   The decoders are deliberately strict: a malformed file must fail rather
   than read past the end of the scratch buffer. */

#define IMG_FORMAT_NONE 0
#define IMG_FORMAT_PNG  1
#define IMG_FORMAT_GIF  2
#define IMG_FORMAT_BMP  3
#define IMG_FORMAT_JPEG 4
#define IMG_FORMAT_SVG  5
#define IMG_FORMAT_WEBP 6

typedef struct {
    int w, h;
    u32 *px;
} Img;

int img_format(const u8 *data, int len);
int img_decode(const u8 *data, int len, u32 *scratch, int scratch_px,
               Img *out);

#endif
