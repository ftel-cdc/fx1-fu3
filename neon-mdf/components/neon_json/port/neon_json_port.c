/**
 * @file    neon_json_port.c
 * @brief   The C library functions cJSON.c calls, for the FX1 image (no C library linked): heap on FreeRTOS, a
 *          number formatter/parser, tolower, strcpy.
 * @details Heap: every block carries its size in an 8-byte header so that realloc works without knowing the
 *          allocator's internals (FreeRTOS heap; the host test uses the C library heap, NEON_JSON_PORT_HOST).
 *          Numbers: cJSON prints integers with "%d" and other numbers with "%1.15g" / "%1.17g" (checked back with
 *          sscanf "%lg"), parses with strtod. The formatter here handles exactly the conversions cJSON uses
 *          (%d %i %u %s %c %x %X with flags/width, %g with a precision); %g is decimal with up to 17 significant
 *          digits, not correctly rounded in the last digit (JSON on this target carries integers).
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(NEON_JSON_PORT_HOST)
#include <stdlib.h>
#else
#include "FreeRTOS.h"
#endif

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define PORT_HEADER_BYTES 8U /* keeps the 8-byte alignment of the allocator */
#define PORT_DIGITS_MAX 17
#define PORT_EXP_LIMIT 400

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
void *neon_json_port_malloc(size_t size);
void neon_json_port_free(void *pointer);
void *neon_json_port_realloc(void *pointer, size_t size);
int neon_json_port_sprintf(char *buffer, const char *format, ...);
int neon_json_port_sscanf(const char *text, const char *format, ...);
double neon_json_port_strtod(const char *text, char **end);
int neon_json_port_tolower(int c);
char *neon_json_port_strcpy(char *destination, const char *source);
static void *port_raw_alloc(size_t size);
static void port_raw_free(void *pointer);
static char *port_put_unsigned(char *out, unsigned long value, unsigned base, int upper, int width, char pad);
static char *port_put_double(char *out, double value, int precision);

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
void *neon_json_port_malloc(size_t size) {
    if (size > (size_t)-1 - PORT_HEADER_BYTES) {
        return NULL;
    }
    uint8_t *block = port_raw_alloc(size + PORT_HEADER_BYTES);
    if (block == NULL) {
        return NULL;
    }
    memcpy(block, &size, sizeof(size));
    return block + PORT_HEADER_BYTES;
}

void neon_json_port_free(void *pointer) {
    if (pointer != NULL) {
        port_raw_free((uint8_t *)pointer - PORT_HEADER_BYTES);
    }
}

void *neon_json_port_realloc(void *pointer, size_t size) {
    if (pointer == NULL) {
        return neon_json_port_malloc(size);
    }
    if (size == 0U) {
        neon_json_port_free(pointer);
        return NULL;
    }
    size_t old_size;
    memcpy(&old_size, (uint8_t *)pointer - PORT_HEADER_BYTES, sizeof(old_size));
    void *grown = neon_json_port_malloc(size);
    if (grown != NULL) {
        memcpy(grown, pointer, old_size < size ? old_size : size);
        neon_json_port_free(pointer);
    }
    return grown;
}

