#ifndef RVOS_STDINT_H
#define RVOS_STDINT_H

/* <stdint.h> for ReverticalOS modules: exact-width integer types and their
 * limits.  The widths follow x86-64 (LP64). */

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef signed short       int16_t;
typedef unsigned short     uint16_t;
typedef signed int         int32_t;
typedef unsigned int       uint32_t;
typedef signed long long   int64_t;
typedef unsigned long long uint64_t;

typedef signed char        int_least8_t;
typedef unsigned char      uint_least8_t;
typedef signed short       int_least16_t;
typedef unsigned short     uint_least16_t;
typedef signed int         int_least32_t;
typedef unsigned int       uint_least32_t;
typedef signed long long   int_least64_t;
typedef unsigned long long uint_least64_t;

typedef signed long        intptr_t;
typedef unsigned long      uintptr_t;
typedef signed long        intmax_t;
typedef unsigned long      uintmax_t;

#define INT8_MIN   (-128)
#define INT8_MAX   127
#define UINT8_MAX  255u

#define INT16_MIN  (-32768)
#define INT16_MAX  32767
#define UINT16_MAX 65535u

#define INT32_MIN  (-2147483647 - 1)
#define INT32_MAX  2147483647
#define UINT32_MAX 4294967295u

#define INT64_MIN  (-9223372036854775807LL - 1)
#define INT64_MAX  9223372036854775807LL
#define UINT64_MAX 18446744073709551615ULL

#endif
