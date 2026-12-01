#ifndef RVOS_X25519_H
#define RVOS_X25519_H

#include "types.h"

/* RFC 7748 X25519.  out = scalar * point (all inputs 32 bytes). */
void x25519(u8 out[32], const u8 scalar[32], const u8 point[32]);

/* out = scalar * basepoint, for the ephemeral key exchange. */
void x25519_base(u8 out[32], const u8 scalar[32]);

#endif
