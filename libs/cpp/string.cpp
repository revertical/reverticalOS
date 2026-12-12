/* <string>: the implementation behind libs/cpp/string. */

#include "string"
#include <cstring>

extern "C" void *rv_malloc(unsigned int bytes);
extern "C" void  rv_free(void *ptr);

namespace std {

string::string() : buf_(0), len_(0), cap_(0) {}

string::string(const char *s) : buf_(0), len_(0), cap_(0)
{
    if (s)
        copy_from(s, strlen(s));
}

string::string(const string &other) : buf_(0), len_(0), cap_(0)
{
    if (other.buf_)
        copy_from(other.buf_, other.len_);
}

string::~string()
{
    if (buf_)
        rv_free(buf_);
}

void string::reserve(size_t n)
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

void string::copy_from(const char *s, size_t n)
{
    reserve(n);
    if (!buf_)
        return;
    memcpy(buf_, s, n);
    buf_[n] = 0;
    len_ = n;
}

string &string::operator=(const string &other)
{
    if (this != &other) {
        if (other.buf_)
            copy_from(other.buf_, other.len_);
        else
            clear();
    }
    return *this;
}

string &string::operator=(const char *s)
{
    if (s)
        copy_from(s, strlen(s));
    else
        clear();
    return *this;
}

const char *string::c_str() const { return buf_ ? buf_ : ""; }
size_t string::size() const { return len_; }
size_t string::length() const { return len_; }
bool string::empty() const { return len_ == 0; }

void string::clear()
{
    len_ = 0;
    if (buf_)
        buf_[0] = 0;
}

void string::append(const char *s)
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

void string::append(char c)
{
    reserve(len_ + 1);
    if (!buf_)
        return;
    buf_[len_++] = c;
    buf_[len_] = 0;
}

} /* namespace std */
