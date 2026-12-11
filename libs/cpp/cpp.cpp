/* cpp.lib - C++ runtime support for ReverticalOS modules.
 *
 * new/delete use the kernel module heap.  RvString is a tiny owning string so
 * a module can use a class with constructors and a destructor without the
 * standard library.  Built with exceptions and RTTI off: the kernel has no
 * unwinder.
 */

#include "rvcpp.h"
#include "rvc.h"

extern "C" void *rv_malloc(unsigned int bytes);
extern "C" void  rv_free(void *ptr);

/* ------------------------------------------------------------------------- */
/*  Allocation                                                               */
/* ------------------------------------------------------------------------- */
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

/* ------------------------------------------------------------------------- */
/*  RvString                                                                 */
/* ------------------------------------------------------------------------- */
namespace rv {

String::String() : buf_(0), len_(0), cap_(0) {}

String::String(const char *s) : buf_(0), len_(0), cap_(0)
{
    if (s)
        copy_from(s, strlen(s));
}

String::String(const String &other) : buf_(0), len_(0), cap_(0)
{
    if (other.buf_)
        copy_from(other.buf_, other.len_);
}

String::~String()
{
    if (buf_)
        rv_free(buf_);
}

void String::reserve(size_t n)
{
    if (n <= cap_)
        return;
    size_t want = cap_ ? cap_ : 16;
    while (want < n + 1)
        want *= 2;
    char *nb = (char *)rv_malloc((unsigned int)want);
    if (!nb)
        return;
    if (buf_) {
        memcpy(nb, buf_, len_ + 1);
        rv_free(buf_);
    } else {
        nb[0] = 0;
    }
    buf_ = nb;
    cap_ = want;
}

void String::copy_from(const char *s, size_t n)
{
    reserve(n);
    if (!buf_)
        return;
    memcpy(buf_, s, n);
    buf_[n] = 0;
    len_ = n;
}

String &String::operator=(const String &other)
{
    if (this != &other) {
        if (other.buf_)
            copy_from(other.buf_, other.len_);
        else
            clear();
    }
    return *this;
}

String &String::operator=(const char *s)
{
    if (s)
        copy_from(s, strlen(s));
    else
        clear();
    return *this;
}

const char *String::c_str() const { return buf_ ? buf_ : ""; }
size_t String::len() const { return len_; }

void String::clear()
{
    len_ = 0;
    if (buf_)
        buf_[0] = 0;
}

void String::append(const char *s)
{
    if (!s)
        return;
    size_t n = strlen(s);
    reserve(len_ + n);
    if (!buf_)
        return;
    memcpy(buf_ + len_, s, n);
    len_ += n;
    buf_[len_] = 0;
}

void String::append(char c)
{
    reserve(len_ + 1);
    if (!buf_)
        return;
    buf_[len_++] = c;
    buf_[len_] = 0;
}

} /* namespace rv */
