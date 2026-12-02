/*
 * fx1_eth.c - FX1_ETH firmware layer (see fx1_eth.h).
 *
 * The MAC driver is the fx1-fu3 reference driver (neon-mdf/components/driver/
 * eth/platform/fx1/reference/eth_drv.c), compiled unchanged. Its BUILDCFG check
 * accepts this 32-bit instance. The PHY sequence is the one the dev ETH console
 * image uses on this board (dev scripts/eth/eth_console.c "phy rmii"), which
 * brought the link up at 100 Mbps full duplex on 2026-12-01
 * (logs/20261201_121345_eth_bringup_dev_console.log).
 *
 * Checksums: the IPv4 header checksum is computed here, the UDP checksum is 0
 * (allowed for IPv4), so ETH_CSUM_TX_CFG is 0 and nothing depends on the
 * transmit offload. The receive verdict (DES0[25:20]) is used to drop IPv4
 * headers with a bad checksum.
 */
#include "fx1_eth.h"

#include "eth_regs.h"

fx1_eth_t fx1_eth;

/* ---- libc pieces the compiler may call (struct copies in eth_drv.c) ------- */
void *memcpy(void *dst, const void *src, unsigned int n);
void *memset(void *dst, int c, unsigned int n);
void *memcpy(void *dst, const void *src, unsigned int n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    while (n--) *d++ = *s++;
    return dst;
}
void *memset(void *dst, int c, unsigned int n)
{
    uint8_t *d = dst;
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

/* 64-bit division for the status lines (the firmware is linked without
 * libgcc); shift-subtract, about 64 iterations. */
unsigned long long __udivdi3(unsigned long long n, unsigned long long d);
unsigned long long __umoddi3(unsigned long long n, unsigned long long d);
static unsigned long long udivmod64(unsigned long long n, unsigned long long d, unsigned long long *rem)
{
    unsigned long long q = 0, r = 0;
    if (d == 0) { *rem = 0; return ~0ull; }
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= 1ull << i; }
    }
    *rem = r;
    return q;
}
unsigned long long __udivdi3(unsigned long long n, unsigned long long d)
{
    unsigned long long r;
    return udivmod64(n, d, &r);
}
unsigned long long __umoddi3(unsigned long long n, unsigned long long d)
{
    unsigned long long r;
    (void)udivmod64(n, d, &r);
    return r;
}

/* ---- time ------------------------------------------------------------------ */
uint64_t fx1_eth_cycles(void)
{
    uint32_t hi, lo, hi2;
    do {
        __asm__ volatile ("csrr %0, mcycleh" : "=r"(hi));
        __asm__ volatile ("csrr %0, mcycle" : "=r"(lo));
        __asm__ volatile ("csrr %0, mcycleh" : "=r"(hi2));
    } while (hi != hi2);
    return ((uint64_t)hi << 32) | lo;
}

void fx1_eth_delay_us(uint32_t us)
{
    const uint64_t end = fx1_eth_cycles() + (uint64_t)us * (FX1_ETH_CPU_HZ / 1000000u);
    while (fx1_eth_cycles() < end) {}
}

static inline void fence(void) { __asm__ volatile ("fence iorw, iorw" ::: "memory"); }

/* ---- log ------------------------------------------------------------------- */
void fx1_eth_puts(const char *s)
{
    while (*s) fx1_eth_putc(*s++);
}

