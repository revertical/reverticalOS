/* Hello.rvx - demonstrates a real RVEX executable importing an RVLB library.
 *
 * The kernel loader maps this image, rebases its absolute references,
 * resolves rv_print/rv_tick_ms from the kernel API, printf/strlen from
 * /System/Libs/c.lib and rvstd_* from /System/Libs/rvstd.lib, then calls
 * _start() on a private stack.
 */

#include <stdio.h>
#include <string.h>

typedef unsigned int u32;

extern u32 rv_tick_ms(void);
extern void *rv_alloc(u32 bytes);
extern u32 rv_rand(void);

extern const char *rvstd_banner(void);
extern u32 rvstd_fib(u32 n);
extern u32 rvstd_gcd(u32 a, u32 b);

int _start(void)
{
    printf("Hello from an RVEX executable.\n");
    printf("%s", rvstd_banner());

    printf("fib(20) = %u\n", rvstd_fib(20));
    printf("gcd(1071, 462) = %u\n", rvstd_gcd(1071, 462));
    printf("kernel tick: %u\n", rv_tick_ms());
    printf("random: %u\n", rv_rand() % 100000);

    char *heap = (char *)rv_alloc(64);
    if (heap) {
        for (int i = 0; i < 26; i++)
            heap[i] = (char)('A' + i);
        heap[26] = 0;
        printf("rv_alloc(64) -> %s\n", heap);
    }

    printf("banner length: %u\n", (unsigned)strlen(rvstd_banner()));

    return 0;
}
