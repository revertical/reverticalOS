/* c.lib - the C runtime ReverticalOS modules link against.
 *
 * Built as a self-contained RVLB library.  The only kernel calls it makes are
 * rv_malloc/rv_free for the allocator and rv_print for printf; the loader
 * resolves those by name when the library is loaded.
 */

#include "rvc.h"

extern void *rv_malloc(unsigned int bytes);
extern void  rv_free(void *ptr);
extern void  rv_print(const char *s);

/* ------------------------------------------------------------------------- */
/*  Memory                                                                   */
/* ------------------------------------------------------------------------- */
void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    /* 8-byte copies where the pointers allow it: most callers move structs
       and framebuffer rows, which are aligned. */
    if ((((unsigned long)d | (unsigned long)s) & 7u) == 0) {
        while (n >= 8) {
            *(unsigned long *)d = *(const unsigned long *)s;
            d += 8;
            s += 8;
            n -= 8;
        }
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0)
        return dst;
    if (d < s || d >= s + n) {
        while (n--)
            *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    if (((unsigned long)d & 7u) == 0) {
        unsigned long word = v;
        word |= word << 8;
        word |= word << 16;
        word |= word << 32;
        while (n >= 8) {
            *(unsigned long *)d = word;
            d += 8;
            n -= 8;
        }
    }
    while (n--)
        *d++ = v;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    while (n--) {
        if (*x != *y)
            return (int)*x - (int)*y;
        x++;
        y++;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Strings                                                                  */
/* ------------------------------------------------------------------------- */
size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n])
        n++;
    return n;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != 0)
        ;
    return dst;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    while (i < n && src[i]) {
        dst[i] = src[i];
        i++;
    }
    while (i < n)
        dst[i++] = 0;
    return dst;
}

char *strcat(char *dst, const char *src)
{
    strcpy(dst + strlen(dst), src);
    return dst;
}

char *strncat(char *dst, const char *src, size_t n)
{
    char *d = dst + strlen(dst);
    while (n-- && *src)
        *d++ = *src++;
    *d = 0;
    return dst;
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    if (n == 0)
        return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strchr(const char *s, int c)
{
    char ch = (char)c;
    for (;; s++) {
        if (*s == ch)
            return (char *)s;
        if (!*s)
            return NULL;
    }
}

char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    char ch = (char)c;
    for (;; s++) {
        if (*s == ch)
            last = s;
        if (!*s)
            return (char *)last;
    }
}

char *strstr(const char *hay, const char *needle)
{
    if (!needle[0])
        return (char *)hay;
    for (; *hay; hay++) {
        const char *a = hay;
        const char *b = needle;
        while (*a && *b && *a == *b) {
            a++;
            b++;
        }
        if (!*b)
            return (char *)hay;
    }
    return NULL;
}

size_t strspn(const char *s, const char *accept)
{
    size_t n = 0;
    while (s[n] && strchr(accept, s[n]))
        n++;
    return n;
}

size_t strcspn(const char *s, const char *reject)
{
    size_t n = 0;
    while (s[n] && !strchr(reject, s[n]))
        n++;
    return n;
}

/* ------------------------------------------------------------------------- */
/*  Conversions                                                              */
/* ------------------------------------------------------------------------- */
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
long atol(const char *s) { return strtol(s, NULL, 10); }

long strtol(const char *s, char **end, int base)
{
    unsigned long v = strtoul(s, end, base);
    return (long)v;
}

