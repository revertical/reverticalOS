/* <new>: operator new and delete on the kernel module heap. */

#include "new"

extern "C" void *rv_malloc(unsigned int bytes);
extern "C" void  rv_free(void *ptr);

void *operator new(size_t n)
{
    return rv_malloc((unsigned int)(n ? n : 1));
}

void *operator new[](size_t n)
{
    return rv_malloc((unsigned int)(n ? n : 1));
}

void operator delete(void *p) noexcept
{
    if (p)
        rv_free(p);
}

void operator delete[](void *p) noexcept
{
    if (p)
        rv_free(p);
}

void operator delete(void *p, size_t) noexcept
{
    if (p)
        rv_free(p);
}

void operator delete[](void *p, size_t) noexcept
{
    if (p)
        rv_free(p);
}
