#ifndef RV_CPP_LIB_H
#define RV_CPP_LIB_H

/* C++ support library for ReverticalOS modules.
 *
 * Compile modules with:
 *   g++ -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics \
 *       -fno-use-cxa-atexit -mno-red-zone -fno-pic -fno-pie
 * There is no static constructor pass: give classes constexpr constructors or
 * initialise them explicitly.  new/delete and RvString are provided here.
 */

typedef unsigned long size_t;

/* Placement new, so headers that use it compile without <new>. */
inline void *operator new(size_t, void *p) noexcept { return p; }
inline void operator delete(void *, void *) noexcept {}

namespace rv {

/* A small owning string: enough for labels, titles and formatted lines
   without pulling in the C++ standard library. */
class String {
public:
    String();
    String(const char *s);
    String(const String &other);
    ~String();

    String &operator=(const String &other);
    String &operator=(const char *s);

    const char *c_str() const;
    size_t len() const;
    void clear();
    void append(const char *s);
    void append(char c);
    void reserve(size_t n);

private:
    char  *buf_;
    size_t len_;
    size_t cap_;
    void copy_from(const char *s, size_t n);
};

} /* namespace rv */

void *operator new(size_t n);
void *operator new[](size_t n);
void  operator delete(void *p) noexcept;
void  operator delete[](void *p) noexcept;
void  operator delete(void *p, size_t) noexcept;
void  operator delete[](void *p, size_t) noexcept;

#endif
