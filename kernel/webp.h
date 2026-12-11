#ifndef RVOS_WEBP_H
#define RVOS_WEBP_H

#include "img.h"

/* Decode a WebP image (RIFF container) into packed 0xAARRGGBB pixels.
   Both the lossless (VP8L) and the lossy (VP8) bitstreams are supported, as
   are the extended container's alpha channel and the first frame of an
   animation.  The caller's scratch buffer must hold width * height pixels. */
int webp_decode(const u8 *data, int len, u32 *out, int maxpx, Img *img);

/* Decode the alpha plane of a lossy image into one byte per pixel.  The
   scratch buffer is used for the intermediate lossless image and must hold
   width * height pixels. */
int webp_alpha_decode(const u8 *alpha, int alen, u32 *scratch, int w, int h,
                      u8 *dst);

/* Decode a raw VP8 key frame (the payload of a "VP " chunk).  `alpha` and
   `alen` describe the optional ALPH chunk and may be null. */
int vp8_decode(const u8 *data, int len, u32 *out, int maxpx, Img *img,
               const u8 *alpha, int alen);

#endif
