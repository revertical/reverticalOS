/* hello_cpp.rvx - demonstrates the C++ support library.
 *
 * Built as an RVEX module linked against cpp.lib (RvString, new/delete) and
 * c.lib (printf, strlen).  There are no static constructors: RvString is
 * created and destroyed explicitly in _start().
 */

#include "rvc.h"
#include "rvcpp.h"

extern "C" void rv_print(const char *s);

extern "C" int _start(void)
{
    rv::String greeting("ReverticalOS");
    greeting.append(" C++ module");
    greeting.append('!');

    printf("hello from %s\n", greeting.c_str());
    printf("length=%u heap ok\n", (unsigned int)greeting.len());

    rv::String *heap = new rv::String("allocated with operator new");
    if (heap) {
        rv_print(heap->c_str());
        rv_print("\n");
        delete heap;
    }

    int *numbers = new int[8];
    for (int i = 0; i < 8; i++)
        numbers[i] = i * i;
    printf("squares: %d %d %d %d\n", numbers[0], numbers[1], numbers[2],
           numbers[3]);
    delete[] numbers;

    return 0;
}