int neon_json_port_sprintf(char *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *out = buffer;
    for (const char *f = format; *f != '\0'; ++f) {
        if (*f != '%') {
            *out++ = *f;
            continue;
        }
        ++f;
        char pad = ' ';
        if (*f == '0') {
            pad = '0';
            ++f;
        }
        int width = 0;
        while (*f >= '0' && *f <= '9') {
            width = width * 10 + (*f - '0');
            ++f;
        }
        int precision = -1;
        if (*f == '.') {
            ++f;
            precision = 0;
            while (*f >= '0' && *f <= '9') {
                precision = precision * 10 + (*f - '0');
                ++f;
            }
        }
        int is_long = 0;
        while (*f == 'l') {
            is_long = 1;
            ++f;
        }
        switch (*f) {
            case 'd':
            case 'i': {
                const long value = is_long ? va_arg(args, long) : (long)va_arg(args, int);
                unsigned long magnitude = (unsigned long)value;
                if (value < 0) {
                    *out++ = '-';
                    magnitude = 0UL - (unsigned long)value;
                }
                out = port_put_unsigned(out, magnitude, 10U, 0, width, pad);
                break;
            }
            case 'u':
            case 'x':
            case 'X': {
                const unsigned long value =
                    is_long ? va_arg(args, unsigned long) : (unsigned long)va_arg(args, unsigned int);
                out = port_put_unsigned(out, value, *f == 'u' ? 10U : 16U, *f == 'X', width, pad);
                break;
            }
            case 's': {
                const char *text = va_arg(args, const char *);
                while (text != NULL && *text != '\0') {
                    *out++ = *text++;
                }
                break;
            }
            case 'c':
                *out++ = (char)va_arg(args, int);
                break;
            case 'g':
            case 'G':
            case 'f':
                out = port_put_double(out, va_arg(args, double), precision < 1 ? 6 : precision);
                break;
            case '%':
                *out++ = '%';
                break;
            default: /* unsupported conversion: stop */
                va_end(args);
                *out = '\0';
                return -1;
        }
        if (*f == '\0') {
            break;
        }
    }
    va_end(args);
    *out = '\0';
    return (int)(out - buffer);
}

int neon_json_port_sscanf(const char *text, const char *format, ...) {
    /* cJSON only reads a printed number back: "%lg". */
    if (strcmp(format, "%lg") != 0 && strcmp(format, "%lf") != 0) {
        return 0;
    }
    char *end = NULL;
    const double value = neon_json_port_strtod(text, &end);
    if (end == text) {
        return 0;
    }
    va_list args;
    va_start(args, format);
    *va_arg(args, double *) = value;
    va_end(args);
    return 1;
}

double neon_json_port_strtod(const char *text, char **end) {
    const char *p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    int negative = 0;
    if (*p == '-' || *p == '+') {
        negative = *p == '-';
        ++p;
    }
    uint64_t mantissa = 0U;
    int digits = 0;
    int exponent = 0;
    int any = 0;
    while (*p >= '0' && *p <= '9') {
        any = 1;
        if (digits < 19) {
            mantissa = mantissa * 10U + (uint64_t)(*p - '0');
            if (mantissa != 0U) {
                ++digits;
            }
        } else {
            ++exponent; /* digit beyond the 19 kept */
        }
        ++p;
    }
    if (*p == '.') {
        ++p;
        while (*p >= '0' && *p <= '9') {
            any = 1;
            if (digits < 19) {
                mantissa = mantissa * 10U + (uint64_t)(*p - '0');
                if (mantissa != 0U) {
                    ++digits;
                }
                --exponent;
            }
            ++p;
        }
    }
    if (!any) {
        if (end != NULL) {
            *end = (char *)text;
        }
        return 0.0;
    }
    if (*p == 'e' || *p == 'E') {
        const char *e = p + 1;
        int exp_negative = 0;
        if (*e == '-' || *e == '+') {
            exp_negative = *e == '-';
            ++e;
        }
        if (*e >= '0' && *e <= '9') {
            int value = 0;
            while (*e >= '0' && *e <= '9') {
                if (value < PORT_EXP_LIMIT) {
                    value = value * 10 + (*e - '0');
                }
                ++e;
            }
            exponent += exp_negative ? -value : value;
            p = e;
        }
    }
    double result = (double)mantissa;
    if (exponent > PORT_EXP_LIMIT) {
        exponent = PORT_EXP_LIMIT;
    } else if (exponent < -PORT_EXP_LIMIT) {
        exponent = -PORT_EXP_LIMIT;
    }
    for (; exponent > 0 && result != 0.0; --exponent) {
        result *= 10.0;
    }
    for (; exponent < 0 && result != 0.0; ++exponent) {
        result /= 10.0;
    }
    if (end != NULL) {
        *end = (char *)p;
    }
    return negative ? -result : result;
}

