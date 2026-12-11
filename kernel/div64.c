/* 64-bit division helpers.
 *
 * The kernel is linked freestanding and there is no 32-bit libgcc on the
 * build host, so provide the two routines gcc emits for u64 arithmetic.
 */
#include "types.h"

static u64 udivmod64(u64 num, u64 den, u64 *rem)
{
    u64 quot = 0;
    u64 rest = 0;
    if (!den) {
        if (rem) *rem = 0;
        return 0;
    }
    for (int i = 63; i >= 0; i--) {
        rest = (rest << 1) | ((num >> i) & 1u);
        if (rest >= den) {
            rest -= den;
            quot |= ((u64)1 << i);
        }
    }
    if (rem) *rem = rest;
    return quot;
}

u64 __udivdi3(u64 num, u64 den)
{
    return udivmod64(num, den, 0);
}

u64 __umoddi3(u64 num, u64 den)
{
    u64 rem = 0;
    udivmod64(num, den, &rem);
    return rem;
}

u64 __udivmoddi4(u64 num, u64 den, u64 *rem)
{
    return udivmod64(num, den, rem);
}

/* Signed forms too: the JavaScript engine and user modules divide 64-bit
   signed values, and gcc emits these names for that. */
long long __divdi3(long long a, long long b)
{
    int neg = 0;
    unsigned long long ua, ub;
    if (a < 0) { ua = (unsigned long long)(-(a + 1)) + 1u; neg ^= 1; }
    else ua = (unsigned long long)a;
    if (b < 0) { ub = (unsigned long long)(-(b + 1)) + 1u; neg ^= 1; }
    else ub = (unsigned long long)b;
    unsigned long long q = udivmod64(ua, ub, 0);
    return neg ? -(long long)q : (long long)q;
}

long long __moddi3(long long a, long long b)
{
    int neg = a < 0;
    unsigned long long ua = neg ? (unsigned long long)(-(a + 1)) + 1u
                                : (unsigned long long)a;
    unsigned long long ub = b < 0 ? (unsigned long long)(-(b + 1)) + 1u
                                  : (unsigned long long)b;
    unsigned long long r;
    udivmod64(ua, ub, &r);
    return neg ? -(long long)r : (long long)r;
}
