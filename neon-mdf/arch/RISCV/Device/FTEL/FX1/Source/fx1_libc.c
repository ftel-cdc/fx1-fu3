/* The few freestanding C library functions the kernel and the CLI use (the
 * image links no C library). GCC may also emit calls to memcpy/memset for
 * struct copies and clears. */
#include <stddef.h>
#include <stdint.h>

void* memset(void* dst, int c, size_t n)
{
    unsigned char* d = dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void* memcpy(void* restrict dst, const void* restrict src, size_t n)
{
    unsigned char* d = dst;
    const unsigned char* s = src;
    while (n--) *d++ = *s++;
    return dst;
}

void* memmove(void* dst, const void* src, size_t n)
{
    unsigned char* d = dst;
    const unsigned char* s = src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

int memcmp(const void* a, const void* b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (; n; --n, ++x, ++y)
        if (*x != *y) return *x - *y;
    return 0;
}

size_t strlen(const char* s)
{
    const char* p = s;
    while (*p) ++p;
    return (size_t)(p - s);
}

int strcmp(const char* a, const char* b)
{
    while (*a && *a == *b) ++a, ++b;
    return (unsigned char)*a - (unsigned char)*b;
}

#include "fx1/fx1_memory_map.h"
#if !FX1_HAS_ATOMICS
/* Without the A extension GCC turns __atomic_* builtins into libatomic calls.
 * One hart: masking interrupts around a plain read-modify-write is atomic
 * (the ETH driver uses them for ISR-shared status words). */
static unsigned atomic_enter(void)
{
    unsigned mstatus;
    __asm__ volatile("csrrci %0, mstatus, 8" : "=r"(mstatus)::"memory");
    return mstatus & 8u;
}

static void atomic_exit(unsigned saved)
{
    if (saved) __asm__ volatile("csrsi mstatus, 8" ::: "memory");
}

uint32_t __atomic_fetch_or_4(volatile void* ptr, uint32_t value, int order)
{
    (void)order;
    volatile uint32_t* word = ptr;
    const unsigned saved = atomic_enter();
    const uint32_t old = *word;
    *word = old | value;
    atomic_exit(saved);
    return old;
}

uint32_t __atomic_fetch_and_4(volatile void* ptr, uint32_t value, int order)
{
    (void)order;
    volatile uint32_t* word = ptr;
    const unsigned saved = atomic_enter();
    const uint32_t old = *word;
    *word = old & value;
    atomic_exit(saved);
    return old;
}

uint32_t __atomic_fetch_add_4(volatile void* ptr, uint32_t value, int order)
{
    (void)order;
    volatile uint32_t* word = ptr;
    const unsigned saved = atomic_enter();
    const uint32_t old = *word;
    *word = old + value;
    atomic_exit(saved);
    return old;
}

uint32_t __atomic_exchange_4(volatile void* ptr, uint32_t value, int order)
{
    (void)order;
    volatile uint32_t* word = ptr;
    const unsigned saved = atomic_enter();
    const uint32_t old = *word;
    *word = value;
    atomic_exit(saved);
    return old;
}

_Bool __atomic_compare_exchange_4(volatile void* ptr, void* expected, uint32_t desired, _Bool weak,
                                  int success, int failure)
{
    (void)weak;
    (void)success;
    (void)failure;
    volatile uint32_t* word = ptr;
    uint32_t* want = expected;
    const unsigned saved = atomic_enter();
    const uint32_t old = *word;
    const _Bool equal = old == *want;
    if (equal) *word = desired;
    else *want = old;
    atomic_exit(saved);
    return equal;
}
#endif
