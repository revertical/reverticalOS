#ifndef RVOS_STDDEF_H
#define RVOS_STDDEF_H

/* <stddef.h> for ReverticalOS modules.
 *
 * RVEX targets x86-64, so the pointer-sized types are the LP64 ones.  The
 * kernel has no libc: this header supplies only the handful of definitions
 * the rest of the C library and ordinary module code expect.
 */

typedef unsigned long size_t;
typedef long          ssize_t;
typedef long          ptrdiff_t;

#ifndef NULL
#define NULL ((void *)0)
#endif

#define offsetof(type, member) __builtin_offsetof(type, member)

#endif
