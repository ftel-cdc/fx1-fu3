/* The few freestanding C library functions the kernel and the CLI use (the
 * image links no C library). GCC may also emit calls to memcpy/memset for
 * struct copies and clears. */
#include <stddef.h>
#include <stdint.h>

/* Word view of byte buffers (no strict-aliasing assumption). */
typedef uint32_t __attribute__((may_alias)) fx1_word_t;

/* Keep GCC from turning the loops below back into memcpy/memset calls. */
#define FX1_LIBC_LOOP __attribute__((optimize("no-tree-loop-distribute-patterns")))

/* Forward copy by 32-bit words: every load/store without a cache is a bus
 * access (FPGA: 10 to 50 cycles), so word accesses cut a copy by about four.
 * Pointers of different alignment: aligned words are read and shifted
 * together (an RTP payload after its 14 header bytes, 1286 bytes per H.264
 * fragment, has any alignment). Such a read may touch up to 3 bytes before
 * and after the source, inside the words that hold its first and last bytes:
 * for memory, not for device registers. Safe for overlapping buffers with
 * dst < src (memmove). */
static FX1_LIBC_LOOP void copy_forward(unsigned char* d, const unsigned char* s, size_t n)
{
    const uintptr_t skew = (uintptr_t)d ^ (uintptr_t)s;
    if (n >= 8u && (skew & 3u) == 0u) {
        while (((uintptr_t)d & 3u) != 0u) {
            *d++ = *s++;
            --n;
        }
        fx1_word_t* dw = (fx1_word_t*)(void*)d;
        const fx1_word_t* sw = (const fx1_word_t*)(const void*)s;
        for (; n >= 16u; n -= 16u, dw += 4, sw += 4) {
            const uint32_t w0 = sw[0], w1 = sw[1], w2 = sw[2], w3 = sw[3];
            dw[0] = w0;
            dw[1] = w1;
            dw[2] = w2;
            dw[3] = w3;
        }
        for (; n >= 4u; n -= 4u) *dw++ = *sw++;
        d = (unsigned char*)dw;
        s = (const unsigned char*)sw;
    } else if (n >= 16u) {
        while (((uintptr_t)d & 3u) != 0u) {
            *d++ = *s++;
            --n;
        }
        const unsigned right = 8u * ((uintptr_t)s & 3u); /* 8, 16 or 24 */
        const unsigned left = 32u - right;
        fx1_word_t* dw = (fx1_word_t*)(void*)d;
        const fx1_word_t* sw = (const fx1_word_t*)((uintptr_t)s & ~(uintptr_t)3u);
        uint32_t low = *sw++;
        s += n & ~(size_t)3u;
        for (; n >= 8u; n -= 8u, dw += 2, sw += 2) {
            const uint32_t w0 = sw[0], w1 = sw[1];
            dw[0] = (low >> right) | (w0 << left);
            dw[1] = (w0 >> right) | (w1 << left);
            low = w1;
        }
        if (n >= 4u) {
            *dw++ = (low >> right) | (*sw << left);
            n -= 4u;
        }
        d = (unsigned char*)dw;
    }
    while (n--) *d++ = *s++;
}

FX1_LIBC_LOOP void* memset(void* dst, int c, size_t n)
{
    unsigned char* d = dst;
    if (n >= 8u) {
        while (((uintptr_t)d & 3u) != 0u) {
            *d++ = (unsigned char)c;
            --n;
        }
        const uint32_t w = 0x01010101u * (unsigned char)c;
        fx1_word_t* dw = (fx1_word_t*)(void*)d;
        for (; n >= 4u; n -= 4u) *dw++ = w;
        d = (unsigned char*)dw;
    }
    while (n--) *d++ = (unsigned char)c;
    return dst;
}

void* memcpy(void* restrict dst, const void* restrict src, size_t n)
{
    copy_forward(dst, src, n);
    return dst;
}

FX1_LIBC_LOOP void* memmove(void* dst, const void* src, size_t n)
{
    unsigned char* d = dst;
    const unsigned char* s = src;
    if (d < s) {
        copy_forward(d, s, n);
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

int strncmp(const char* a, const char* b, size_t n)
{
    for (; n != 0u; ++a, ++b, --n) {
        if (*a != *b || *a == '\0') return (unsigned char)*a - (unsigned char)*b;
    }
    return 0;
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
