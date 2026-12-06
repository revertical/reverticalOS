#ifndef RVOS_FONT_H
#define RVOS_FONT_H

#include "types.h"
#include "assets.h"

/* Web fonts: TrueType/OpenType (glyf outlines) and WOFF, rasterised into a
   glyph atlas at load time so the rest of the kernel can treat them like the
   built-in bitmap fonts.

   A family has one size; headings keep their own size only for the built-in
   faces.  That is a deliberate limit: the atlas is static memory, and a
   browser that runs out of it stops drawing text. */

#define FONT_FAMILIES 2

/* Register a family from a font file.  Returns a 1-based family id, or 0 when
   the data is not a usable font. */
int  font_add(const char *family, const u8 *data, int len);

/* Look a family name up case-insensitively; 0 when it is not loaded. */
int  font_family_id(const char *name, int len);

/* The FontDef for a family (1-based), or NULL. */
const FontDef *font_def(int family);

#endif
