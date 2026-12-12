#ifndef RVOS_STDARG_H
#define RVOS_STDARG_H

/* <stdarg.h> for ReverticalOS modules.  GCC and clang both provide the
 * builtins these macros need, so there is no runtime support to link. */

typedef __builtin_va_list va_list;

#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_end(ap)         __builtin_va_end(ap)
#define va_copy(dst, src)  __builtin_va_copy(dst, src)

#endif
