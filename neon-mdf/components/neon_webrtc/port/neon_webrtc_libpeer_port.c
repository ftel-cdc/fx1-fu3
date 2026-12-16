/**
 * @file    neon_webrtc_libpeer_port.c
 * @brief   C library and platform functions libpeer needs on FX1 (FreeRTOS + lwIP, no C library linked).
 * @details Heap: FreeRTOS. Formatting: the neon_net formatter. Time: fx1_mtime() (mcycle on the FPGA). Logs:
 *          libpeer's LOG_REDIRECT sink, one console line each. Data channels are not built (no SCTP) and
 *          mDNS candidates are not resolved: small stubs keep libpeer's references satisfied.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "sdkconfig.h"
#include "FreeRTOS.h"
#include "task.h"
#include "fx1_fw.h"
#include "arch/cc.h" /* neon_net formatter and random numbers */

void neon_net_port_seed(const uint8_t *bytes, uint32_t size_bytes);

#include "address.h"
#include "sctp.h"

#if !LWIP_IPV6
const struct in6_addr in6addr_any = {{{0U, 0U, 0U, 0U}}};
#endif

/* ---- heap ------------------------------------------------------------------------------------------------ */
void *malloc(size_t size) {
    return pvPortMalloc(size != 0U ? size : 1U);
}

void *calloc(size_t count, size_t size) {
    if (count != 0U && size > (size_t)-1 / count) {
        return NULL;
    }
    void *pointer = malloc(count * size);
    if (pointer != NULL) {
        memset(pointer, 0, count * size);
    }
    return pointer;
}

void free(void *pointer) {
    vPortFree(pointer);
}

/* ---- formatting and strings ------------------------------------------------------------------------------ */
int vsnprintf(char *buffer, size_t size, const char *format, va_list args) {
    return neon_net_port_vsnprintf(buffer, size, format, args);
}

#if !defined(CONFIG_NEON_MDF_NET_HTTPC) /* neon_net provides snprintf() together with its HTTP client */
int snprintf(char *buffer, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int length = neon_net_port_vsnprintf(buffer, size, format, args);
    va_end(args);
    return length;
}
#endif

/* Console printf (libpeer prints the gathered candidates). */
int printf(const char *format, ...) {
    char line[160];
    va_list args;
    va_start(args, format);
    const int length = neon_net_port_vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    fx1_puts(line);
    return length;
}

char *strerror(int error) {
    (void)error;
    return (char *)"socket error";
}

int sprintf(char *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    const int length = neon_net_port_vsnprintf(buffer, 4096U, format, args);
    va_end(args);
    return length;
}

char *strcat(char *destination, const char *source) {
    strcpy(destination + strlen(destination), source);
    return destination;
}

char *strcpy(char *destination, const char *source) {
    char *out = destination;
    while ((*out++ = *source++) != '\0') {
    }
    return destination;
}

char *strncpy(char *destination, const char *source, size_t count) {
    size_t i = 0U;
    for (; i < count && source[i] != '\0'; ++i) {
        destination[i] = source[i];
    }
    for (; i < count; ++i) {
        destination[i] = '\0';
    }
    return destination;
}

char *strrchr(const char *text, int c) {
    const char *last = NULL;
    do {
        if (*text == (char)c) {
            last = text;
        }
    } while (*text++ != '\0');
    return (char *)last;
}

static int port_digit(char c, int base) {
    int value = -1;
    if (c >= '0' && c <= '9') {
        value = c - '0';
    } else if (c >= 'a' && c <= 'z') {
        value = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'Z') {
        value = c - 'A' + 10;
    }
    return value < base ? value : -1;
}

unsigned long strtoul(const char *text, char **end, int base) {
    const char *p = text;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        ++p;
    }
    if (*p == '+') {
        ++p;
    }
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        base = 16;
    } else if (base == 0) {
        base = p[0] == '0' ? 8 : 10;
    }
    unsigned long value = 0UL;
    const char *start = p;
    int digit;
    while ((digit = port_digit(*p, base)) >= 0) {
        value = value * (unsigned long)base + (unsigned long)digit;
        ++p;
    }
    if (end != NULL) {
        *end = (char *)(p != start ? p : text);
    }
    return value;
}

/* Minimal sscanf: whitespace, literal characters, %s (with width), %d, %u, %ld, %lu, %x (with width). The only
 * caller is libpeer's ICE candidate parser. */
