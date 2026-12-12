/* <iostream>: std::cout and std::endl on top of the module log. */

#include "iostream"
#include <cstdio>

extern "C" void rv_print(const char *s);

namespace std {

ostream cout;

ostream &ostream::operator<<(const char *s)
{
    rv_print(s ? s : "(null)");
    return *this;
}

ostream &ostream::operator<<(char c)
{
    char b[2];
    b[0] = c;
    b[1] = 0;
    rv_print(b);
    return *this;
}

ostream &ostream::operator<<(int v)
{
    char b[24];
    snprintf(b, sizeof(b), "%d", v);
    rv_print(b);
    return *this;
}

ostream &ostream::operator<<(unsigned int v)
{
    char b[24];
    snprintf(b, sizeof(b), "%u", v);
    rv_print(b);
    return *this;
}

ostream &ostream::operator<<(long v)
{
    char b[24];
    snprintf(b, sizeof(b), "%ld", v);
    rv_print(b);
    return *this;
}

ostream &ostream::operator<<(unsigned long v)
{
    char b[24];
    snprintf(b, sizeof(b), "%lu", v);
    rv_print(b);
    return *this;
}

ostream &endl(ostream &os)
{
    rv_print("\n");
    return os;
}

} /* namespace std */