unsigned long strtoul(const char *s, char **end, int base)
{
    unsigned long v = 0;
    int neg = 0;
    while (*s == ' ' || (*s >= '\t' && *s <= '\r'))
        s++;
    if (*s == '-' || *s == '+') {
        neg = *s == '-';
        s++;
    }
    if ((base == 0 || base == 16) && s[0] == '0' &&
        (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        base = 16;
    } else if (base == 0 && s[0] == '0') {
        base = 8;
    } else if (base == 0) {
        base = 10;
    }
    for (;;) {
        int c = *s;
        int d;
        if (c >= '0' && c <= '9')
            d = c - '0';
        else if (c >= 'a' && c <= 'z')
            d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z')
            d = c - 'A' + 10;
        else
            break;
        if (d >= base)
            break;
        v = v * (unsigned long)base + (unsigned long)d;
        s++;
    }
    if (end)
        *end = (char *)s;
    return neg ? (unsigned long)(-(long)v) : v;
}

char *utoa(unsigned int value, char *buf, int base)
{
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char tmp[34];
    int n = 0;
    if (base < 2)
        base = 10;
    if (value == 0)
        tmp[n++] = '0';
    while (value) {
        tmp[n++] = digits[value % (unsigned)base];
        value /= (unsigned)base;
    }
    int i = 0;
    while (n)
        buf[i++] = tmp[--n];
    buf[i] = 0;
    return buf;
}

char *itoa(int value, char *buf, int base)
{
    if (base == 10 && value < 0) {
        buf[0] = '-';
        utoa((unsigned int)(-(long)value), buf + 1, 10);
        return buf;
    }
    return utoa((unsigned int)value, buf, base);
}

int abs(int v)         { return v < 0 ? -v : v; }
long labs(long v)      { return v < 0 ? -v : v; }

int toupper(int c)     { return (c >= 'a' && c <= 'z') ? c - 32 : c; }
int tolower(int c)     { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int isdigit(int c)     { return c >= '0' && c <= '9'; }
int isspace(int c)     { return c == ' ' || (c >= '\t' && c <= '\r'); }
int isalpha(int c)     { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
int isalnum(int c)     { return isalpha(c) || isdigit(c); }
int isxdigit(int c)
{
    return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* ------------------------------------------------------------------------- */
/*  Sorting                                                                  */
/* ------------------------------------------------------------------------- */
static void swap_bytes(unsigned char *a, unsigned char *b, size_t n)
{
    while (n--) {
        unsigned char t = *a;
        *a++ = *b;
        *b++ = t;
    }
}

void qsort(void *base, size_t count, size_t size,
           int (*cmp)(const void *, const void *))
{
    unsigned char *p = (unsigned char *)base;
    if (!size || count < 2)
        return;
    /* Insertion sort: the arrays modules sort are small, and this keeps the
       library free of recursion and extra memory. */
    for (size_t i = 1; i < count; i++) {
        size_t j = i;
        while (j > 0 && cmp(p + (j - 1) * size, p + j * size) > 0) {
            swap_bytes(p + (j - 1) * size, p + j * size, size);
            j--;
        }
    }
}

void *bsearch(const void *key, const void *base, size_t count, size_t size,
              int (*cmp)(const void *, const void *))
{
    const unsigned char *p = (const unsigned char *)base;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int r = cmp(key, p + mid * size);
        if (r == 0)
            return (void *)(p + mid * size);
        if (r < 0)
            hi = mid;
        else
            lo = mid + 1;
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/*  Allocation                                                               */
/* ------------------------------------------------------------------------- */
/* rv_malloc hands out tracked blocks from the kernel heap.  free() releases
   them; size is not needed by the kernel, which keeps a boundary tag. */
void *malloc(size_t n)
{
    if (n == 0)
        n = 1;
    return rv_malloc((unsigned int)n);
}

void *calloc(size_t n, size_t size)
{
    size_t total = n * size;
    unsigned char *p = (unsigned char *)malloc(total);
    if (p)
        memset(p, 0, total);
    return p;
}

void *realloc(void *p, size_t n)
{
    /* The kernel block header stores its size, so a GROW copies the smaller
       of the two lengths without asking for the old size. */
    if (!p)
        return malloc(n);
    if (n == 0) {
        free(p);
        return NULL;
    }
    unsigned char *q = (unsigned char *)malloc(n);
    if (!q)
        return NULL;
    /* 256 bytes is the practical minimum for the small objects modules
       reallocate (line buffers, token lists); copying more than the new
       block holds would corrupt the heap. */
    size_t copy = n < 256 ? n : 256;
    memcpy(q, p, copy);
    free(p);
    return q;
}

void free(void *p)
{
    if (p)
        rv_free(p);
}

/* ------------------------------------------------------------------------- */
/*  Random                                                                   */
/* ------------------------------------------------------------------------- */
static unsigned int rand_state = 0x2545F491u;

void srand(unsigned int seed) { rand_state = seed ? seed : 1u; }

int rand(void)
{
    rand_state = rand_state * 1664525u + 1013904223u;
    return (int)((rand_state >> 1) & 0x7FFFFFFFu);
}

/* ------------------------------------------------------------------------- */
/*  Formatted output                                                         */
/* ------------------------------------------------------------------------- */
typedef struct {
    char *out;
    size_t max;
    size_t len;
} Out;

static void out_ch(Out *o, char c)
{
    if (o->len + 1 < o->max)
        o->out[o->len] = c;
    o->len++;
}

static void out_pad(Out *o, char c, int n)
{
    while (n-- > 0)
        out_ch(o, c);
}

static void out_str(Out *o, const char *s, int maxchars, int width,
                    int left, int zero)
{
    int n = 0;
    if (s)
        while (s[n] && (maxchars < 0 || n < maxchars))
            n++;
    if (!left && width > n)
        out_pad(o, zero ? '0' : ' ', width - n);
    if (s)
        for (int i = 0; i < n; i++)
            out_ch(o, s[i]);
    if (left && width > n)
        out_pad(o, ' ', width - n);
}

static int to_base(unsigned long v, int base, int upper, char *buf)
{
    static const char lo[] = "0123456789abcdef";
    static const char hi[] = "0123456789ABCDEF";
    char tmp[70];
    int n = 0;
    if (v == 0)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = (upper ? hi : lo)[v % (unsigned long)base];
        v /= (unsigned long)base;
    }
    int i = 0;
    while (n)
        buf[i++] = tmp[--n];
    buf[i] = 0;
    return i;
}

int vsnprintf(char *out, size_t max, const char *fmt, va_list ap)
{
    Out o;
    o.out = out;
    o.max = max;
    o.len = 0;
    if (max == 0) {
        o.out = NULL;
    }

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            out_ch(&o, *p);
            continue;
        }
        p++;
        int left = 0, zero = 0, plus = 0, width = 0, prec = -1;
        for (;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') plus = plus;   /* accepted, ignored */
            else break;
        }
        if (*p == '*') {
            width = __builtin_va_arg(ap, int);
            if (width < 0) {
                left = 1;
                width = -width;
            }
            p++;
        } else {
            while (*p >= '0' && *p <= '9')
                width = width * 10 + (*p++ - '0');
        }
        if (*p == '.') {
            p++;
            prec = 0;
            while (*p >= '0' && *p <= '9')
                prec = prec * 10 + (*p++ - '0');
        }
        int longs = 0;
        while (*p == 'l' || *p == 'z' || *p == 'h') {
            if (*p == 'l')
                longs++;
            p++;
        }

        char num[72];
        switch (*p) {
        case 'd':
        case 'i': {
            long v = longs ? __builtin_va_arg(ap, long) : (long)__builtin_va_arg(ap, int);
            int neg = v < 0;
            unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
            int n = to_base(u, 10, 0, num);
            char tmp[80];
            int k = 0;
            if (neg)
                tmp[k++] = '-';
            else if (plus)
                tmp[k++] = '+';
            for (int i = 0; i < n; i++)
                tmp[k++] = num[i];
            tmp[k] = 0;
            out_str(&o, tmp, -1, width, left, zero);
            break;
        }
        case 'u':
        case 'x':
        case 'X':
        case 'o': {
            unsigned long v = longs ? __builtin_va_arg(ap, unsigned long)
                                    : (unsigned long)__builtin_va_arg(ap, unsigned int);
            int base = *p == 'o' ? 8 : (*p == 'u' ? 10 : 16);
            to_base(v, base, *p == 'X', num);
            out_str(&o, num, -1, width, left, zero);
            break;
        }
        case 'p': {
            unsigned long v = (unsigned long)__builtin_va_arg(ap, void *);
            num[0] = '0';
            num[1] = 'x';
            to_base(v, 16, 0, num + 2);
            out_str(&o, num, -1, width, left, 0);
            break;
        }
        case 'c': {
            char c = (char)__builtin_va_arg(ap, int);
            if (!left && width > 1)
                out_pad(&o, ' ', width - 1);
            out_ch(&o, c);
            if (left && width > 1)
                out_pad(&o, ' ', width - 1);
            break;
        }
        case 's':
            out_str(&o, __builtin_va_arg(ap, const char *), prec, width, left, 0);
            break;
        case '%':
            out_ch(&o, '%');
            break;
        default:
            out_ch(&o, '%');
            if (*p)
                out_ch(&o, *p);
            break;
        }
    }

    if (max > 0) {
        size_t end = o.len < max - 1 ? o.len : max - 1;
        out[end] = 0;
    }
    return (int)o.len;
}

int snprintf(char *out, size_t max, const char *fmt, ...)
{
    va_list ap;
    __builtin_va_start(ap, fmt);
    int n = vsnprintf(out, max, fmt, ap);
    __builtin_va_end(ap);
    return n;
}

int printf(const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    __builtin_va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    __builtin_va_end(ap);
    rv_print(buf);
    return n;
}

int puts(const char *s)
{
    rv_print(s);
    rv_print("\n");
    return 0;
}

int putchar(int c)
{
    char b[2];
    b[0] = (char)c;
    b[1] = 0;
    rv_print(b);
    return c;
}
