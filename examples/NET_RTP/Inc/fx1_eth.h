/*
 * fx1_eth.h - FX1_ETH firmware layer for the FU3 CVA6 images: the FTEL MAC
 * (fx1-fu3 reference driver eth_drv.c) on the VSC8531 RMII PHY, a minimal
 * IPv4 stack (ARP, ICMP echo, UDP) and an RTP H.264 sender (RFC 6184).
 *
 * Bare metal, polled, single owner. Nothing here takes an interrupt.
 *
 * Memory: the MAC DMA reaches the DDR window only (rtl/platform/eth/
 * m_fpt_fx1_eth_subsystem.sv: DMA offset = CPU physical address). Rings,
 * header buffers and receive buffers live in one DDR area (fx1_eth_up()).
 * RTP payload is not copied: a packet is two descriptors, the headers built
 * by the CPU and the NAL bytes read by the DMA straight from the encoder's
 * output buffer, which must stay unchanged until fx1_eth_tx_done() says so.
 *
 * Board control (UDP port FX1_ETH_CTRL_PORT, big-endian fields):
 *   "FX1S" ver:u8 rsv:u8 rtp_port:u16   subscribe: stream to the sender's IP
 *                                        and MAC, UDP port rtp_port (0 = the
 *                                        sender's source port)
 *   "FX1X"                               unsubscribe
 *   reply "FX1A" streaming:u8 rsv:u8 width:u16 height:u16 fps_milli:u32
 *         frames:u32 packets:u32 bytes:u32 dest_ip:u32 dest_port:u16
 * A subscription expires FX1_ETH_SUB_TIMEOUT_S after the last subscribe
 * (the relay sends one per second).
 */
#ifndef FX1_ETH_H
#define FX1_ETH_H

#include <stdint.h>

#include "eth_drv.h"
#include "fx1_nal.h"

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
#define FX1_ETH_RTP_PORT      5004u
#define FX1_ETH_MTU_PAYLOAD   1400u         /* RTP payload bytes per packet */
#define FX1_ETH_SUB_TIMEOUT_S 10u
#define FX1_ETH_RTP_PT        96u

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
#define FX1_ETH_E_NO_DEST   0xdead0909u   /* no subscriber / destination MAC unknown */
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
    uint32_t rtp_pkts, rtp_bytes, rtp_nals, rtp_fu, tx_full_wait, tx_full_timeout, tx_err;
    uint32_t desc_rb_err;       /* TX descriptor words read back != written (DDR write path) */
} fx1_eth_stats_t;

/* PHY near-end loopback self-test (fx1_eth_loopback): needs no cable partner. */
typedef struct {
    uint32_t sent, ok, bad, lost, other, tx_err, desc_rb_err, first_bad;
} fx1_eth_lb_t;

/* Hook for UDP datagrams to this board that the stack does not consume
 * (everything except the control port); payload is in DSRAM, valid during the
 * call. des0 = receive write-back word (checksum verdict in [25:20]). */
typedef void (*fx1_eth_udp_hook_t)(uint32_t src_ip, uint32_t sport, uint32_t dport, const uint8_t *payload,
                                   uint32_t len, uint32_t des0);

