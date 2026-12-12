/* <stdio.h>: formatted output for ReverticalOS modules.
 *
 * There are no streams yet: printf() and friends format into a buffer and
 * hand the result to rv_print(), which writes to the module's output window
 * and the kernel log.
 */

#include "stdio.h"

extern void rv_print(const char *s);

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
    if (max == 0)
        o.out = NULL;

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
            width = va_arg(ap, int);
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
            else if (*p == 'z')
                longs = 1;      /* size_t is 64-bit in this ABI */
            p++;
        }

        char num[72];
        switch (*p) {
        case 'd':
        case 'i': {
            long v = longs ? va_arg(ap, long) : (long)va_arg(ap, int);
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
            unsigned long v = longs ? va_arg(ap, unsigned long)
                                    : (unsigned long)va_arg(ap, unsigned int);
            int base = *p == 'o' ? 8 : (*p == 'u' ? 10 : 16);
            to_base(v, base, *p == 'X', num);
            out_str(&o, num, -1, width, left, zero);
            break;
        }
        case 'p': {
            unsigned long v = (unsigned long)va_arg(ap, void *);
            num[0] = '0';
            num[1] = 'x';
            to_base(v, 16, 0, num + 2);
            out_str(&o, num, -1, width, left, 0);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);
            if (!left && width > 1)
                out_pad(&o, ' ', width - 1);
            out_ch(&o, c);
            if (left && width > 1)
                out_pad(&o, ' ', width - 1);
            break;
        }
        case 's':
            out_str(&o, va_arg(ap, const char *), prec, width, left, 0);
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
    va_start(ap, fmt);
    int n = vsnprintf(out, max, fmt, ap);
    va_end(ap);
    return n;
}

int vsprintf(char *out, const char *fmt, va_list ap)
{
    return vsnprintf(out, (size_t)-1, fmt, ap);
}

int sprintf(char *out, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(out, fmt, ap);
    va_end(ap);
    return n;
}

int vprintf(const char *fmt, va_list ap)
{
    char buf[512];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    rv_print(buf);
    return n;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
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