int sscanf(const char *text, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int assigned = 0;
    const char *in = text;
    for (const char *f = format; *f != '\0'; ++f) {
        if (*f == ' ' || *f == '\t' || *f == '\r' || *f == '\n') {
            while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') {
                ++in;
            }
            continue;
        }
        if (*f != '%') {
            if (*in != *f) {
                break;
            }
            ++in;
            continue;
        }
        ++f;
        unsigned width = 0U;
        while (*f >= '0' && *f <= '9') {
            width = width * 10U + (unsigned)(*f - '0');
            ++f;
        }
        int is_long = 0;
        if (*f == 'l') {
            is_long = 1;
            ++f;
        }
        while (*in == ' ' || *in == '\t') {
            ++in;
        }
        if (*in == '\0' || *in == '\r' || *in == '\n') {
            break;
        }
        if (*f == 's') {
            char *out = va_arg(args, char *);
            unsigned n = 0U;
            while (*in != '\0' && *in != ' ' && *in != '\t' && *in != '\r' && *in != '\n' &&
                   (width == 0U || n < width)) {
                out[n++] = *in++;
            }
            out[n] = '\0';
        } else if (*f == 'd' || *f == 'u' || *f == 'x') {
            const int base = *f == 'x' ? 16 : 10;
            int negative = 0;
            if (*f == 'd' && (*in == '-' || *in == '+')) {
                negative = *in == '-';
                ++in;
            }
            if (port_digit(*in, base) < 0) {
                break;
            }
            unsigned long value = 0UL;
            int digit;
            while ((digit = port_digit(*in, base)) >= 0) {
                value = value * (unsigned long)base + (unsigned long)digit;
                ++in;
            }
            if (*f == 'd') {
                const long signed_value = negative ? -(long)value : (long)value;
                if (is_long) {
                    *va_arg(args, long *) = signed_value;
                } else {
                    *va_arg(args, int *) = (int)signed_value;
                }
            } else if (is_long) {
                *va_arg(args, unsigned long *) = value;
            } else {
                *va_arg(args, unsigned *) = (unsigned)value;
            }
        } else {
            break; /* unsupported conversion */
        }
        ++assigned;
    }
    va_end(args);
    return assigned;
}

/* ---- random numbers and time ----------------------------------------------------------------------------- */
int rand(void) {
    return (int)(neon_net_port_rand() & 0x7FFFFFFFUL);
}

void srand(unsigned int seed) {
    uint8_t bytes[4] = {(uint8_t)seed, (uint8_t)(seed >> 8U), (uint8_t)(seed >> 16U), (uint8_t)(seed >> 24U)};
    neon_net_port_seed(bytes, sizeof(bytes));
}

int gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    if (tv != NULL) {
        const uint64_t us = fx1_mtime() / (FX1_MTIME_HZ / 1000000U);
        tv->tv_sec = (time_t)(us / 1000000U);
        tv->tv_usec = (suseconds_t)(us % 1000000U);
    }
    return 0;
}

time_t time(time_t *out) {
    const time_t now = (time_t)(fx1_mtime() / FX1_MTIME_HZ);
    if (out != NULL) {
        *out = now;
    }
    return now;
}

int usleep(useconds_t microseconds) {
    const TickType_t ticks = pdMS_TO_TICKS((microseconds + 999U) / 1000U);
    vTaskDelay(ticks != 0U ? ticks : 1U);
    return 0;
}

/* ---- timed UDP send ---------------------------------------------------------------------------------------- */
static volatile uint32_t port_sends;
static volatile uint64_t port_send_ticks;

int neon_webrtc_port_sendto(int s, const void *data, size_t size, int flags, const struct sockaddr *to, socklen_t tolen) {
    const uint64_t start = fx1_mtime();
    const int ret = lwip_sendto(s, data, size, flags, to, tolen);
    port_send_ticks += fx1_mtime() - start;
    ++port_sends;
    return ret;
}

void neon_webrtc_port_send_time(uint32_t *sends, uint64_t *ticks) {
    *sends = port_sends;
    *ticks = port_send_ticks;
}

/* ---- logging --------------------------------------------------------------------------------------------- */
void peer_log(char *level_tag, const char *file_name, int line_number, const char *fmt, ...) {
    char line[200];
    const char *base = strrchr(file_name, '/');
    int length = neon_net_port_snprintf(line, sizeof(line), "[libpeer] %s %s:%d ", level_tag,
                                        base != NULL ? base + 1 : file_name, line_number);
    if (length < 0 || (size_t)length >= sizeof(line)) {
        length = 0;
    }
    va_list args;
    va_start(args, fmt);
    (void)neon_net_port_vsnprintf(&line[length], sizeof(line) - (size_t)length, fmt, args);
    va_end(args);
    fx1_puts(line);
    fx1_puts("\r\n");
}

/* ---- no data channels (SCTP) and no mDNS candidates ------------------------------------------------------ */
int sctp_create_association(Sctp *sctp, DtlsSrtp *dtls_srtp) {
    (void)sctp, (void)dtls_srtp;
    return -1;
}

void sctp_destroy_association(Sctp *sctp) {
    (void)sctp;
}

int sctp_is_connected(Sctp *sctp) {
    (void)sctp;
    return 0;
}

void sctp_incoming_data(Sctp *sctp, char *buf, size_t len) {
    (void)sctp, (void)buf, (void)len;
}

int sctp_outgoing_data(Sctp *sctp, char *buf, size_t len, SctpDataPpid ppid, uint16_t sid) {
    (void)sctp, (void)buf, (void)len, (void)ppid, (void)sid;
    return -1;
}

void sctp_onmessage(Sctp *sctp, void (*onmessage)(char *msg, size_t len, void *userdata, uint16_t sid)) {
    (void)sctp, (void)onmessage;
}

void sctp_onopen(Sctp *sctp, void (*onopen)(void *userdata)) {
    (void)sctp, (void)onopen;
}

void sctp_onclose(Sctp *sctp, void (*onclose)(void *userdata)) {
    (void)sctp, (void)onclose;
}

int mdns_resolve_addr(const char *hostname, Address *addr) {
    (void)hostname, (void)addr;
    return 0; /* not resolved: the .local candidate is skipped */
}