typedef struct {
    /* configuration */
    uint32_t ip;                /* board IPv4 (host order) */
    uint8_t mac[6];
    uint16_t src_port;          /* RTP source port */
    uint32_t mtu_payload;
    uint32_t rx_copy_max;       /* bytes of each received frame copied to DSRAM */
    /* destination */
    uint32_t dest_ip;
    uint8_t dest_mac[6];
    uint16_t dest_port;
    uint32_t dest_valid;        /* 1: dest_mac known */
    uint32_t dest_sub;          /* 1: set by a subscribe (expires) */
    uint32_t dest_lock;         /* 1: fixed destination ("plain UDP"): FX1S/FX1X do not change
                                   it, no timeout, ARP retried every second until answered;
                                   dest_ip 255.255.255.255 = broadcast, no ARP */
    uint64_t dest_seen;         /* cycles of the last subscribe */
    uint64_t last_dest_arp;     /* cycles of the last ARP request for a locked destination */
    uint32_t arp_wait_ip;
    /* RTP */
    uint16_t rtp_seq;
    uint32_t ssrc;
    /* state */
    uint32_t up;
    uint32_t ring_len;
    uint64_t last_garp;
    eth_dev_t dev;
    fx1_eth_stats_t st;
    fx1_eth_udp_hook_t udp_hook;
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

/* Defaults: 172.27.54.13, 02:46:58:31:00:13, no destination. Clears the
 * state (the startup code does not zero .bss). */
void fx1_eth_defaults(void);

/* ETH_CTRL global + MDIO, VSC8531 RMII init, eth_init(), software checksums.
 * dma_base: DDR area of FX1_ETH_DMA_BYTES(ring_len) bytes, 4 KiB aligned.
 * link_wait_ms: how long to wait for the link (0 = do not wait). Returns 0 or
 * FX1_ETH_E_*; info is filled either way. LOG ETH lines on the UART. */
uint32_t fx1_eth_up(uint32_t dma_base, uint32_t ring_len, uint32_t link_wait_ms, fx1_eth_info_t *info);

/* Receive and answer (ARP, ICMP, control port), reclaim transmit
 * descriptors, gratuitous ARP every 10 s, subscription timeout. */
void fx1_eth_poll(void);

uint32_t fx1_eth_phy_read(uint32_t reg);       /* 0xffffffff on MDIO error */
uint32_t fx1_eth_link(void);                   /* 1 if BMSR link is up */

/* Destination from ETH_CFG: dest_ip/port; the MAC is resolved by ARP. */
void fx1_eth_set_dest(uint32_t ip, uint32_t port);
/* ARP request for ip, polls up to timeout_us; 0 when resolved. */
uint32_t fx1_eth_arp_resolve(uint32_t ip, uint32_t timeout_us);
/* 1 when packets can be sent (destination MAC known, subscription alive). */
uint32_t fx1_eth_dest_ok(void);

/* UDP datagram from DSRAM to the destination (or to ip/mac given). */
uint32_t fx1_eth_udp_send(const uint8_t *dst_mac, uint32_t dst_ip, uint32_t sport, uint32_t dport,
                          const uint8_t *payload, uint32_t len);
/* ICMP echo request (bring-up / loopback test). */
uint32_t fx1_eth_ping(const uint8_t *dst_mac, uint32_t dst_ip, uint32_t id_seq);

/* One NAL (prefix bytes in DSRAM, then len bytes in DDR at addr) as RTP:
 * a single NAL unit packet, or FU-A fragments of mtu_payload bytes. marker =
 * last NAL of the access unit. Returns 0 or FX1_ETH_E_*. */
uint32_t fx1_rtp_send_nal(const uint8_t *prefix, uint32_t prefix_len, uint32_t addr, uint32_t len,
                          uint32_t ts90, int marker);

/* One access unit from fx1_nal_split(): caches SPS/PPS, sends the cached
 * SPS/PPS before an IDR that comes without them, marker on the last NAL. */
uint32_t fx1_rtp_send_au(const fx1_nal_unit_t *u, uint32_t n, uint32_t ts90);
/* An access unit that is not sent (no destination yet): keep its SPS/PPS, so
 * that they go out before the next IDR once a subscriber arrives. SISLAB emits
 * them only in the first access unit of a sequence. */
void fx1_rtp_note_au(const fx1_nal_unit_t *u, uint32_t n);

/* Transmit ring position after the packets queued so far; fx1_eth_tx_done()
 * is 1 once every descriptor before it has been written back (the memory it
 * referenced may be reused). */
uint32_t fx1_eth_tx_mark(void);
uint32_t fx1_eth_tx_done(uint32_t mark);
/* Waits (polling, up to timeout_us) for fx1_eth_tx_done(mark). */
uint32_t fx1_eth_tx_wait(uint32_t mark, uint32_t timeout_us);

void fx1_eth_log_status(const char *tag);

/* Board MAC (also written to the unicast filter when the MAC is up). */
void fx1_eth_set_mac(const uint8_t *mac);
/* ETH_DMA_TX_STAT, ETH_DMA_RX_STAT, ETH_DMA_RX_DROP_CNT. */
void fx1_eth_dma_status(uint32_t *tx_stat, uint32_t *rx_stat, uint32_t *rx_drop);

/* Loopback self-test: VSC8531 near-end loopback (BMCR bit 14, 100FD), n frames to
 * the board's own MAC (EtherType 0x88B5): even frames are one descriptor (60 B
 * built by the CPU), odd ones two descriptors (18 B header + len bytes read by the
 * DMA from DDR at ddr, filled with (k * 13 + 7) & 0xff here). Each frame must come
 * back byte-exact within 5 ms. The PHY is restored (AN restart) and the link
 * awaited for up to 3 s. Returns 0 or FX1_ETH_E_*. */
uint32_t fx1_eth_loopback(uint32_t n, uint32_t ddr, uint32_t len, fx1_eth_lb_t *r);

#endif /* FX1_ETH_H */
