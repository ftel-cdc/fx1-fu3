// ---------------------------------------------------------------------------
// NET_RTP: Ethernet commands
// ETH_INIT, ETH_CFG (subscribe or fixed plain-UDP destination), ETH_STATUS, ETH_TEST.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "commands.h"
#include "fx1_eth.h"

void fx1_eth_putc(char c) { uart_putc((uint8_t)c); }

// ETH_INIT payload: [link_wait_ms:u32] (default 3000). PHY + MAC init.
// Response: eth_id, buildcfg, phy_id, reg23, bmsr, aux, link, ETH_CTRL,
// eth_init() result, board IP, MAC[0..3], MAC[4..5].
void cmd_eth_init(const uint8_t *p, uint32_t len) {
    if (len != 0u && len != 4u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    if (!ddr_ready()) { send_response(ERR_DDR_NOT_READY, 0, 0u); return; }
    const uint32_t wait_ms = len ? get_u32(p) : 3000u;
    fx1_eth_info_t info;
    const uint32_t r = fx1_eth_up(ETH_DMA_BASE, ETH_RING, wait_ms, &info);
    const uint8_t *m = fx1_eth.mac;
    const uint32_t words[12] = {info.eth_id, info.buildcfg, info.phy_id, info.reg23, info.bmsr, info.aux,
                                info.link, info.ctrl, (uint32_t)info.drv_err, fx1_eth.ip,
                                get_u32(m), get_u16(m + 4)};
    send_response(r, words, 12u);
}

// ETH_CFG payload (24 bytes): ip:u32 mac[6] flags:u16 dest_ip:u32 dest_port:u16
// src_port:u16 mtu:u16 rsv:u16. Zero fields keep their value. With dest_ip,
// the destination MAC is resolved by ARP (1 s); without it the board streams
// to the PC that subscribes (fx1_rtsp_relay.py, FX1S, 10 s timeout).
// flags bit 0 (ETH_CFG_LOCK) with dest_ip: plain UDP, the destination is fixed:
// subscribes cannot change it, it never times out, and an unanswered ARP is
// retried every second; dest_ip 255.255.255.255 broadcasts without ARP.
// Response: ip, dest_ip, dest_port, dest_valid, src_port, mtu, dest MAC[0..3],
// dest MAC[4..5], locked.
void cmd_eth_cfg(const uint8_t *p, uint32_t len) {
    if (len != 24u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t ip = get_u32(p), dip = get_u32(p + 12), dport = get_u16(p + 16), flags = get_u16(p + 10);
    const uint32_t sport = get_u16(p + 18), mtu = get_u16(p + 20);
    if (mtu != 0u && (mtu < 256u || mtu > 1458u)) { send_response(ERR_BAD_CFG, 0, 0u); return; }
    if (ip != 0u) fx1_eth.ip = ip;
    uint32_t any = 0u;
    for (uint32_t i = 0; i < 6u; ++i) any |= p[4 + i];
    if (any != 0u) fx1_eth_set_mac(p + 4);
    if (sport != 0u) fx1_eth.src_port = (uint16_t)sport;
    if (mtu != 0u) fx1_eth.mtu_payload = mtu;
    uint32_t r = 0u;
    // flags bit 0 (with a destination): "plain UDP", the destination stays fixed (no
    // subscribe, no timeout); an unanswered ARP is retried every second by the poll.
    fx1_eth.dest_lock = (flags & ETH_CFG_LOCK) != 0u && dip != 0u;
    if (dip != 0u) {
        fx1_eth_set_dest(dip, dport ? dport : FX1_ETH_RTP_PORT);
        if (fx1_eth.up && !fx1_eth.dest_valid) r = fx1_eth_arp_resolve(dip, 1000000u);
        if (fx1_eth.dest_lock) {
            if (r != 0u) {
                r = 0u;
                fx1_eth_puts("LOG ETH locked destination: no ARP answer yet, retried every second\r\n");
            }
            fx1_eth_puts("LOG ETH plain UDP to ");
            fx1_eth_putip(dip);
            uart_puts(" port=");
            uart_dec(fx1_eth.dest_port);
            uart_puts(" (fixed, no subscribe or timeout)\r\n");
        }
    }
    const uint8_t *m = fx1_eth.dest_mac;
    const uint32_t words[9] = {fx1_eth.ip, fx1_eth.dest_ip, fx1_eth.dest_port, fx1_eth.dest_valid,
                               fx1_eth.src_port, fx1_eth.mtu_payload, get_u32(m), get_u16(m + 4), fx1_eth.dest_lock};
    send_response(r, words, 9u);
}

// ETH_STATUS: up, link, rx, tx, rx_err, tx_err, rx_bad_csum, arp_req, arp_rep,
// icmp_req, udp, ctrl, other, rtp_pkts, rtp_bytes, rtp_nals, tx_full_timeout,
// dest_valid, dest_ip, dest_port, DMA TX STAT, DMA RX STAT, RX drop count.
void cmd_eth_status(void) {
    const fx1_eth_stats_t *s = &fx1_eth.st;
    uint32_t txs = 0u, rxs = 0u, drop = 0u;
    if (fx1_eth.up) {
        fx1_eth_poll();
        fx1_eth_dma_status(&txs, &rxs, &drop);
        fx1_eth_log_status("status");
    }
    const uint32_t words[25] = {
        fx1_eth.up, fx1_eth.up ? fx1_eth_link() : 0u, s->rx, s->tx, s->rx_err, s->tx_err, s->rx_bad_csum,
        s->arp_req, s->arp_rep, s->icmp_req, s->udp, s->ctrl, s->other, s->rtp_pkts, s->rtp_bytes,
        s->rtp_nals, s->tx_full_timeout, fx1_eth.dest_valid, fx1_eth.dest_ip, fx1_eth.dest_port,
        txs, rxs, drop, s->desc_rb_err, s->icmp_rep,
    };
    send_response(fx1_eth.up ? 0u : ERR_ETH_NOT_UP, words, 25u);
}

// ETH_TEST payload: count:u32 size:u32 (8..1400) [flags:u32]. UDP datagrams
// "FX1T" seq:u32 (big-endian) + pattern to the destination, from the RTP source
// port. Response: sent, errors, first error. flags bit 0: PHY loopback self-test
// instead (fx1_eth_loopback, size 64..1400), see below.
static uint8_t eth_test_buf[1400];
void cmd_eth_test(const uint8_t *p, uint32_t len) {
    if (len != 8u && len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t count = get_u32(p), size = get_u32(p + 4), flags = len == 12u ? get_u32(p + 8) : 0u;
    if (!fx1_eth.up) { send_response(ERR_ETH_NOT_UP, 0, 0u); return; }
    if (flags & 1u) {
        // PHY near-end loopback: count frames of size payload bytes, half of them
        // with the payload read by the MAC DMA from DDR (NAL_BASE). No cable partner.
        // Response: sent, ok, bad, lost, other, tx_err, desc_rb_err, first_bad, link.
        fx1_eth_lb_t r;
        const uint32_t e = fx1_eth_loopback(count, NAL_BASE, size, &r);
        const uint32_t words[9] = {r.sent, r.ok, r.bad, r.lost, r.other, r.tx_err, r.desc_rb_err, r.first_bad,
                                   fx1_eth_link()};
        send_response(e ? e : ((r.ok == count) ? 0u : ERR_ETH_TX), words, 9u);
        return;
    }
    if (size < 8u || size > sizeof eth_test_buf) { send_response(ERR_BAD_CFG, 0, 0u); return; }
    if (!fx1_eth_dest_ok()) { send_response(FX1_ETH_E_NO_DEST, 0, 0u); return; }
    for (uint32_t i = 8; i < size; ++i) eth_test_buf[i] = (uint8_t)i;
    eth_test_buf[0] = 'F'; eth_test_buf[1] = 'X'; eth_test_buf[2] = '1'; eth_test_buf[3] = 'T';
    uint32_t sent = 0u, errors = 0u, first = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        eth_test_buf[4] = (uint8_t)(i >> 24); eth_test_buf[5] = (uint8_t)(i >> 16);
        eth_test_buf[6] = (uint8_t)(i >> 8);  eth_test_buf[7] = (uint8_t)i;
        const uint32_t r = fx1_eth_udp_send(0, 0u, fx1_eth.src_port, 0u, eth_test_buf, size);
        if (r == 0u) sent++;
        else if (errors++ == 0u) first = r;
        fx1_eth_poll();
    }
    (void)fx1_eth_tx_wait(fx1_eth_tx_mark(), 100000u);
    const uint32_t words[3] = {sent, errors, first};
    send_response(errors ? ERR_ETH_TX : 0u, words, 3u);
}
