#ifndef RV_C_LIB_H
#define RV_C_LIB_H

/* A small freestanding C library for ReverticalOS modules.
 *
 * The kernel has no libc: RVEX executables link against this RVLB library
 * instead.  It implements the string, memory and conversion routines a normal
 * program needs, plus malloc/free on the kernel module heap.  Nothing here
 * depends on Linux or on the standard headers.
 */

#ifdef __cplusplus
extern "C" {
#endif

typedef unsigned long size_t;
typedef long ssize_t;
typedef __builtin_va_list va_list;

#define NULL ((void *)0)

void  *memcpy(void *dst, const void *src, size_t n);
void  *memmove(void *dst, const void *src, size_t n);
void  *memset(void *dst, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);

size_t strlen(const char *s);
char  *strcpy(char *dst, const char *src);
char  *strncpy(char *dst, const char *src, size_t n);
char  *strcat(char *dst, const char *src);
char  *strncat(char *dst, const char *src, size_t n);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strstr(const char *hay, const char *needle);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);

int    atoi(const char *s);
long   atol(const char *s);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
char  *itoa(int value, char *buf, int base);
char  *utoa(unsigned int value, char *buf, int base);

int    abs(int v);
long   labs(long v);

int    toupper(int c);
int    tolower(int c);
int    isdigit(int c);
int    isspace(int c);
int    isalpha(int c);
int    isalnum(int c);
int    isxdigit(int c);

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

int    vsnprintf(char *out, size_t max, const char *fmt, va_list ap);
int    snprintf(char *out, size_t max, const char *fmt, ...);
int    printf(const char *fmt, ...);
int    puts(const char *s);
int    putchar(int c);

#ifdef __cplusplus
}
#endif

#endif
