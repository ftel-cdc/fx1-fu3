/**
 * @file    neon_net_netif.c
 * @brief   lwIP Ethernet netif on neon_eth.
 * @details Runs in the tcpip thread or under the core lock (bare metal: in the main loop), the
 *          serialized owner neon_eth needs. TX copies the pbuf chain into one frame (neon_eth copies
 *          it again into its DMA slot); RX copies the borrowed frame into a PBUF_POOL buffer and
 *          queues it through tcpip_input (bare metal: into the manager's RX queue, drained after the
 *          driver pass), so a frame delivered while linkoutput reclaims the ring never reenters the
 *          stack.
 */

/*==================================================================================================
*                                          INCLUDE FILES
==================================================================================================*/
#include "neon_net_internal.h"
#include "lwip/etharp.h"
#include "lwip/inet_chksum.h"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/prot/tcp.h"
#include "lwip/snmp.h"
#include "lwip/stats.h"
#include "netif/ethernet.h"
#include <stddef.h>

/*==================================================================================================
*                                       DEFINES AND MACROS
==================================================================================================*/
#define NETIF_MTU_BYTES 1500U

/*==================================================================================================
*                                   PRIVATE FUNCTION PROTOTYPES
==================================================================================================*/
static err_t netif_link_output(struct netif *netif, struct pbuf *p);
#if defined(CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD)
static int netif_rx_checksum_ok(const uint8_t *frame, uint32_t size_bytes, uint32_t status);
#endif

/*==================================================================================================
*                                         GLOBAL FUNCTIONS
==================================================================================================*/
/** @copydoc neon_net_netif_init */
err_t neon_net_netif_init(struct netif *netif) {
    neon_net_handle_t *handle = (neon_net_handle_t *)netif->state;
    netif->name[0] = 'e';
    netif->name[1] = '0';
#if LWIP_NETIF_HOSTNAME
    netif->hostname = handle->config.hostname[0] != '\0' ? handle->config.hostname : NULL;
#endif
    netif->output = etharp_output;
    netif->linkoutput = netif_link_output;
    netif->mtu = (u16_t)NETIF_MTU_BYTES;
    netif->hwaddr_len = ETH_HWADDR_LEN;
    for (uint32_t i = 0U; i < ETH_HWADDR_LEN; ++i) {
        netif->hwaddr[i] = handle->config.eth.mac_address[i];
    }
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
#if defined(CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD)
    /* The MAC does the IPv4 header and TCP checksums both ways (see lwipopts.h). */
    NETIF_SET_CHECKSUM_CTRL(netif, NETIF_CHECKSUM_GEN_UDP | NETIF_CHECKSUM_GEN_ICMP | NETIF_CHECKSUM_CHECK_UDP |
                                       NETIF_CHECKSUM_CHECK_ICMP | NETIF_CHECKSUM_GEN_ICMP6 |
                                       NETIF_CHECKSUM_CHECK_ICMP6);
#endif
    MIB2_INIT_NETIF(netif, snmp_ifType_ethernet_csmacd, 100000000U);
    return ERR_OK;
}

/** @copydoc neon_net_netif_receive */
void neon_net_netif_receive(void *context, const uint8_t *frame, uint32_t size_bytes, uint32_t descriptor_status) {
    neon_net_handle_t *handle = (neon_net_handle_t *)context;
    if ((descriptor_status & NEON_ETH_RX_STATUS_ERROR_MASK) != 0U || size_bytes < SIZEOF_ETH_HDR) {
        /* Truncated or DMA error: the driver counted it; it is not a valid packet. */
        LINK_STATS_INC(link.drop);
        return;
    }
#if defined(CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD)
    if (!netif_rx_checksum_ok(frame, size_bytes, descriptor_status)) {
        ++handle->counters.rx_checksum_errors;
        LINK_STATS_INC(link.chkerr);
        return;
    }
#endif
    struct pbuf *p = pbuf_alloc(PBUF_RAW, (u16_t)(size_bytes + ETH_PAD_SIZE), PBUF_POOL);
    if (p == NULL) {
        ++handle->counters.rx_no_buffer;
        LINK_STATS_INC(link.memerr);
        return;
    }
    (void)pbuf_take_at(p, frame, (u16_t)size_bytes, ETH_PAD_SIZE);
    LINK_STATS_INC(link.recv);
#if NO_SYS
    if (handle->rx_count >= NET_RX_QUEUE_LENGTH) {
        ++handle->counters.rx_queue_full;
        LINK_STATS_INC(link.drop);
        pbuf_free(p);
        return;
    }
    handle->rx_queue[(handle->rx_head + handle->rx_count) % NET_RX_QUEUE_LENGTH] = p;
    ++handle->rx_count;
#else
    if (handle->netif.input(p, &handle->netif) != ERR_OK) {
        ++handle->counters.rx_queue_full;
        LINK_STATS_INC(link.drop);
        pbuf_free(p);
    }
#endif
}

