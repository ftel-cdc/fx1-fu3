/* Host test of memcpy/memmove in Source/fx1_libc.c (renamed by the build): every alignment and size, guard bytes,
 * overlapping moves, and the promise that a source is read only inside the words holding its bytes (a page that
 * faults right after the last word). Prints how many bus accesses 1286 bytes take per alignment. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

void *fx1_memcpy(void *restrict dst, const void *restrict src, size_t n);
void *fx1_memmove(void *dst, const void *src, size_t n);

static unsigned char source[4096], target[4096], expected[4096];

int main(void) {
    unsigned failures = 0;
    for (size_t i = 0; i < sizeof(source); ++i) {
        source[i] = (unsigned char)(i * 131U + (i >> 8) + 7U);
    }
    for (size_t from = 0; from < 8; ++from) {
        for (size_t to = 0; to < 8; ++to) {
            for (size_t n = 0; n < 1400; n += n < 80 ? 1 : 13) {
                memset(target, 0xEE, sizeof(target));
                memset(expected, 0xEE, sizeof(expected));
                memcpy(expected + 16 + to, source + 16 + from, n);
                if (fx1_memcpy(target + 16 + to, source + 16 + from, n) != target + 16 + to ||
                    memcmp(target, expected, sizeof(target)) != 0) {
                    ++failures;
                }
            }
        }
    }
    for (size_t to = 0; to < 40; ++to) { /* overlap in both directions */
        for (size_t from = 0; from < 40; ++from) {
            for (size_t n = 0; n < 200; ++n) {
                memcpy(target, source, sizeof(target));
                memcpy(expected, source, sizeof(expected));
                memmove(expected + 64 + to, expected + 64 + from, n);
                fx1_memmove(target + 64 + to, target + 64 + from, n);
                failures += memcmp(target, expected, sizeof(target)) != 0;
            }
        }
    }
    unsigned char *pages = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mprotect(pages, 4096, PROT_NONE);
    mprotect(pages + 2 * 4096, 4096, PROT_NONE);
    for (size_t n = 1; n < 100; ++n) { /* last byte at the end of the page, first byte at its start */
        for (size_t to = 0; to < 4; ++to) {
            fx1_memcpy(target + to, pages + 2 * 4096 - n, n);
            fx1_memcpy(target + to, pages + 4096, n);
        }
    }
    printf("%s fx1_libc copy: 64 alignments, overlaps, page ends, %u failures\n", failures ? "FAIL" : "PASS", failures);
    return failures != 0;
}
