#ifndef RVOS_STDLIB_H
#define RVOS_STDLIB_H

#include "stddef.h"

#ifdef __cplusplus
extern "C" {
#endif

int    atoi(const char *s);
long   atol(const char *s);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);

/* Non-standard, but handy in freestanding code: itoa() and utoa() format an
   integer into a caller-supplied buffer and return it. */
char  *itoa(int value, char *buf, int base);
char  *utoa(unsigned int value, char *buf, int base);

int    abs(int v);
long   labs(long v);

void   qsort(void *base, size_t count, size_t size,
             int (*cmp)(const void *, const void *));
void  *bsearch(const void *key, const void *base, size_t count, size_t size,
               int (*cmp)(const void *, const void *));

void  *malloc(size_t n);
void  *calloc(size_t n, size_t size);
void  *realloc(void *p, size_t n);
void   free(void *p);

void   srand(unsigned int seed);
int    rand(void);

#ifdef __cplusplus
}
#endif

#endif
