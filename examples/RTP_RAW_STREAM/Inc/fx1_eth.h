/*
 * fx1_eth.h - Ethernet layer of RTP_RAW_STREAM: the FTEL MAC (fx1-fu3 reference
 * driver eth_drv.c) on the VSC8531 RMII PHY and a minimal IPv4 stack (ARP,
 * ICMP echo, UDP). Copied from examples/NET_RTP (board-tested 2026-12-02); the
 * H.264 RTP sender is removed and fx1_eth_udp_send_ddr() is added.
 *
 * Bare metal, polled, single owner. Nothing here takes an interrupt.
 *
 * Memory: the MAC DMA reaches the DDR window only (camera_bringup
 * rtl/m_fpt_fx1_eth_subsystem.sv: DMA address = CPU physical address). Rings,
 * header buffers and receive buffers live in one DDR area (fx1_eth_up()).
 * A packet can be two descriptors: the headers built by the CPU, then payload
 * bytes read by the DMA straight from DDR (zero copy). That memory must stay
 * unchanged until fx1_eth_tx_done() says so.
 *
 * Board control (UDP port FX1_ETH_CTRL_PORT, big-endian fields), as NET_RTP:
 *   "FX1S" ver:u8 rsv:u8 port:u16   status request (the destination is locked
 *                                    in this example, so it does not change it)
 *   reply "FX1A" streaming:u8 rsv:u8 width:u16 height:u16 fps_milli:u32
 *         frames:u32 packets:u32 bytes:u32 dest_ip:u32 dest_port:u16
 */
#ifndef FX1_ETH_H
#define FX1_ETH_H

#include <stdint.h>

#include "eth_drv.h"

#define FX1_FPGA_ETH_CSR      0x08400000u
#define FX1_ETH_CPU_HZ        100000000u
#define FX1_ETH_PHY_ADDR      0u
#define FX1_ETH_PHY_ID        0x00070572u   /* VSC8531-02 (ID1, ID2) */
#define FX1_ETH_ID            0x45544801u   /* ETH_ID reset value */
#define FX1_ETH_BUF_STRIDE    1536u
/* ETH_DMA_AXI_CFG: arcache[7:4], awcache[3:0] = 0011 (modifiable). Must be set
 * before the DMA starts (fx1_eth_up): see fx1_eth.c. */
#define FX1_ETH_AXI_CACHE     0x33u
#define FX1_ETH_CTRL_PORT     5000u
#define FX1_ETH_SUB_TIMEOUT_S 10u

/* Bytes of DDR fx1_eth_up() uses for ring_len descriptors per direction. */
#define FX1_ETH_DMA_BYTES(n)  (2u * (((n) * 16u + 4095u) & ~4095u) + 2u * (n) * FX1_ETH_BUF_STRIDE)

/* Status codes (0 = OK). */
#define FX1_ETH_E_ID        0xdead0901u   /* ETH_ID is not the FTEL MAC */
#define FX1_ETH_E_MDIO      0xdead0902u   /* MDIO timeout / no PHY */
#define FX1_ETH_E_PHY_ID    0xdead0903u   /* PHY ID is not the VSC8531 */
#define FX1_ETH_E_PHY_RESET 0xdead0904u   /* soft reset did not clear */
#define FX1_ETH_E_PHY_MODE  0xdead0905u   /* reg23 MAC interface is not RMII after reset */
#define FX1_ETH_E_INIT      0xdead0906u   /* eth_init failed (see last_drv_err) */
#define FX1_ETH_E_NOT_UP    0xdead0907u
#define FX1_ETH_E_TX_FULL   0xdead0908u   /* transmit ring did not drain */
#define FX1_ETH_E_NO_DEST   0xdead0909u   /* no destination / destination MAC unknown */
#define FX1_ETH_E_ARP       0xdead090au   /* ARP request unanswered */
#define FX1_ETH_E_LEN       0xdead090bu
#define FX1_ETH_E_TX_ERR    0xdead090cu   /* DMA transmit error */
#define FX1_ETH_E_CFG       0xdead090du

typedef struct {
    uint32_t eth_id, buildcfg, phy_id, reg23, bmsr, aux, link, ctrl;
    uint32_t axi_cfg;           /* ETH_DMA_AXI_CFG read back (FX1_ETH_AXI_CACHE) */
    int32_t drv_err;            /* eth_init() return value */
} fx1_eth_info_t;

typedef struct {
    uint32_t rx, tx, rx_err, rx_bad_csum, rx_drop_sw;
    uint32_t arp_req, arp_rep, icmp_req, icmp_rep, udp, ctrl, other;
    uint32_t rtp_pkts, rtp_bytes, tx_full_wait, tx_full_timeout, tx_err;
    uint32_t desc_rb_err;       /* TX descriptor words read back != written (DDR write path) */
} fx1_eth_stats_t;

