/**
 * @file    neon_webrtc_libpeer_port.c
 * @brief   C library and platform functions libpeer needs on FX1 (FreeRTOS + lwIP, no C library linked).
 * @details Heap: FreeRTOS. Formatting: the neon_net formatter. Time: fx1_mtime() (mcycle on the FPGA). Logs:
 *          libpeer's LOG_REDIRECT sink, one console line each. mDNS candidates are not resolved (stub).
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
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "lwip/tcpip.h"
#include "neon_net.h"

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

/* ---- UDP send: raw fast path, timed ------------------------------------------------------------------------ */
#define PORT_RAW_ETH_BYTES 14U
#define PORT_RAW_IP_BYTES 20U
#define PORT_RAW_UDP_BYTES 8U
#define PORT_RAW_HEADER_BYTES (PORT_RAW_ETH_BYTES + PORT_RAW_IP_BYTES + PORT_RAW_UDP_BYTES)
#define PORT_RAW_PAYLOAD_MAX (NEON_ETH_FRAME_MAX_BYTES - PORT_RAW_HEADER_BYTES)

static volatile uint32_t port_sends;
static volatile uint64_t port_send_ticks;
#define PORT_RAW_SOCKETS 4U /* one UDP socket per session */
static neon_net_handle_t *port_raw_net;
static int port_raw_fd[PORT_RAW_SOCKETS] = {-1, -1, -1, -1};
static uint16_t port_raw_source_port[PORT_RAW_SOCKETS]; /* network order */
static uint16_t port_raw_ip_id;
static volatile uint32_t port_raw_sends;
static volatile uint32_t port_raw_fallbacks;

static void port_put16(uint8_t *at, uint32_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}

