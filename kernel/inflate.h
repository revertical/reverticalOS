#ifndef RVOS_INFLATE_H
#define RVOS_INFLATE_H

#include "types.h"

/* DEFLATE (RFC 1951) and its zlib wrapper (RFC 1950).  Both write into a
   caller-provided buffer and return the number of bytes produced, or -1 for
   a corrupt stream or one that would overflow the buffer.  They are used by
   the PNG decoder, the WOFF font loader and the Gzip-free parts of the web
   stack; there is no allocation anywhere. */

int inflate_raw(const u8 *src, int len, u8 *dst, int cap);
int inflate_zlib(const u8 *src, int len, u8 *dst, int cap);
int inflate_gzip(const u8 *src, int len, u8 *dst, int cap);

#endif
