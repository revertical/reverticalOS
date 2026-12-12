#ifndef RVOS_STDIO_H
#define RVOS_STDIO_H

#include "stddef.h"
#include "stdarg.h"

#ifdef __cplusplus
extern "C" {
#endif

int vsnprintf(char *out, size_t max, const char *fmt, va_list ap);
int snprintf(char *out, size_t max, const char *fmt, ...);
int vsprintf(char *out, const char *fmt, va_list ap);
int sprintf(char *out, const char *fmt, ...);

int printf(const char *fmt, ...);
int vprintf(const char *fmt, va_list ap);

int puts(const char *s);
int putchar(int c);

#ifdef __cplusplus
}
#endif

#endif
