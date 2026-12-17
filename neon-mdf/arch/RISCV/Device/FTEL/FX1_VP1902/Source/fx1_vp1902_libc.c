/* libc_min.c -- the C library functions the executor and GCC builtins need (-nostdlib, no newlib). */
#include <stddef.h>
#include <stdint.h>

/* Word-accelerated fill (4x fewer uncached PL DDR4 stores when 32-bit aligned). */
void *memset(void *d, int c, size_t n) {
    uint8_t *p = (uint8_t *)d;
    const uint8_t b = (uint8_t)c;
    while (n && (((uintptr_t)p & 3u) != 0u)) { *p++ = b; --n; }
    if (n >= 4u) {
        const uint32_t w = (uint32_t)b * 0x01010101u;
        uint32_t *wp = (uint32_t *)(void *)p;
        while (n >= 4u) { *wp++ = w; n -= 4u; }
        p = (uint8_t *)(void *)wp;
    }
    while (n--) *p++ = b;
    return d;
}
/* Word-accelerated forward copy of non-overlapping ranges. */
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *p = (uint8_t *)d;
    const uint8_t *q = (const uint8_t *)s;
    if ((((uintptr_t)p ^ (uintptr_t)q) & 3u) == 0u) {
        while (n && (((uintptr_t)p & 3u) != 0u)) { *p++ = *q++; --n; }
        uint32_t *wp = (uint32_t *)(void *)p;
        const uint32_t *wq = (const uint32_t *)(const void *)q;
        while (n >= 4u) { *wp++ = *wq++; n -= 4u; }
        p = (uint8_t *)(void *)wp;
        q = (const uint8_t *)(const void *)wq;
    }
    while (n--) *p++ = *q++;
    return d;
}
/* Overlap-safe copy. */
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *p = (uint8_t *)d; const uint8_t *q = (const uint8_t *)s;
    if (p < q) while (n--) *p++ = *q++; else { p += n; q += n; while (n--) *--p = *--q; }
    return d;
}
/* Lexicographic compare. */
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)a, *q = (const uint8_t *)b;
    for (; n; --n, ++p, ++q) if (*p != *q) return *p - *q;
    return 0;
}
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n) {
    for (; n; --n, ++a, ++b) {
        if (*a != *b) return (unsigned char)*a - (unsigned char)*b;
        if (*a == '\0') return 0;
    }
    return 0;
}
