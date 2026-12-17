/**
 * @file    neon_webrtc_libpeer_port.h
 * @brief   Platform header force-included (-include) into every libpeer source of neon_webrtc.
 * @details libpeer is built with CONFIG_USE_LWIP (its ESP32 path) on neon_net's lwIP + FreeRTOS. This header
 *          supplies what that path expects and the FX1 image lacks, without patching libpeer:
 *            - BSD socket names for lwIP's lwip_* API (neon_net builds lwIP with LWIP_COMPAT_SOCKETS 0);
 *            - IPv6 socket types when lwIP is IPv4-only (libpeer declares them unconditionally; with
 *              CONFIG_IPV6 0 it never opens an IPv6 socket, and AF_INET6 = 10 makes lwIP refuse one);
 *            - C library functions the FX1 image does not link (neon_webrtc_libpeer_port.c).
 */
#ifndef NEON_WEBRTC_LIBPEER_PORT_H
#define NEON_WEBRTC_LIBPEER_PORT_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>
#include <sys/select.h>

#include "lwip/opt.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"

#if !LWIP_IPV6
/* lwip/inet.h always declares struct in6_addr and in6addr_any (defined in neon_webrtc_libpeer_port.c here). */
struct sockaddr_in6 {
    uint8_t sin6_len;
    sa_family_t sin6_family;
    in_port_t sin6_port;
    uint32_t sin6_flowinfo;
    struct in6_addr sin6_addr;
    uint32_t sin6_scope_id;
};
#undef AF_INET6
#define AF_INET6 10
#ifndef INET6_ADDRSTRLEN
#define INET6_ADDRSTRLEN 46
#endif
#endif

#if !LWIP_IGMP
/* Multicast (libpeer's mDNS only, not built): lwIP without IGMP refuses these options at run time. */
struct ip_mreq {
    struct in_addr imr_multiaddr;
    struct in_addr imr_interface;
};
#ifndef IP_ADD_MEMBERSHIP
#define IP_ADD_MEMBERSHIP 3
#endif
#endif
#ifndef IP_MULTICAST_IF
#define IP_MULTICAST_IF 6
#endif

/* libpeer's rtp.h takes the byte order from __BYTE_ORDER (glibc style): RV32 is little-endian. */
#ifndef __BYTE_ORDER
#define __BYTE_ORDER 1234
#endif

#define socket(domain, type, protocol) lwip_socket(domain, type, protocol)
#define bind(s, name, namelen) lwip_bind(s, name, namelen)
/* sendto() is timed (neon_webrtc_stats_t udp_sends/udp_send_us) and, with neon_webrtc_port_set_raw(), sends IPv4
 * datagrams straight to the Ethernet driver (prebuilt header) instead of lwIP's UDP/IP output. */
struct neon_net_handle_s;
int neon_webrtc_port_sendto(int s, const void *data, size_t size, int flags, const struct sockaddr *to, socklen_t tolen);
void neon_webrtc_port_send_time(uint32_t *sends, uint64_t *ticks);
void neon_webrtc_port_set_raw(struct neon_net_handle_s *net);
void neon_webrtc_port_raw_counts(uint32_t *raw, uint32_t *fallbacks);
#define sendto(s, data, size, flags, to, tolen) neon_webrtc_port_sendto(s, data, size, flags, to, tolen)
#define recvfrom(s, mem, len, flags, from, fromlen) lwip_recvfrom(s, mem, len, flags, from, fromlen)
#define setsockopt(s, level, optname, optval, optlen) lwip_setsockopt(s, level, optname, optval, optlen)
#define getsockname(s, name, namelen) lwip_getsockname(s, name, namelen)
#define select(maxfdp1, readset, writeset, exceptset, timeout) lwip_select(maxfdp1, readset, writeset, exceptset, timeout)
int neon_webrtc_port_close(int s);
#define close(s) neon_webrtc_port_close(s)
#define connect(s, name, namelen) lwip_connect(s, name, namelen)
#define send(s, data, size, flags) lwip_send(s, data, size, flags)
#define recv(s, mem, len, flags) lwip_recv(s, mem, len, flags)
#define inet_pton(af, src, dst) lwip_inet_pton(af, src, dst)
#define inet_ntop(af, src, dst, size) lwip_inet_ntop(af, src, dst, size)
#if LWIP_DNS
#define getaddrinfo(nodename, servname, hints, res) lwip_getaddrinfo(nodename, servname, hints, res)
#define freeaddrinfo(ai) lwip_freeaddrinfo(ai)
#else
/* lwIP without DNS (an application that left CONFIG_NEON_MDF_NET_DNS out): names never resolve. libpeer only
 * resolves names in ICE candidates and STUN/TURN URLs; a WHIP server on the LAN gives IPv4 host candidates. */
struct addrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    struct sockaddr *ai_addr;
    char *ai_canonname;
    struct addrinfo *ai_next;
};
#ifndef EAI_FAIL
#define EAI_FAIL 202
#endif
#define getaddrinfo(nodename, servname, hints, res)                                                                    \
    ((void)(nodename), (void)(servname), (void)(hints), *(res) = NULL, EAI_FAIL)
#define freeaddrinfo(ai) ((void)(ai))
#endif

/* The C library functions libpeer calls and the FX1 image does not link (malloc, vsnprintf, sscanf, strtoul,
 * strcat, rand, usleep, ...) are implemented in neon_webrtc_libpeer_port.c with the newlib prototypes; the log
 * sink peer_log() (LOG_REDIRECT=1) too. */

#endif /* NEON_WEBRTC_LIBPEER_PORT_H */