void fx1_eth_putdec(uint32_t v)
{
    char b[10];
    int n = 0;
    do { b[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) fx1_eth_putc(b[--n]);
}

void fx1_eth_puthex(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    fx1_eth_puts("0x");
    for (int s = 28; s >= 0; s -= 4) fx1_eth_putc(hex[(v >> s) & 15u]);
}

void fx1_eth_putip(uint32_t ip)
{
    for (int i = 3; i >= 0; i--) {
        fx1_eth_putdec((ip >> (8 * i)) & 0xffu);
        if (i) fx1_eth_putc('.');
    }
}

static void kv(const char *k, uint32_t v)
{
    fx1_eth_putc(' ');
    fx1_eth_puts(k);
    fx1_eth_putc('=');
    fx1_eth_putdec(v);
}

static void kx(const char *k, uint32_t v)
{
    fx1_eth_putc(' ');
    fx1_eth_puts(k);
    fx1_eth_putc('=');
    fx1_eth_puthex(v);
}

/* ---- memory and HAL -------------------------------------------------------- */
void fx1_nal_read(uint32_t addr, uint8_t *dst, uint32_t n)
{
    while (n) {
        const uint32_t w = *(volatile uint32_t *)(uintptr_t)(addr & ~3u);
        for (uint32_t off = addr & 3u; off < 4u && n; off++, n--, addr++) *dst++ = (uint8_t)(w >> (8u * off));
    }
}

static uint32_t hal_rd(void *c, uint32_t off)
{
    (void)c;
    return *(volatile uint32_t *)(uintptr_t)(FX1_FPGA_ETH_CSR + off);
}

static void hal_wr(void *c, uint32_t off, uint32_t v)
{
    (void)c;
    *(volatile uint32_t *)(uintptr_t)(FX1_FPGA_ETH_CSR + off) = v;
}

static void hal_mem_wr(void *c, uint32_t addr, const void *src, uint32_t n)
{
    (void)c;
    const uint8_t *s = src;
    if (((addr | (uint32_t)(uintptr_t)s) & 3u) == 0u) {
        for (; n >= 4u; n -= 4u, addr += 4u, s += 4) *(volatile uint32_t *)(uintptr_t)addr = *(const uint32_t *)s;
    }
    for (; n; n--) *(volatile uint8_t *)(uintptr_t)addr++ = *s++;
    fence();
}

static void hal_mem_rd(void *c, uint32_t addr, void *dst, uint32_t n)
{
    (void)c;
    fx1_nal_read(addr, dst, n);
}

static void hal_delay_us(void *c, uint32_t us)
{
    (void)c;
    fx1_eth_delay_us(us);
}

static int hal_wait_irq(void *c, uint32_t us)
{
    (void)c;
    fx1_eth_delay_us(us);
    return 0;
}

static const eth_hal_t HAL = {0, hal_rd, hal_wr, hal_mem_wr, hal_mem_rd, hal_wait_irq, hal_delay_us};

#define RD(off)    hal_rd(0, (off))
#define WR(off, v) hal_wr(0, (off), (v))

static void w32(uint32_t addr, uint32_t v) { *(volatile uint32_t *)(uintptr_t)addr = v; }
static uint32_t r32(uint32_t addr) { return *(volatile uint32_t *)(uintptr_t)addr; }

/* ---- byte order helpers ---------------------------------------------------- */
static uint32_t be16(const uint8_t *p) { return ((uint32_t)p[0] << 8) | p[1]; }
static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void wbe16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wbe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static int mac_eq(const uint8_t *a, const uint8_t *b)
{
    for (int i = 0; i < 6; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static uint32_t csum16(const uint8_t *p, uint32_t n, uint32_t sum)
{
    for (; n > 1u; n -= 2u, p += 2) sum += be16(p);
    if (n) sum += (uint32_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
    return ~sum & 0xffffu;
}

/* ---- state ------------------------------------------------------------------ */
static uint8_t rxf[1536];        /* received frame (first rx_copy_max bytes) */
static uint8_t txh[1536];        /* frame head built by the CPU */
static uint8_t sps[64], pps[64];
static uint32_t sps_len, pps_len;
static uint32_t tx_queued, tx_completed, tx_prev_tail;
static uint16_t ip_ident;
static uint32_t arp_ip, arp_valid;
static uint8_t arp_mac[6];

static const uint8_t BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

void fx1_eth_defaults(void)
{
    static const uint8_t mac[6] = {0x02, 0x46, 0x58, 0x31, 0x00, 0x13};
    memset(&fx1_eth, 0, sizeof fx1_eth);
    fx1_eth.ip = 0xAC1B360Du;              /* 172.27.54.13 */
    memcpy(fx1_eth.mac, mac, 6);
    fx1_eth.src_port = FX1_ETH_RTP_PORT;
    fx1_eth.mtu_payload = FX1_ETH_MTU_PAYLOAD;
    fx1_eth.rx_copy_max = 256u;
    fx1_eth.ssrc = 0x46583101u;
    fx1_eth.dev.hal = HAL;
    sps_len = pps_len = 0u;
    tx_queued = tx_completed = tx_prev_tail = 0u;
    ip_ident = 0u;
    arp_ip = arp_valid = 0u;
}

/* ---- PHY (VSC8531-02, MDIO address 0) ---------------------------------------- */
uint32_t fx1_eth_phy_read(uint32_t reg)
{
    uint16_t v = 0;
    if (eth_mdio_read(&fx1_eth.dev, FX1_ETH_PHY_ADDR, reg, &v) != ETH_OK) return 0xffffffffu;
    return v;
}

static uint32_t phy_wr(uint32_t reg, uint32_t v)
{
    return eth_mdio_write(&fx1_eth.dev, FX1_ETH_PHY_ADDR, reg, (uint16_t)v) == ETH_OK ? 0u : FX1_ETH_E_MDIO;
}

uint32_t fx1_eth_link(void)
{
    (void)fx1_eth_phy_read(1);                    /* BMSR link status is latched low */
    const uint32_t bmsr = fx1_eth_phy_read(1);
    return bmsr != 0xffffffffu && (bmsr & 4u) != 0u;
}

static void phy_log(const char *step, uint32_t reg, uint32_t v)
{
    fx1_eth_puts("LOG ETH PHY ");
    fx1_eth_puts(step);
    kv("reg", reg);
    kx("val", v);
    fx1_eth_puts("\r\n");
}

/* MAC interface RMII (reg23[12:11] = 01), soft reset, RMII_CLKOUT on (page 2
 * reg27[4]), advertise 100BASE-TX full duplex only, restart AN. */
static uint32_t phy_rmii_init(fx1_eth_info_t *info)
{
    const uint32_t id1 = fx1_eth_phy_read(2), id2 = fx1_eth_phy_read(3);
    if (id1 == 0xffffffffu || id2 == 0xffffffffu) {
        fx1_eth_puts("LOG ETH PHY FAIL no MDIO response at address 0\r\n");
        return FX1_ETH_E_MDIO;
    }
    info->phy_id = (id1 << 16) | id2;
    phy_log("id", 2, info->phy_id);
    if ((info->phy_id & 0xfffffff0u) != (FX1_ETH_PHY_ID & 0xfffffff0u)) return FX1_ETH_E_PHY_ID;
    if (phy_wr(31, 0)) return FX1_ETH_E_MDIO;
    uint32_t v = fx1_eth_phy_read(23);
    if (v == 0xffffffffu) return FX1_ETH_E_MDIO;
    if (phy_wr(23, (v & ~0x1800u) | 0x0800u)) return FX1_ETH_E_MDIO;
    if (phy_wr(0, 0x8000u)) return FX1_ETH_E_MDIO;
    uint32_t bmcr = fx1_eth_phy_read(0);
    for (uint32_t t = 0; t < 10000u && (bmcr & 0x8000u); t++) {   /* up to 1 s */
        fx1_eth_delay_us(100u);
        bmcr = fx1_eth_phy_read(0);
    }
    if (bmcr & 0x8000u) {
        phy_log("FAIL soft reset", 0, bmcr);
        return FX1_ETH_E_PHY_RESET;
    }
    info->reg23 = fx1_eth_phy_read(23);
    phy_log("rmii", 23, info->reg23);
    if ((info->reg23 & 0x1800u) != 0x0800u) return FX1_ETH_E_PHY_MODE;
    if (phy_wr(31, 2)) return FX1_ETH_E_MDIO;
    v = fx1_eth_phy_read(27);
    if (v == 0xffffffffu || phy_wr(27, v | 0x10u)) return FX1_ETH_E_MDIO;
    phy_log("clkout p2", 27, fx1_eth_phy_read(27));
    if (phy_wr(31, 0)) return FX1_ETH_E_MDIO;
    v = fx1_eth_phy_read(9);
    if (v == 0xffffffffu || phy_wr(9, v & ~0x0300u)) return FX1_ETH_E_MDIO;
    if (phy_wr(4, 0x0101u) || phy_wr(0, 0x1200u)) return FX1_ETH_E_MDIO;
    return 0u;
}

/* ---- transmit ------------------------------------------------------------- */
static void reclaim(void)
{
    eth_tx_reclaim(&fx1_eth.dev);
    tx_completed += fx1_eth.dev.tx_tail - tx_prev_tail;
    tx_prev_tail = fx1_eth.dev.tx_tail;
}

uint32_t fx1_eth_tx_mark(void) { return tx_queued; }

uint32_t fx1_eth_tx_done(uint32_t mark)
{
    reclaim();
    return (int32_t)(tx_completed - mark) >= 0;
}

uint32_t fx1_eth_tx_wait(uint32_t mark, uint32_t timeout_us)
{
    const uint64_t t0 = fx1_eth_cycles(), lim = (uint64_t)timeout_us * (FX1_ETH_CPU_HZ / 1000000u);
    while (!fx1_eth_tx_done(mark)) {
        if (fx1_eth_cycles() - t0 > lim) return FX1_ETH_E_TX_FULL;
    }
    return 0u;
}

/* A halting DMA error resets that direction's ring (eth_recover); the
 * dropped transmit descriptors count as completed (nothing references them). */
static void check_dma(void)
{
    eth_dev_t *d = &fx1_eth.dev;
    for (int tx = 1; tx >= 0; tx--) {
        const uint32_t stat = RD(tx ? ETH_DMA_TX_STAT : ETH_DMA_RX_STAT);
        if ((stat & (ETH_DMA_TX_STAT_ERR_MASK | ETH_DMA_TX_STAT_HALTED_MASK)) == 0u) continue;
        eth_err_snap_t snap;
        uint32_t dropped = 0;
        if (tx) {
            /* what the CPU reads at the faulting descriptor and the one before it */
            const uint32_t cur = RD(ETH_DMA_TX_CUR_DESC), n = d->cfg.ring_len;
            for (uint32_t k = 0; k < 2u; k++) {
                const uint32_t slot = (cur + n - k) % n, a = d->cfg.tx_ring + 16u * slot;
                fx1_eth_puts("LOG ETH TX desc");
                kv("slot", slot);
                kx("d0", r32(a));
                kx("d1", r32(a + 4u));
                kx("d2", r32(a + 8u));
                kx("d3", r32(a + 12u));
                kv("head", d->tx_head % n);
                kv("tail", d->tx_tail % n);
                kv("rb_err", fx1_eth.st.desc_rb_err);
                fx1_eth_puts("\r\n");
            }
            reclaim();
        }
        const int r = eth_recover(d, tx, &snap, &dropped);
        if (tx) {
            fx1_eth.st.tx_err++;
            tx_completed += dropped;
            tx_prev_tail = d->tx_tail;
        } else {
            fx1_eth.st.rx_err++;
        }
        fx1_eth_puts(tx ? "LOG ETH TX DMA error" : "LOG ETH RX DMA error");
        kx("stat", snap.stat);
        kx("errinfo", snap.errinfo);
        kv("cur", snap.cur_desc);
        kv("dropped", dropped);
        kv("recover", (uint32_t)(-r));
        fx1_eth_puts("\r\n");
    }
}

static uint32_t tx_free(void)
{
    const eth_dev_t *d = &fx1_eth.dev;
    return d->cfg.ring_len - (d->tx_head - d->tx_tail);
}

static uint32_t tx_wait_free(uint32_t need)
{
    if (tx_free() >= need) return 0u;
    reclaim();
    if (tx_free() >= need) return 0u;
    fx1_eth.st.tx_full_wait++;
    const uint64_t t0 = fx1_eth_cycles();
    while (tx_free() < need) {
        reclaim();
        if (fx1_eth_cycles() - t0 > 50u * (FX1_ETH_CPU_HZ / 1000u)) {
            check_dma();
            fx1_eth.st.tx_full_timeout++;
            return FX1_ETH_E_TX_FULL;
        }
    }
    return 0u;
}

/* Queues one frame: txh[0..hlen) from the CPU, then dlen bytes at ddr read by
 * the DMA (second descriptor). No FCS (the MAC appends it). */
static uint32_t tx_frame(uint32_t hlen, uint32_t ddr, uint32_t dlen)
{
    eth_dev_t *d = &fx1_eth.dev;
    if (!fx1_eth.up) return FX1_ETH_E_NOT_UP;
    if (dlen && dlen <= 32u) {                   /* short tail: one descriptor */
        fx1_nal_read(ddr, txh + hlen, dlen);
        hlen += dlen;
        dlen = 0u;
    }
    if (!dlen && hlen < 60u) {
        memset(txh + hlen, 0, 60u - hlen);
        hlen = 60u;
    }
    if (hlen > FX1_ETH_BUF_STRIDE || hlen + dlen > 1514u) return FX1_ETH_E_LEN;
    const uint32_t need = dlen ? 2u : 1u;
    if (tx_wait_free(need)) return FX1_ETH_E_TX_FULL;
    const uint32_t n = d->cfg.ring_len, i = d->tx_head;
    const uint32_t hbuf = d->cfg.tx_buf + d->cfg.buf_stride * (i % n);
    const uint32_t d0 = d->cfg.tx_ring + 16u * (i % n);
    for (uint32_t k = 0; k < hlen; k += 4u) {
        w32(hbuf + k, (uint32_t)txh[k] | ((uint32_t)txh[k + 1] << 8) | ((uint32_t)txh[k + 2] << 16) |
                          ((uint32_t)txh[k + 3] << 24));
    }
    /* DES2/DES1 must be in DDR before the DMA can see OWN. AXI orders neither a
     * read after a write nor writes of different IDs, so every descriptor word is
     * read back (the CPU waits for each load) before OWN is written, and OWN is
     * read back before the doorbell. A mismatch is counted (desc_rb_err). */
    const uint32_t f0 = dlen ? (0x40000000u | hlen) : (0xc0000000u | hlen);   /* FS (| LS) */
    if (dlen) {
        const uint32_t d1 = d->cfg.tx_ring + 16u * ((i + 1u) % n);
        w32(d1 + 8u, ddr);
        w32(d1 + 4u, 0x80000000u | dlen);       /* LS */
        if (r32(d1 + 8u) != ddr || r32(d1 + 4u) != (0x80000000u | dlen)) fx1_eth.st.desc_rb_err++;
        w32(d1, 0x80000000u);                    /* OWN; the DMA stops at d0 until it is owned */
        if (r32(d1) != 0x80000000u) fx1_eth.st.desc_rb_err++;
    }
    w32(d0 + 8u, hbuf);
    w32(d0 + 4u, f0);
    if (r32(d0 + 8u) != hbuf || r32(d0 + 4u) != f0) fx1_eth.st.desc_rb_err++;
    fence();
    w32(d0, 0x80000000u);                        /* OWN of the first descriptor last */
    if (r32(d0) != 0x80000000u) fx1_eth.st.desc_rb_err++;
    fence();
    d->tx_head += need;
    tx_queued += need;
    WR(ETH_DMA_TX_POLL, ETH_DMA_TX_POLL_POLL_MASK);
    fx1_eth.st.tx++;
    return 0u;
}

/* Ethernet + IPv4 + UDP header into txh[0..42) for udp_len payload bytes. */
static void udp_head(const uint8_t *dmac, uint32_t dip, uint32_t sport, uint32_t dport, uint32_t udp_len)
{
    memcpy(txh, dmac, 6);
    memcpy(txh + 6, fx1_eth.mac, 6);
    wbe16(txh + 12, 0x0800u);
    uint8_t *ip = txh + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    wbe16(ip + 2, 28u + udp_len);
    wbe16(ip + 4, ++ip_ident);
    wbe16(ip + 6, 0x4000u);                      /* DF */
    ip[8] = 64;
    ip[9] = 17;
    wbe16(ip + 10, 0u);
    wbe32(ip + 12, fx1_eth.ip);
    wbe32(ip + 16, dip);
    wbe16(ip + 10, csum16(ip, 20u, 0u));
    uint8_t *u = txh + 34;
    wbe16(u, sport);
    wbe16(u + 2, dport);
    wbe16(u + 4, 8u + udp_len);
    wbe16(u + 6, 0u);                            /* no UDP checksum (IPv4) */
}

static void ip_head(uint8_t *ip, uint32_t total, uint32_t proto, uint32_t dst)
{
    ip[0] = 0x45;
    ip[1] = 0;
    wbe16(ip + 2, total);
    wbe16(ip + 4, ++ip_ident);
    wbe16(ip + 6, 0x4000u);
    ip[8] = 64;
    ip[9] = (uint8_t)proto;
    wbe16(ip + 10, 0u);
    wbe32(ip + 12, fx1_eth.ip);
    wbe32(ip + 16, dst);
    wbe16(ip + 10, csum16(ip, 20u, 0u));
}

uint32_t fx1_eth_udp_send(const uint8_t *dst_mac, uint32_t dst_ip, uint32_t sport, uint32_t dport,
                          const uint8_t *payload, uint32_t len)
{
    if (len > 1472u) return FX1_ETH_E_LEN;
    if (!dst_mac) {
        if (!fx1_eth_dest_ok()) return FX1_ETH_E_NO_DEST;
        dst_mac = fx1_eth.dest_mac;
        dst_ip = fx1_eth.dest_ip;
        dport = fx1_eth.dest_port;
    }
    udp_head(dst_mac, dst_ip, sport, dport, len);
    memcpy(txh + 42, payload, len);
    return tx_frame(42u + len, 0u, 0u);
}

static void arp_send(uint32_t op, const uint8_t *dmac, const uint8_t *tha, uint32_t tip)
{
    memcpy(txh, dmac, 6);
    memcpy(txh + 6, fx1_eth.mac, 6);
    wbe16(txh + 12, 0x0806u);
    wbe16(txh + 14, 1u);
    wbe16(txh + 16, 0x0800u);
    txh[18] = 6;
    txh[19] = 4;
    wbe16(txh + 20, op);
    memcpy(txh + 22, fx1_eth.mac, 6);
    wbe32(txh + 28, fx1_eth.ip);
    memcpy(txh + 32, tha, 6);
    wbe32(txh + 38, tip);
    (void)tx_frame(42u, 0u, 0u);
}

uint32_t fx1_eth_ping(const uint8_t *dst_mac, uint32_t dst_ip, uint32_t id_seq)
{
    memcpy(txh, dst_mac, 6);
    memcpy(txh + 6, fx1_eth.mac, 6);
    wbe16(txh + 12, 0x0800u);
    uint8_t *ic = txh + 34;
    ic[0] = 8;
    ic[1] = 0;
    wbe16(ic + 2, 0u);
    wbe32(ic + 4, id_seq);
    for (uint32_t i = 0; i < 32u; i++) ic[8 + i] = (uint8_t)(0x20u + i);
    wbe16(ic + 2, csum16(ic, 40u, 0u));
    ip_head(txh + 14, 60u, 1u, dst_ip);
    return tx_frame(74u, 0u, 0u);
}

/* ---- destination ---------------------------------------------------------- */
uint32_t fx1_eth_dest_ok(void) { return fx1_eth.dest_valid && fx1_eth.dest_port != 0u; }

void fx1_eth_set_mac(const uint8_t *mac)
{
    memcpy(fx1_eth.mac, mac, 6);
    if (fx1_eth.up) {                            /* unicast filter entry 0, as eth_init() */
        WR(ETH_UC_ADDR_L0, (uint32_t)mac[0] | (uint32_t)mac[1] << 8 | (uint32_t)mac[2] << 16 |
                               (uint32_t)mac[3] << 24);
        WR(ETH_UC_ADDR_H0, (uint32_t)mac[4] | (uint32_t)mac[5] << 8);
    }
}

void fx1_eth_dma_status(uint32_t *tx_stat, uint32_t *rx_stat, uint32_t *rx_drop)
{
    *tx_stat = RD(ETH_DMA_TX_STAT);
    *rx_stat = RD(ETH_DMA_RX_STAT);
    *rx_drop = RD(ETH_DMA_RX_DROP_CNT);
}

void fx1_eth_set_dest(uint32_t ip, uint32_t port)
{
    fx1_eth.dest_ip = ip;
    fx1_eth.dest_port = (uint16_t)port;
    fx1_eth.dest_valid = 0u;
    fx1_eth.dest_sub = 0u;
    if (ip == 0xffffffffu) {                     /* broadcast: no ARP */
        memcpy(fx1_eth.dest_mac, BCAST, 6);
        fx1_eth.dest_valid = 1u;
        return;
    }
    if (arp_valid && arp_ip == ip) {
        memcpy(fx1_eth.dest_mac, arp_mac, 6);
        fx1_eth.dest_valid = 1u;
    }
}

uint32_t fx1_eth_arp_resolve(uint32_t ip, uint32_t timeout_us)
{
    static const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    if (!fx1_eth.up) return FX1_ETH_E_NOT_UP;
    arp_valid = 0u;
    arp_ip = ip;
    fx1_eth.arp_wait_ip = ip;
    const uint64_t t0 = fx1_eth_cycles(), lim = (uint64_t)timeout_us * (FX1_ETH_CPU_HZ / 1000000u);
    uint64_t last = 0;
    int sent = 0;
    while (fx1_eth_cycles() - t0 <= lim) {
        if (!sent || fx1_eth_cycles() - last > 200u * (FX1_ETH_CPU_HZ / 1000u)) {
            arp_send(1u, BCAST, zero, ip);
            last = fx1_eth_cycles();
            sent = 1;
        }
        fx1_eth_poll();
        if (arp_valid) return 0u;
    }
    return FX1_ETH_E_ARP;
}

/* ---- receive ---------------------------------------------------------------- */
static void ctrl_reply(const uint8_t *dmac, uint32_t dip, uint32_t dport)
{
    uint8_t p[32];
    p[0] = 'F'; p[1] = 'X'; p[2] = '1'; p[3] = 'A';
    p[4] = (uint8_t)fx1_eth.sx_streaming;
    p[5] = 0;
    wbe16(p + 6, fx1_eth.sx_width);
    wbe16(p + 8, fx1_eth.sx_height);
    wbe32(p + 10, fx1_eth.sx_fps_milli);
    wbe32(p + 14, fx1_eth.sx_frames);
    wbe32(p + 18, fx1_eth.st.rtp_pkts);
    wbe32(p + 22, fx1_eth.st.rtp_bytes);
    wbe32(p + 26, fx1_eth.dest_valid ? fx1_eth.dest_ip : 0u);
    wbe16(p + 30, fx1_eth.dest_valid ? fx1_eth.dest_port : 0u);
    (void)fx1_eth_udp_send(dmac, dip, FX1_ETH_CTRL_PORT, dport, p, 32u);
}

static void handle_ctrl(const uint8_t *smac, uint32_t sip, uint32_t sport, const uint8_t *p, uint32_t len)
{
    fx1_eth.st.ctrl++;
    if (len >= 8u && p[0] == 'F' && p[1] == 'X' && p[2] == '1' && p[3] == 'S') {
        if (fx1_eth.dest_lock) {                 /* fixed destination: status reply only */
            ctrl_reply(smac, sip, sport);
            return;
        }
        const uint32_t port = be16(p + 6);
        const int changed = !fx1_eth.dest_valid || fx1_eth.dest_ip != sip || !mac_eq(fx1_eth.dest_mac, smac) ||
                            fx1_eth.dest_port != (port ? port : sport);
        fx1_eth.dest_ip = sip;
        memcpy(fx1_eth.dest_mac, smac, 6);
        fx1_eth.dest_port = (uint16_t)(port ? port : sport);
        fx1_eth.dest_valid = 1u;
        fx1_eth.dest_sub = 1u;
        fx1_eth.dest_seen = fx1_eth_cycles();
        if (changed) {
            fx1_eth_puts("LOG ETH subscribe from ");
            fx1_eth_putip(sip);
            kv("port", fx1_eth.dest_port);
            fx1_eth_puts("\r\n");
        }
        ctrl_reply(smac, sip, sport);
    } else if (len >= 4u && p[0] == 'F' && p[1] == 'X' && p[2] == '1' && p[3] == 'X') {
        if (!fx1_eth.dest_lock) {
            fx1_eth.dest_valid = 0u;
            fx1_eth.dest_sub = 0u;
            fx1_eth_puts("LOG ETH unsubscribe from ");
            fx1_eth_putip(sip);
            fx1_eth_puts("\r\n");
        }
        ctrl_reply(smac, sip, sport);
    }
}

static void handle(uint32_t n, uint32_t des0)
{
    fx1_eth_stats_t *st = &fx1_eth.st;
    if (n < 42u) { st->other++; return; }
    const uint32_t type = be16(rxf + 12);
    if (type == 0x0806u) {
        const uint32_t op = be16(rxf + 20), spa = be32(rxf + 28), tpa = be32(rxf + 38);
        if (op == 1u) st->arp_req++;
        else if (op == 2u) st->arp_rep++;
        if (spa == fx1_eth.arp_wait_ip && spa != 0u) {
            memcpy(arp_mac, rxf + 22, 6);
            arp_valid = 1u;
        }
        if (spa == fx1_eth.dest_ip && spa != 0u && !fx1_eth.dest_sub) {
            memcpy(fx1_eth.dest_mac, rxf + 22, 6);
            fx1_eth.dest_valid = 1u;
        }
        if (op == 1u && tpa == fx1_eth.ip) arp_send(2u, rxf + 6, rxf + 22, spa);
        return;
    }
    if (type != 0x0800u) { st->other++; return; }
    const uint8_t *ip = rxf + 14;
    const uint32_t ihl = (ip[0] & 15u) * 4u, total = be16(ip + 2);
    if ((ip[0] >> 4) != 4u || ihl < 20u || be32(ip + 16) != fx1_eth.ip) { st->other++; return; }
    if ((des0 & (1u << 25)) && (des0 & (1u << 24))) { st->rx_bad_csum++; return; }   /* IPv4 header checksum */
    const uint32_t src = be32(ip + 12);
    const uint8_t *l4 = ip + ihl;
    const uint32_t l4len = total - ihl;
    const int whole = 14u + total <= n;
    if (ip[9] == 1u && l4len >= 8u) {
        if (l4[0] == 0u) { st->icmp_rep++; return; }
        if (l4[0] != 8u) { st->other++; return; }
        st->icmp_req++;
        if (!whole || l4len > sizeof txh - 34u) { st->rx_drop_sw++; return; }
        memcpy(txh, rxf + 6, 6);
        memcpy(txh + 6, fx1_eth.mac, 6);
        wbe16(txh + 12, 0x0800u);
        memcpy(txh + 34, l4, l4len);
        txh[34] = 0;
        wbe16(txh + 36, 0u);
        wbe16(txh + 36, csum16(txh + 34, l4len, 0u));
        ip_head(txh + 14, 20u + l4len, 1u, src);
        (void)tx_frame(34u + l4len, 0u, 0u);
        return;
    }
    if (ip[9] == 17u && l4len >= 8u) {
        st->udp++;
        const uint32_t sport = be16(l4), dport = be16(l4 + 2), ulen = be16(l4 + 4);
        if (ulen < 8u || ulen > l4len) { st->other++; return; }
        if (n < 14u + ihl + 8u) { st->other++; return; }
        const uint32_t avail = n - 14u - ihl;          /* bytes copied to rxf */
        const uint32_t plen = ulen - 8u < avail - 8u ? ulen - 8u : avail - 8u;
        if (dport == FX1_ETH_CTRL_PORT) {
            handle_ctrl(rxf + 6, src, sport, l4 + 8, plen);
        } else if (dport == 7u && sport != 7u && whole) {   /* UDP echo (bring-up) */
            uint8_t mac[6];
            memcpy(mac, rxf + 6, 6);
            (void)fx1_eth_udp_send(mac, src, 7u, sport, l4 + 8, ulen - 8u);
        } else if (fx1_eth.udp_hook) {
            fx1_eth.udp_hook(src, sport, dport, l4 + 8, plen, des0);
        }
        return;
    }
    st->other++;
}

void fx1_eth_poll(void)
{
    static const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
    if (!fx1_eth.up) return;
    for (int k = 0; k < 16; k++) {
        uint32_t des0 = 0;
        const int n = eth_recv(&fx1_eth.dev, rxf, fx1_eth.rx_copy_max, &des0);
        if (n == 0) break;
        if (n < 0 || (des0 & 0x00070000u)) { fx1_eth.st.rx_err++; continue; }
        fx1_eth.st.rx++;
        handle((uint32_t)n, des0);
    }
    reclaim();
    check_dma();
    const uint64_t now = fx1_eth_cycles();
    if (now - fx1_eth.last_garp > 10ull * FX1_ETH_CPU_HZ) {
        fx1_eth.last_garp = now;
        arp_send(1u, BCAST, zero, fx1_eth.ip);
    }
    if (fx1_eth.dest_lock && fx1_eth.dest_ip != 0u && !fx1_eth.dest_valid &&
        now - fx1_eth.last_dest_arp > FX1_ETH_CPU_HZ) {   /* locked destination: ARP until it answers */
        fx1_eth.last_dest_arp = now;
        arp_send(1u, BCAST, zero, fx1_eth.dest_ip);
    }
    if (fx1_eth.dest_sub && now - fx1_eth.dest_seen > (uint64_t)FX1_ETH_SUB_TIMEOUT_S * FX1_ETH_CPU_HZ) {
        fx1_eth.dest_sub = 0u;
        fx1_eth.dest_valid = 0u;
        fx1_eth_puts("LOG ETH subscriber timeout\r\n");
    }
}

/* ---- PHY loopback self-test ---------------------------------------------------- */
static uint8_t lb_pat(uint32_t k) { return (uint8_t)(k * 13u + 7u); }

uint32_t fx1_eth_loopback(uint32_t n, uint32_t ddr, uint32_t len, fx1_eth_lb_t *r)
{
    eth_dev_t *d = &fx1_eth.dev;
    memset(r, 0, sizeof *r);
    if (!fx1_eth.up) return FX1_ETH_E_NOT_UP;
    if (len < 64u || len + 18u > 1514u || (ddr & 3u)) return FX1_ETH_E_LEN;
    for (uint32_t k = 0; k < len; k += 4u) {
        w32(ddr + k, (uint32_t)lb_pat(k) | ((uint32_t)lb_pat(k + 1u) << 8) | ((uint32_t)lb_pat(k + 2u) << 16) |
                         ((uint32_t)lb_pat(k + 3u) << 24));
    }
    const uint32_t rb0 = fx1_eth.st.desc_rb_err, txe0 = fx1_eth.st.tx_err;
    const uint32_t bmcr = fx1_eth_phy_read(0);
    if (phy_wr(0, 0x6100u)) return FX1_ETH_E_MDIO;   /* loopback, 100 Mbit/s, full duplex, no AN */
    fx1_eth_delay_us(20000u);
    for (int k = 0; k < 64 && eth_recv(d, rxf, sizeof rxf, &(uint32_t){0}) != 0; k++) {}   /* drop what was queued */
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t two = i & 1u;
        memcpy(txh, fx1_eth.mac, 6);
        memcpy(txh + 6, fx1_eth.mac, 6);
        wbe16(txh + 12, 0x88b5u);
        wbe32(txh + 14, i);
        if (tx_frame(18u, two ? ddr : 0u, two ? len : 0u) != 0u) { r->tx_err++; continue; }
        r->sent++;
        const uint32_t want = two ? 18u + len : 60u;
        const uint64_t t0 = fx1_eth_cycles(), lim = 5000ull * (FX1_ETH_CPU_HZ / 1000000u);
        int got = 0;
        while (!got && fx1_eth_cycles() - t0 < lim) {
            uint32_t des0 = 0;
            const int m = eth_recv(d, rxf, sizeof rxf, &des0);
            if (m == 0) { check_dma(); continue; }
            if (m < 0 || (des0 & 0x00070000u) || be16(rxf + 12) != 0x88b5u || be32(rxf + 14) != i) {
                r->other++;
                continue;
            }
            got = 1;
            int same = (uint32_t)m >= want && mac_eq(rxf, fx1_eth.mac);
            for (uint32_t k = 0; same && k < want - 18u; k++)
                same = rxf[18u + k] == (two ? lb_pat(k) : 0u);
            if (same) r->ok++;
            else if (r->bad++ == 0u) r->first_bad = i;
        }
        if (!got) r->lost++;
    }
    reclaim();
    check_dma();
    r->tx_err += fx1_eth.st.tx_err - txe0;
    r->desc_rb_err = fx1_eth.st.desc_rb_err - rb0;
    (void)phy_wr(0, (bmcr & 0x1000u) ? 0x1200u : bmcr);   /* AN on: restart it */
    for (uint32_t t = 0; t < 300u && !fx1_eth_link(); t++) fx1_eth_delay_us(10000u);
    fx1_eth_puts("LOG ETH loopback");
    kv("sent", r->sent);
    kv("ok", r->ok);
    kv("bad", r->bad);
    kv("lost", r->lost);
    kv("other", r->other);
    kv("tx_err", r->tx_err);
    kv("rb_err", r->desc_rb_err);
    kv("link", fx1_eth_link());
    fx1_eth_puts("\r\n");
    return 0u;
}

/* ---- bring-up --------------------------------------------------------------- */
void fx1_eth_log_status(const char *tag)
{
    const fx1_eth_stats_t *s = &fx1_eth.st;
    fx1_eth_puts("LOG ETH ");
    fx1_eth_puts(tag);
    kv("link", fx1_eth_link());
    kv("rx", s->rx); kv("tx", s->tx);
    kv("arp", s->arp_req + s->arp_rep); kv("icmp", s->icmp_req); kv("udp", s->udp); kv("ctrl", s->ctrl);
    kv("other", s->other);
    kv("rtp_pkts", s->rtp_pkts); kv("rtp_kB", s->rtp_bytes >> 10);
    kv("rx_err", s->rx_err); kv("tx_err", s->tx_err); kv("bad_csum", s->rx_bad_csum);
    kv("tx_full", s->tx_full_timeout);
    kx("txstat", RD(ETH_DMA_TX_STAT)); kx("rxstat", RD(ETH_DMA_RX_STAT));
    kv("rxdrop", RD(ETH_DMA_RX_DROP_CNT));
    if (fx1_eth.dest_valid) {
        fx1_eth_puts(" dest=");
        fx1_eth_putip(fx1_eth.dest_ip);
        fx1_eth_putc(':');
        fx1_eth_putdec(fx1_eth.dest_port);
    }
    fx1_eth_puts("\r\n");
}

uint32_t fx1_eth_up(uint32_t dma_base, uint32_t ring_len, uint32_t link_wait_ms, fx1_eth_info_t *info)
{
    eth_dev_t *d = &fx1_eth.dev;
    memset(info, 0, sizeof *info);
    fx1_eth.up = 0u;
    d->hal = HAL;
    info->eth_id = RD(ETH_ID);
    info->buildcfg = RD(ETH_DMA_BUILDCFG);
    fx1_eth_puts("LOG ETH up");
    kx("id", info->eth_id);
    kx("buildcfg", info->buildcfg);
    kx("ctrl", RD(ETH_CTRL));
    kx("dma", dma_base);
    kv("ring", ring_len);
    fx1_eth_puts("\r\n");
    if (info->eth_id != FX1_ETH_ID) return FX1_ETH_E_ID;
    if (ring_len < 4u || ring_len > ETH_DRV_MAX_RING || (dma_base & 4095u)) return FX1_ETH_E_CFG;
    /* A MAC left running (a second init, or an image started with BOOT after
     * one that used Ethernet): halt both DMA directions, then put every block
     * back in reset, so eth_init() finds both directions IDLE. */
    if (RD(ETH_CTRL) & 0x10u) {
        WR(ETH_DMA_TX_CTRL, ETH_DMA_TX_CTRL_HALT_REQ_MASK);
        WR(ETH_DMA_RX_CTRL, ETH_DMA_RX_CTRL_HALT_REQ_MASK);
        for (uint32_t t = 0; t < 2000u; t++) {
            if ((RD(ETH_DMA_TX_STAT) & ETH_DMA_TX_STAT_HALTED_MASK) &&
                (RD(ETH_DMA_RX_STAT) & ETH_DMA_TX_STAT_HALTED_MASK)) break;
            fx1_eth_delay_us(1u);
        }
        fx1_eth_puts("LOG ETH reset of a running MAC");
        kx("txstat", RD(ETH_DMA_TX_STAT));
        kx("rxstat", RD(ETH_DMA_RX_STAT));
        fx1_eth_puts("\r\n");
    }
    WR(ETH_CTRL, 0u);
    fx1_eth_delay_us(10u);
    WR(ETH_CTRL, 0x09u);                         /* global + MDIO out of reset */
    uint32_t r = phy_rmii_init(info);
    if (r) {
        fx1_eth_puts("LOG ETH FAIL PHY");
        kx("err", r);
        fx1_eth_puts("\r\n");
        return r;
    }
    const uint32_t ring_bytes = (ring_len * 16u + 4095u) & ~4095u;
    eth_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    memcpy(cfg.mac, fx1_eth.mac, 6);
    cfg.speed100 = 1;
    cfg.phy_addr = FX1_ETH_PHY_ADDR;
    cfg.tx_ring = dma_base;
    cfg.rx_ring = dma_base + ring_bytes;
    cfg.tx_buf = dma_base + 2u * ring_bytes;
    cfg.rx_buf = cfg.tx_buf + ring_len * FX1_ETH_BUF_STRIDE;
    cfg.ring_len = ring_len;
    cfg.buf_stride = FX1_ETH_BUF_STRIDE;
    cfg.rx_lead = 0;
    cfg.filt_ctrl = ETH_FILT_CTRL_BCAST_ACCEPT_MASK;
    cfg.dma_base = 0x80000000u;                  /* DDR window */
    cfg.dma_size = 0x80000000u;
    /* AXI cache attributes of the DMA, before eth_init() starts it: ETH_DMA_AXI_CFG
     * resets to 0 (non-modifiable), and the pulp axi_dw_upsizer (32 -> 512 bits)
     * then forwards the 4-beat descriptor reads and the data bursts as narrow
     * bursts, which the PL DDR4 controller (DDR4_AxiNarrowBurst = false) does not
     * support: the DMA read DES1 from the next 64-byte line (TX NO_FS on the board,
     * 2026-12-01). 0011 (bufferable, modifiable) lets the upsizer widen them, as
     * for the camera writer and the H264 DMA. */
    WR(ETH_DMA_AXI_CFG, FX1_ETH_AXI_CACHE);
    info->axi_cfg = RD(ETH_DMA_AXI_CFG);
    info->drv_err = eth_init(d, &HAL, &cfg);
    if (info->drv_err != ETH_OK) {
        fx1_eth_puts("LOG ETH FAIL eth_init");
        kv("ret", (uint32_t)(-info->drv_err));
        kx("txstat", RD(ETH_DMA_TX_STAT));
        kx("rxstat", RD(ETH_DMA_RX_STAT));
        kx("buildcfg", info->buildcfg);
        fx1_eth_puts("\r\n");
        return FX1_ETH_E_INIT;
    }
    WR(ETH_CSUM_TX_CFG, 0u);                     /* checksums in software (fx1_eth.h) */
    fx1_eth.ring_len = ring_len;
    tx_queued = tx_completed = 0u;
    tx_prev_tail = d->tx_tail;
    fx1_eth.up = 1u;
    const uint64_t t0 = fx1_eth_cycles();
    while (!fx1_eth_link() && fx1_eth_cycles() - t0 < (uint64_t)link_wait_ms * (FX1_ETH_CPU_HZ / 1000u))
        fx1_eth_delay_us(10000u);
    (void)fx1_eth_phy_read(1);
    info->bmsr = fx1_eth_phy_read(1);
    info->aux = fx1_eth_phy_read(28);
    info->link = (info->bmsr & 4u) != 0u;
    info->ctrl = RD(ETH_CTRL);
    fx1_eth_puts("LOG ETH init OK");
    kx("bmsr", info->bmsr);
    kx("aux", info->aux);
    kv("link", info->link);
    kx("ctrl", info->ctrl);
    kx("axi_cfg", info->axi_cfg);
    fx1_eth_puts(" ip=");
    fx1_eth_putip(fx1_eth.ip);
    fx1_eth_puts("\r\n");
    fx1_eth.last_garp = fx1_eth_cycles() - 10ull * FX1_ETH_CPU_HZ - 1u;   /* gratuitous ARP on the first poll */
    return 0u;
}

/* ---- RTP (RFC 6184, packetization-mode 1) ---------------------------------- */
static void rtp_head(uint8_t *p, int marker, uint32_t ts90)
{
    p[0] = 0x80;
    p[1] = (uint8_t)((marker ? 0x80u : 0u) | FX1_ETH_RTP_PT);
    wbe16(p + 2, fx1_eth.rtp_seq++);
    wbe32(p + 4, ts90);
    wbe32(p + 8, fx1_eth.ssrc);
}

uint32_t fx1_rtp_send_nal(const uint8_t *prefix, uint32_t prefix_len, uint32_t addr, uint32_t len,
                          uint32_t ts90, int marker)
{
    if (!fx1_eth_dest_ok()) return FX1_ETH_E_NO_DEST;
    const uint32_t total = prefix_len + len, mtu = fx1_eth.mtu_payload;
    if (total == 0u) return 0u;
    if (prefix_len > sizeof sps || mtu < 64u || mtu > 1458u) return FX1_ETH_E_LEN;
    const uint8_t *dmac = fx1_eth.dest_mac;
    const uint32_t dip = fx1_eth.dest_ip, sport = fx1_eth.src_port, dport = fx1_eth.dest_port;
    uint32_t r = 0u;
    if (total <= mtu) {                          /* single NAL unit packet */
        udp_head(dmac, dip, sport, dport, 12u + total);
        rtp_head(txh + 42, marker, ts90);
        memcpy(txh + 54, prefix, prefix_len);
        r = tx_frame(54u + prefix_len, addr, len);
        if (!r) { fx1_eth.st.rtp_pkts++; fx1_eth.st.rtp_bytes += total; }
    } else {                                     /* FU-A */
        uint8_t hdr;
        if (prefix_len) hdr = prefix[0];
        else fx1_nal_read(addr, &hdr, 1u);
        const uint8_t *pp = prefix_len ? prefix + 1 : 0;
        uint32_t pn = prefix_len ? prefix_len - 1u : 0u;
        uint32_t da = prefix_len ? addr : addr + 1u, dn = prefix_len ? len : len - 1u;
        int first = 1;
        while (!r && pn + dn) {
            const uint32_t chunk = pn + dn < mtu - 2u ? pn + dn : mtu - 2u;
            const int last = chunk == pn + dn;
            udp_head(dmac, dip, sport, dport, 12u + 2u + chunk);
            rtp_head(txh + 42, marker && last, ts90);
            txh[54] = (uint8_t)((hdr & 0xe0u) | 28u);
            txh[55] = (uint8_t)((first ? 0x80u : 0u) | (last ? 0x40u : 0u) | (hdr & 0x1fu));
            const uint32_t take = pn < chunk ? pn : chunk;
            memcpy(txh + 56, pp, take);
            pp += take;
            pn -= take;
            const uint32_t dtake = chunk - take;
            r = tx_frame(56u + take, da, dtake);
            da += dtake;
            dn -= dtake;
            first = 0;
            if (!r) { fx1_eth.st.rtp_pkts++; fx1_eth.st.rtp_fu++; fx1_eth.st.rtp_bytes += 2u + chunk; }
        }
    }
    if (!r) fx1_eth.st.rtp_nals++;
    return r;
}

static void cache_ps(uint8_t *dst, uint32_t *dst_len, const fx1_nal_unit_t *u)
{
    if (u->prefix_len + u->len > sizeof sps) { *dst_len = 0u; return; }
    memcpy(dst, u->prefix, u->prefix_len);
    fx1_nal_read(u->addr, dst + u->prefix_len, u->len);
    *dst_len = u->prefix_len + u->len;
}

void fx1_rtp_note_au(const fx1_nal_unit_t *u, uint32_t n)
{
    for (uint32_t k = 0; k < n; k++) {
        if (u[k].type == 7u) cache_ps(sps, &sps_len, &u[k]);
        if (u[k].type == 8u) cache_ps(pps, &pps_len, &u[k]);
    }
}

uint32_t fx1_rtp_send_au(const fx1_nal_unit_t *u, uint32_t n, uint32_t ts90)
{
    int has_ps = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (u[k].type == 7u) { cache_ps(sps, &sps_len, &u[k]); has_ps = 1; }
        if (u[k].type == 8u) cache_ps(pps, &pps_len, &u[k]);
    }
    uint32_t r = 0u;
    for (uint32_t k = 0; !r && k < n; k++) {
        if (u[k].type == 5u && !has_ps && sps_len && pps_len) {
            r = fx1_rtp_send_nal(sps, sps_len, 0u, 0u, ts90, 0);
            if (!r) r = fx1_rtp_send_nal(pps, pps_len, 0u, 0u, ts90, 0);
            has_ps = 1;
        }
        if (!r) r = fx1_rtp_send_nal(u[k].prefix, u[k].prefix_len, u[k].addr, u[k].len, ts90, k + 1u == n);
    }
    return r;
}