int neon_json_port_tolower(int c) {
    return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

char *neon_json_port_strcpy(char *destination, const char *source) {
    char *out = destination;
    while ((*out++ = *source++) != '\0') {
    }
    return destination;
}

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static void *port_raw_alloc(size_t size) {
#if defined(NEON_JSON_PORT_HOST)
    return malloc(size);
#else
    return pvPortMalloc(size);
#endif
}

static void port_raw_free(void *pointer) {
#if defined(NEON_JSON_PORT_HOST)
    free(pointer);
#else
    vPortFree(pointer);
#endif
}

static char *port_put_unsigned(char *out, unsigned long value, unsigned base, int upper, int width, char pad) {
    char digits[24];
    int count = 0;
    do {
        const unsigned digit = (unsigned)(value % base);
        digits[count++] = (char)(digit < 10U ? '0' + digit : (upper ? 'A' : 'a') + digit - 10U);
        value /= base;
    } while (value != 0UL && count < (int)sizeof(digits));
    for (int i = count; i < width; ++i) {
        *out++ = pad;
    }
    while (count > 0) {
        *out++ = digits[--count];
    }
    return out;
}

/* %g: precision significant digits (at most PORT_DIGITS_MAX), trailing zeros dropped, exponent form outside
 * 1e-4 .. 1e(precision). */
static char *port_put_double(char *out, double value, int precision) {
    if (value != value) {
        memcpy(out, "nan", 3U);
        return out + 3;
    }
    if (value < 0.0) {
        *out++ = '-';
        value = -value;
    }
    if (value > 1.7976931348623157e308) {
        memcpy(out, "inf", 3U);
        return out + 3;
    }
    if (value == 0.0) {
        *out++ = '0';
        return out;
    }
    if (precision > PORT_DIGITS_MAX) {
        precision = PORT_DIGITS_MAX;
    }
    int exponent = 0;
    while (value >= 10.0) {
        value /= 10.0;
        ++exponent;
    }
    while (value < 1.0) {
        value *= 10.0;
        --exponent;
    }
    char digits[PORT_DIGITS_MAX + 1];
    for (int i = 0; i < precision; ++i) {
        int digit = (int)value;
        if (digit > 9) {
            digit = 9;
        }
        digits[i] = (char)('0' + digit);
        value = (value - (double)digit) * 10.0;
    }
    if (value >= 5.0) { /* round half up on the next digit */
        int i = precision - 1;
        while (i >= 0 && digits[i] == '9') {
            digits[i--] = '0';
        }
        if (i >= 0) {
            ++digits[i];
        } else {
            memmove(&digits[1], &digits[0], (size_t)precision - 1U);
            digits[0] = '1';
            ++exponent;
        }
    }
    int used = precision;
    while (used > 1 && digits[used - 1] == '0') {
        --used;
    }
    if (exponent < -4 || exponent >= precision) {
        *out++ = digits[0];
        if (used > 1) {
            *out++ = '.';
            for (int i = 1; i < used; ++i) {
                *out++ = digits[i];
            }
        }
        *out++ = 'e';
        *out++ = exponent < 0 ? '-' : '+';
        const unsigned magnitude = (unsigned)(exponent < 0 ? -exponent : exponent);
        out = port_put_unsigned(out, magnitude, 10U, 0, 2, '0');
    } else if (exponent < 0) {
        *out++ = '0';
        *out++ = '.';
        for (int i = -1; i > exponent; --i) {
            *out++ = '0';
        }
        for (int i = 0; i < used; ++i) {
            *out++ = digits[i];
        }
    } else {
        for (int i = 0; i <= exponent; ++i) {
            *out++ = i < used ? digits[i] : '0';
        }
        if (used > exponent + 1) {
            *out++ = '.';
            for (int i = exponent + 1; i < used; ++i) {
                *out++ = digits[i];
            }
        }
    }
    return out;
}