#if NO_SYS
/** @copydoc neon_net_netif_input_queued */
void neon_net_netif_input_queued(neon_net_handle_t *handle) {
    /* Only the frames queued so far: lwIP may transmit, the service may queue more. */
    for (uint32_t n = handle->rx_count; n > 0U && handle->rx_count > 0U; --n) {
        struct pbuf *p = handle->rx_queue[handle->rx_head];
        handle->rx_queue[handle->rx_head] = NULL;
        handle->rx_head = (handle->rx_head + 1U) % NET_RX_QUEUE_LENGTH;
        --handle->rx_count;
        if (handle->netif.input(p, &handle->netif) != ERR_OK) {
            LINK_STATS_INC(link.drop);
            pbuf_free(p);
        }
    }
}

/** @copydoc neon_net_netif_flush_queued */
void neon_net_netif_flush_queued(neon_net_handle_t *handle) {
    while (handle->rx_count > 0U) {
        pbuf_free(handle->rx_queue[handle->rx_head]);
        handle->rx_queue[handle->rx_head] = NULL;
        handle->rx_head = (handle->rx_head + 1U) % NET_RX_QUEUE_LENGTH;
        --handle->rx_count;
    }
    handle->rx_head = 0U;
}
#endif

/*==================================================================================================
*                                        PRIVATE FUNCTIONS
==================================================================================================*/
static err_t netif_link_output(struct netif *netif, struct pbuf *p) {
    neon_net_handle_t *handle = (neon_net_handle_t *)netif->state;
    LWIP_ASSERT_CORE_LOCKED();
    if ((uint32_t)p->tot_len <= ETH_PAD_SIZE || (uint32_t)p->tot_len - ETH_PAD_SIZE > NEON_ETH_FRAME_MAX_BYTES) {
        ++handle->counters.tx_errors;
        LINK_STATS_INC(link.err);
        return ERR_IF;
    }
    const uint32_t size_bytes = (uint32_t)p->tot_len - ETH_PAD_SIZE;
    /* The pbuf chain goes straight into the DMA buffer, piece by piece (no staging copy); a chain
     * longer than the driver takes is gathered into tx_frame first. */
    neon_eth_segment_t segments[NEON_ETH_TX_SEGMENTS_MAX];
    uint32_t count = 0U;
    uint32_t skip = ETH_PAD_SIZE;
    for (const struct pbuf *q = p; q != NULL && count <= NEON_ETH_TX_SEGMENTS_MAX; q = q->next) {
        const uint8_t *data = (const uint8_t *)q->payload;
        uint32_t length = q->len;
        const uint32_t pad = skip < length ? skip : length;
        data += pad;
        length -= pad;
        skip -= pad;
        if (length == 0U) {
            continue;
        }
        if (count < NEON_ETH_TX_SEGMENTS_MAX) {
            segments[count].data = data;
            segments[count].size_bytes = length;
        }
        ++count;
    }
    if (count > NEON_ETH_TX_SEGMENTS_MAX) {
        (void)pbuf_copy_partial(p, handle->tx_frame, (u16_t)size_bytes, ETH_PAD_SIZE);
        segments[0].data = handle->tx_frame;
        segments[0].size_bytes = size_bytes;
        count = 1U;
    }
    neon_status_t status = neon_eth_transmit_segments(handle->eth, segments, count);
    if (status == NEON_BUSY) {
        /* Ring full: reclaim written-back descriptors, then try once more. */
        neon_net_service(handle);
        status = neon_eth_transmit_segments(handle->eth, segments, count);
    }
    if (status != NEON_OK) {
        if (status == NEON_BUSY) {
            ++handle->counters.tx_ring_full;
        } else {
            ++handle->counters.tx_errors;
        }
        LINK_STATS_INC(link.drop);
        return status == NEON_BUSY ? ERR_MEM : ERR_IF;
    }
    LINK_STATS_INC(link.xmit);
    return ERR_OK;
}

