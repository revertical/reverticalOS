#ifndef RVOS_SVG_H
#define RVOS_SVG_H

#include "img.h"

/* Rasterize an SVG document into packed 0xAARRGGBB pixels.  The image is
   drawn at its intrinsic size (viewBox or width/height), scaled down until it
   fits both the scratch buffer and a fixed maximum.  Only the drawing subset
   of SVG that icons and simple illustrations use is implemented: paths,
   basic shapes, groups, transforms, solid fills and strokes.  Text and
   filters are ignored. */
int svg_decode(const u8 *data, int len, u32 *out, int maxpx, Img *img);

/* True when the document looks like SVG rather than HTML or another image. */
int svg_detect(const u8 *data, int len);

#endif