/* One's complement sum of the 20-byte IPv4 header (checksum field 0); the MAC inserts the same value. */
static uint16_t port_ip_checksum(const uint8_t *ip) {
    uint32_t sum = 0U;
    for (uint32_t i = 0U; i < PORT_RAW_IP_BYTES; i += 2U) {
        sum += ((uint32_t)ip[i] << 8) | ip[i + 1U];
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/* Ethernet/IPv4/UDP header + the datagram to the driver under the lwIP core lock (the stack is the driver's
 * owner). Returns 1 when queued; 0 when lwIP has to send it (no route or next-hop MAC yet, ring full, other). */
static FX1_SEND_PATH int port_raw_send(int s, const void *data, size_t size, const struct sockaddr *to, socklen_t tolen) {
    if (port_raw_net == NULL || to == NULL || tolen < (socklen_t)sizeof(struct sockaddr_in) ||
        to->sa_family != AF_INET || size > PORT_RAW_PAYLOAD_MAX) {
        return 0;
    }
    /* Source port of this socket: cached per socket (sessions come and go; a closed descriptor may be reused by
     * the next session's socket, whose port is then looked up again). */
    uint16_t source_port = 0U;
    taskENTER_CRITICAL();
    for (uint32_t i = 0U; i < PORT_RAW_SOCKETS; ++i) {
        if (port_raw_fd[i] == s) {
            source_port = port_raw_source_port[i];
            break;
        }
    }
    taskEXIT_CRITICAL();
    if (source_port == 0U) {
        struct sockaddr_in local;
        socklen_t length = sizeof(local);
        if (lwip_getsockname(s, (struct sockaddr *)&local, &length) != 0 || local.sin_family != AF_INET ||
            local.sin_port == 0U) {
            return 0;
        }
        source_port = local.sin_port;
        static uint32_t next_slot;
        taskENTER_CRITICAL();
        const uint32_t slot = next_slot++ % PORT_RAW_SOCKETS;
        port_raw_fd[slot] = s;
        port_raw_source_port[slot] = source_port;
        taskEXIT_CRITICAL();
    }
    const struct sockaddr_in *peer = (const struct sockaddr_in *)to;
    uint32_t header_words[(PORT_RAW_HEADER_BYTES + 3U) / 4U];
    uint8_t *header = (uint8_t *)header_words;
    int queued = 0;
    LOCK_TCPIP_CORE();
    struct netif *netif = neon_net_get_netif(port_raw_net);
    neon_eth_handle_t *eth = neon_net_get_eth(port_raw_net);
    if (netif != NULL && eth != NULL && netif_is_up(netif) && netif_is_link_up(netif) &&
        !ip4_addr_isany_val(*netif_ip4_addr(netif))) {
        ip4_addr_t destination;
        ip4_addr_set_u32(&destination, peer->sin_addr.s_addr);
        ip4_addr_t hop = destination;
        if (!ip4_addr_net_eq(&destination, netif_ip4_addr(netif), netif_ip4_netmask(netif))) {
            hop = *netif_ip4_gw(netif);
        }
        struct eth_addr *mac = NULL;
        const ip4_addr_t *found = NULL;
        if (etharp_find_addr(netif, &hop, &mac, &found) >= 0 && mac != NULL) {
            const uint32_t udp_bytes = PORT_RAW_UDP_BYTES + (uint32_t)size;
            const uint32_t source = ip4_addr_get_u32(netif_ip4_addr(netif)); /* network order */
            memcpy(header, mac->addr, 6U);
            memcpy(header + 6, netif->hwaddr, 6U);
            port_put16(header + 12, 0x0800U);
            uint8_t *ip = header + PORT_RAW_ETH_BYTES;
            ip[0] = 0x45U; /* IPv4, no options */
            ip[1] = 0U;
            port_put16(ip + 2, PORT_RAW_IP_BYTES + udp_bytes);
            port_put16(ip + 4, port_raw_ip_id++);
            port_put16(ip + 6, 0x4000U); /* DF */
            ip[8] = 64U;                 /* TTL */
            ip[9] = 17U;                 /* UDP */
            port_put16(ip + 10, 0U);
            memcpy(ip + 12, &source, 4U);
            memcpy(ip + 16, &peer->sin_addr.s_addr, 4U);
            port_put16(ip + 10, port_ip_checksum(ip));
            uint8_t *udp = ip + PORT_RAW_IP_BYTES;
            memcpy(udp, &source_port, 2U);
            memcpy(udp + 2, &peer->sin_port, 2U);
            port_put16(udp + 4, udp_bytes);
            port_put16(udp + 6, 0U); /* no checksum (IPv4) */
            const neon_eth_segment_t pieces[2] = {{header, PORT_RAW_HEADER_BYTES}, {(const uint8_t *)data, (uint32_t)size}};
            queued = neon_eth_transmit_segments(eth, pieces, size != 0U ? 2U : 1U) == NEON_OK;
        }
    }
    UNLOCK_TCPIP_CORE();
    return queued;
}

FX1_SEND_PATH int neon_webrtc_port_sendto(int s, const void *data, size_t size, int flags, const struct sockaddr *to,
                                           socklen_t tolen) {
    const uint64_t start = fx1_mtime();
    int ret;
    if (port_raw_send(s, data, size, to, tolen)) {
        ret = (int)size;
        ++port_raw_sends;
    } else {
        ret = lwip_sendto(s, data, size, flags, to, tolen);
        if (port_raw_net != NULL) {
            ++port_raw_fallbacks;
        }
    }
    port_send_ticks += fx1_mtime() - start;
    ++port_sends;
    return ret;
}

void neon_webrtc_port_set_raw(struct neon_net_handle_s *net) {
    port_raw_net = net;
    for (uint32_t i = 0U; i < PORT_RAW_SOCKETS; ++i) {
        port_raw_fd[i] = -1;
    }
}

/* A socket is closed: forget its cached port (libpeer closes through close(), mapped here). */
int neon_webrtc_port_close(int s) {
    taskENTER_CRITICAL();
    for (uint32_t i = 0U; i < PORT_RAW_SOCKETS; ++i) {
        if (port_raw_fd[i] == s) {
            port_raw_fd[i] = -1;
        }
    }
    taskEXIT_CRITICAL();
    return lwip_close(s);
}

void neon_webrtc_port_raw_counts(uint32_t *raw, uint32_t *fallbacks) {
    *raw = port_raw_sends;
    *fallbacks = port_raw_fallbacks;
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

/* ---- no mDNS candidates --------------------------------------------------------------------------------- */
int mdns_resolve_addr(const char *hostname, Address *addr) {
    (void)hostname, (void)addr;
    return 0; /* not resolved: the .local candidate is skipped */
}
