/* hello_cpp.rvx - demonstrates the C++ standard library headers.
 *
 * Built as an RVEX module linked against cpp.lib (std::string, std::cout,
 * new/delete) and c.lib (snprintf and the string routines behind them).
 * There are no static constructors: the strings are created and destroyed
 * explicitly in _start().
 */

#include <iostream>
#include <new>
#include <string>

extern "C" int _start(void)
{
    std::string greeting("ReverticalOS");
    greeting.append(" C++ module");
    greeting.append('!');

    std::cout << "hello from " << greeting.c_str() << std::endl;
    std::cout << "length=" << (unsigned int)greeting.size()
              << " heap ok" << std::endl;

    std::string *heap = new std::string("allocated with operator new");
    if (heap) {
        std::cout << heap->c_str() << std::endl;
        delete heap;
    }

    int *squares = new int[8];
    for (int i = 0; i < 8; i++)
        squares[i] = i * i;
    std::cout << "squares: " << squares[0] << " " << squares[1] << " "
              << squares[2] << " " << squares[3] << std::endl;
    delete[] squares;

    return 0;
}