typedef struct {
    /* configuration */
    uint32_t ip;                /* board IPv4 (host order) */
    uint8_t mac[6];
    uint32_t rx_copy_max;       /* bytes of each received frame copied to DSRAM */
    /* destination */
    uint32_t dest_ip;
    uint8_t dest_mac[6];
    uint16_t dest_port;
    uint32_t dest_valid;        /* 1: dest_mac known */
    uint32_t dest_lock;         /* 1: fixed destination: ARP retried every second until answered;
                                   dest_ip 255.255.255.255 = broadcast, no ARP */
    uint64_t last_dest_arp;     /* cycles of the last ARP request for a locked destination */
    uint32_t arp_wait_ip;
    /* state */
    uint32_t up;
    uint32_t ring_len;
    uint64_t last_garp;
    eth_dev_t dev;
    fx1_eth_stats_t st;
    /* FX1A reply fields, filled by the streaming app */
    uint32_t sx_streaming, sx_width, sx_height, sx_fps_milli, sx_frames;
} fx1_eth_t;

extern fx1_eth_t fx1_eth;

/* Platform output for the LOG lines (UART), supplied by the app. */
void fx1_eth_putc(char c);

void fx1_eth_puts(const char *s);
void fx1_eth_putdec(uint32_t v);
void fx1_eth_puthex(uint32_t v);
void fx1_eth_putip(uint32_t ip);
uint64_t fx1_eth_cycles(void);
void fx1_eth_delay_us(uint32_t us);

/* Reads n bytes at any DDR address with aligned 32-bit loads. */
void fx1_ddr_read(uint32_t addr, uint8_t *dst, uint32_t n);

/* Defaults: 172.27.54.13, 02:46:58:31:00:13, no destination. Clears the state. */
void fx1_eth_defaults(void);

/* ETH_CTRL global + MDIO, VSC8531 RMII init, eth_init(), software checksums.
 * dma_base: DDR area of FX1_ETH_DMA_BYTES(ring_len) bytes, 4 KiB aligned.
 * link_wait_ms: how long to wait for the link (0 = do not wait). Returns 0 or
 * FX1_ETH_E_*; info is filled either way. LOG ETH lines on the UART. */
uint32_t fx1_eth_up(uint32_t dma_base, uint32_t ring_len, uint32_t link_wait_ms, fx1_eth_info_t *info);

/* Receive and answer (ARP, ICMP, control port), reclaim transmit
 * descriptors, gratuitous ARP every 10 s, ARP for a locked destination. */
void fx1_eth_poll(void);

uint32_t fx1_eth_phy_read(uint32_t reg);       /* 0xffffffff on MDIO error */
uint32_t fx1_eth_link(void);                   /* 1 if BMSR link is up */

/* Destination: ip/port; the MAC is resolved by ARP (broadcast: no ARP). */
void fx1_eth_set_dest(uint32_t ip, uint32_t port);
/* ARP request for ip, polls up to timeout_us; 0 when resolved. */
uint32_t fx1_eth_arp_resolve(uint32_t ip, uint32_t timeout_us);
/* 1 when packets can be sent (destination MAC known). */
uint32_t fx1_eth_dest_ok(void);

/* UDP datagram from DSRAM to ip/mac (dst_mac 0: the destination). */
uint32_t fx1_eth_udp_send(const uint8_t *dst_mac, uint32_t dst_ip, uint32_t sport, uint32_t dport,
                          const uint8_t *payload, uint32_t len);
/* UDP datagram to the destination: hlen bytes built by the CPU (head), then
 * dlen bytes read by the MAC DMA from DDR at ddr (zero copy, second
 * descriptor). 42 + hlen + dlen <= 1514. Returns 0 or FX1_ETH_E_*. */
uint32_t fx1_eth_udp_send_ddr(uint32_t sport, const uint8_t *head, uint32_t hlen, uint32_t ddr, uint32_t dlen);

/* Transmit ring position after the packets queued so far; fx1_eth_tx_done()
 * is 1 once every descriptor before it has been written back (the memory it
 * referenced may be reused). */
uint32_t fx1_eth_tx_mark(void);
uint32_t fx1_eth_tx_done(uint32_t mark);
/* Waits (polling, up to timeout_us) for fx1_eth_tx_done(mark). */
uint32_t fx1_eth_tx_wait(uint32_t mark, uint32_t timeout_us);

void fx1_eth_log_status(const char *tag);

/* ETH_DMA_TX_STAT, ETH_DMA_RX_STAT, ETH_DMA_RX_DROP_CNT. */
void fx1_eth_dma_status(uint32_t *tx_stat, uint32_t *rx_stat, uint32_t *rx_drop);

#endif /* FX1_ETH_H */
