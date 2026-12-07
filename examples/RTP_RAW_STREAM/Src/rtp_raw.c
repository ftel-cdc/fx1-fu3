// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: RFC 4175 packetizer (see rtp_raw.h)
// ---------------------------------------------------------------------------
#include "rtp_raw.h"
#include "fx1_eth.h"

static void wbe16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wbe32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

void rtp_raw_init(rtp_raw_t *r, uint32_t width, uint32_t height, uint32_t stride, uint32_t px_per_pkt,
                  uint32_t sport)
{
    *r = (rtp_raw_t){0};
    r->width = width;
    r->height = height;
    r->stride = stride;
    r->px_per_pkt = px_per_pkt;
    r->sport = sport;
    r->pt = RTP_RAW_PT;
    r->ssrc = 0x46583152u;               /* "FX1R" */
}

uint32_t rtp_raw_send_frame(rtp_raw_t *r, uint32_t base, uint32_t ts90, void (*between)(uint32_t k))
{
    uint8_t h[RTP_RAW_HEAD];
    uint32_t k = 0u;
    for (uint32_t y = 0; y < r->height; y++) {
        for (uint32_t x = 0; x < r->width; x += r->px_per_pkt) {
            const uint32_t n = r->width - x < r->px_per_pkt ? r->width - x : r->px_per_pkt;
            const uint32_t len = 3u * n;
            const int last = y + 1u == r->height && x + n == r->width;
            h[0] = 0x80u;
            h[1] = (uint8_t)((last ? 0x80u : 0u) | r->pt);
            wbe16(h + 2, r->seq);
            wbe32(h + 4, ts90);
            wbe32(h + 8, r->ssrc);
            wbe16(h + 12, r->seq >> 16);
            wbe16(h + 14, len);
            wbe16(h + 16, y & 0x7fffu);          /* F = 0 (progressive) */
            wbe16(h + 18, x & 0x7fffu);          /* C = 0 (one line segment) */
            const uint32_t e = fx1_eth_udp_send_ddr(r->sport, h, RTP_RAW_HEAD, base + y * r->stride + 3u * x, len);
            if (e) {
                r->errors++;
                r->last_err = e;
                if (e == FX1_ETH_E_NO_DEST || e == FX1_ETH_E_NOT_UP) return e;
            } else {
                r->seq++;
                r->pkts++;
                r->bytes += len;
            }
            if (between) between(k);
            k++;
        }
    }
    return 0u;
}