#if defined(CONFIG_NEON_MDF_NET_CHECKSUM_OFFLOAD)
/* One's-complement sum of big-endian 16-bit words (an odd last byte is the high half). */
static uint32_t netif_sum16(uint32_t sum, const uint8_t *data, uint32_t size_bytes) {
    uint32_t i = 0U;
    for (; i + 1U < size_bytes; i += 2U) {
        sum += ((uint32_t)data[i] << 8) | data[i + 1U];
    }
    if (i < size_bytes) {
        sum += (uint32_t)data[i] << 8;
    }
    return sum;
}

static uint32_t netif_fold16(uint32_t sum) {
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return sum;
}

/* lwIP no longer checks the IPv4 header and TCP checksums (offload): take the MAC's verdict from
 * DES0, and check in software what the MAC could not (MAS 6.8: the frame is shorter than its IPv4
 * Total Length, or malformed). Anything that is not IPv4, or not valid enough to verify, goes on to
 * lwIP, which drops what it cannot parse. Returns 0 to drop the frame. */
static int netif_rx_checksum_ok(const uint8_t *frame, uint32_t size_bytes, uint32_t status) {
    if (size_bytes < SIZEOF_ETH_HDR + IP_HLEN || frame[12] != 0x08U || frame[13] != 0x00U) {
        return 1;
    }
    const uint8_t *ip = frame + SIZEOF_ETH_HDR;
    const uint32_t header_bytes = (uint32_t)(ip[0] & 0x0FU) * 4U;
    if ((ip[0] >> 4) != 4U || header_bytes < IP_HLEN || SIZEOF_ETH_HDR + header_bytes > size_bytes) {
        return 1;
    }
    if ((status & NEON_ETH_RX_STATUS_IPV4_CHECKED) != 0U) {
        if ((status & NEON_ETH_RX_STATUS_IPV4_ERROR) != 0U) {
            return 0;
        }
    } else if (netif_fold16(netif_sum16(0U, ip, header_bytes)) != 0xFFFFU) {
        return 0;
    }
    if (ip[9] != IP_PROTO_TCP) {
        return 1; /* UDP, ICMP: lwIP checks them */
    }
    if ((status & NEON_ETH_RX_STATUS_L4_CHECKED) != 0U) {
        return (status & NEON_ETH_RX_STATUS_L4_ERROR) == 0U;
    }
    const uint32_t total_bytes = ((uint32_t)ip[2] << 8) | ip[3];
    const uint32_t fragment = (((uint32_t)ip[6] << 8) | ip[7]) & 0x3FFFU; /* MF + fragment offset */
    if (fragment != 0U || total_bytes < header_bytes + TCP_HLEN || SIZEOF_ETH_HDR + total_bytes > size_bytes) {
        return 1; /* a fragment (reassembled unchecked) or a datagram lwIP drops */
    }
    /* Pseudo header (addresses, protocol, TCP length) + the TCP segment. */
    const uint32_t tcp_bytes = total_bytes - header_bytes;
    uint32_t sum = netif_sum16(0U, ip + 12, 8U) + IP_PROTO_TCP + tcp_bytes;
    sum = netif_sum16(sum, ip + header_bytes, tcp_bytes);
    return netif_fold16(sum) == 0xFFFFU;
}
#endif
