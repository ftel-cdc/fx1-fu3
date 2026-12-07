// ---------------------------------------------------------------------------
// RTP_RAW_STREAM: FOX ISP CH2 RGB888 -> RFC 4175 RTP/UDP over Ethernet
//
// UART app for the camera_bringup image xilinx-isp-h264-eth: "load" it
// (XMODEM, tools/fx1_app_load.py), then "run app". The resident firmware has
// already started the IMX274, the CSI-2 RX and the ISP input.
//
//   1. Ethernet up (VSC8531 RMII, FTEL MAC, ETH_DMA_AXI_CFG = 0x33), fixed
//      destination DEST_IP:DEST_PORT (ARP, retried every second).
//   2. ISP CH2 = packed RGB888 RGB_WIDTH x RGB_HEIGHT, only CH2 enabled.
//   3. Two frame buffers: while frame n is sent from one, frame n + 1 is
//      captured into the other. A buffer is captured into again only after
//      the MAC has read every packet of it (fx1_eth_tx_wait).
//   4. Any UART byte (or RAW_FRAMES frames) stops; the ISP registers are put
//      back and main() returns to the resident firmware.
// One "LOG RAW" line per second: frames captured/sent, fps, Mbit/s, errors.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "fx1_eth.h"
#include "isp_rgb.h"
#include "rtp_raw.h"

#ifndef PKT_PIXELS
#define PKT_PIXELS 320u                 /* 960-byte payload, 2 packets per 640-pixel line */
#endif
_Static_assert(42u + RTP_RAW_HEAD + 3u * PKT_PIXELS <= 1514u, "packet exceeds the Ethernet MTU");
_Static_assert(RGB_BYTES <= RGB_BUF_STRIDE, "RGB frame exceeds its buffer");
_Static_assert((RGB_STRIDE & 15u) == 0u, "CH2 stride must be a multiple of the AXI bus bytes");

#define APP_VERSION 1u

static rtp_raw_t rtp;

static struct {
    uint32_t captured, sent, skipped, isp_err, tx_wait_timeout;
    uint64_t t_start, t_log;
    uint32_t log_captured, log_sent, log_bytes, log_pkts;
} st;

static uint32_t ts90_of(uint64_t cycles) { return (uint32_t)(cycles * 9u / 10000u); }

static void between_packets(uint32_t k)
{
    isp_rgb_service();                       /* stop input admission once the next frame starts */
    if ((k & 31u) == 31u) fx1_eth_poll();    /* ARP / ping / status, transmit reclaim */
}

static void log_tick(int force)
{
    const uint64_t now = fx1_eth_cycles();
    const uint64_t dt = now - st.t_log;
    if (!force && dt < SYS_HZ) return;
    const uint32_t dc = st.captured - st.log_captured, ds = st.sent - st.log_sent;
    const uint32_t db = rtp.bytes - st.log_bytes, dp = rtp.pkts - st.log_pkts;
    const uint32_t ms = (uint32_t)(dt / (SYS_HZ / 1000u));
    const uint32_t fps_milli = ms ? (uint32_t)((uint64_t)ds * 1000000u / ms) : 0u;
    uart_puts("LOG RAW");
    uart_kv("t_ms", (uint32_t)((now - st.t_start) / (SYS_HZ / 1000u)));
    uart_kv("captured", st.captured);
    uart_kv("sent", st.sent);
    uart_kv("fps_milli", fps_milli);
    uart_kv("cap_fps_milli", ms ? (uint32_t)((uint64_t)dc * 1000000u / ms) : 0u);
    uart_kv("kbps", ms ? (uint32_t)((uint64_t)db * 8u / ms) : 0u);
    uart_kv("pkts", dp);
    uart_kv("tx_err", rtp.errors);
    uart_kv("tx_full", fx1_eth.st.tx_full_timeout);
    uart_kv("skipped", st.skipped);
    uart_kv("isp_err", st.isp_err);
    uart_kv("isp_in", isp_rgb.in_frames);
    uart_kv("isp_out", isp_rgb.out_frames);
    uart_kx("stream_err", isp_rgb.last_stream_error);
    uart_kv("dest", fx1_eth_dest_ok());
    uart_puts("\r\n");
    fx1_eth.sx_fps_milli = fps_milli;
    st.t_log = now;
    st.log_captured = st.captured;
    st.log_sent = st.sent;
    st.log_bytes = rtp.bytes;
    st.log_pkts = rtp.pkts;
}

static uint32_t stream(void)
{
    const uint32_t buf[2] = {RGB_BUF_BASE, RGB_BUF_BASE + RGB_BUF_STRIDE};
    const volatile uint32_t max_frames = RAW_FRAMES;   /* volatile: no "always true" warning for 0 */
    uint32_t mark[2] = {fx1_eth_tx_mark(), fx1_eth_tx_mark()};
    uint32_t cur = 0u, consecutive = 0u, ret = 0u;
    st.t_start = st.t_log = fx1_eth_cycles();
    uint32_t r = isp_rgb_arm(buf[cur]);
    if (r) return r;
    fx1_eth.sx_streaming = 1u;
    for (;;) {
        if (uart_getc_nb() >= 0) {
            uart_puts("LOG RAW stop (UART key)\r\n");
            break;
        }
        if (max_frames != 0u && st.sent >= max_frames) break;
        r = isp_rgb_poll();
        if (r == 0u) {                       /* capture in progress */
            fx1_eth_poll();
            log_tick(0);
            continue;
        }
        if (r != 1u) {                       /* ISP error: log, capture again into the same buffer */
            st.isp_err++;
            uart_puts("LOG RAW ISP error");
            uart_kx("err", r);
            uart_kv("in", isp_rgb.in_frames);
            uart_kv("out", isp_rgb.out_frames);
            uart_kx("stream_err", isp_rgb.last_stream_error);
            uart_kx("dma_err", isp_rgb.last_dma_error);
            uart_puts("\r\n");
            if (++consecutive >= 5u) { ret = r; break; }
            r = isp_rgb_arm(buf[cur]);
            if (r) { ret = r; break; }
            continue;
        }
        consecutive = 0u;
        st.captured++;
        const uint32_t ts = ts90_of(fx1_eth_cycles());
        const uint32_t nxt = cur ^ 1u;
        if (fx1_eth_tx_wait(mark[nxt], 500000u)) st.tx_wait_timeout++;
        r = isp_rgb_arm(buf[nxt]);           /* next frame while this one is sent */
        if (r) { ret = r; break; }
        if (fx1_eth_dest_ok() && rtp_raw_send_frame(&rtp, buf[cur], ts, between_packets) == 0u) {
            st.sent++;
        } else {
            st.skipped++;                    /* no ARP answer from the destination yet */
        }
        mark[cur] = fx1_eth_tx_mark();
        fx1_eth.sx_frames = st.sent;
        cur = nxt;
        log_tick(0);
    }
    (void)fx1_eth_tx_wait(fx1_eth_tx_mark(), 500000u);
    fx1_eth.sx_streaming = 0u;
    log_tick(1);
    return ret;
}

int main(void)
{
    st = (typeof(st)){0};
    uart_puts("\r\nLOG RTP_RAW_STREAM v");
    uart_dec(APP_VERSION);
    uart_puts(": FOX ISP CH2 RGB888 ");
    uart_dec(RGB_WIDTH);
    uart_putc('x');
    uart_dec(RGB_HEIGHT);
#ifdef RGB_CROP
    uart_puts(" (centre crop)");
#else
    uart_puts(" (scaled, preset ");
    uart_dec(RGB_PRESET);
    uart_putc(')');
#endif
    uart_puts(" -> RFC 4175 RTP/UDP ");
    fx1_eth_defaults();
    fx1_eth_putip(fx1_eth.ip);
    uart_putc(':');
    uart_dec(SRC_PORT);
    uart_puts(" -> ");
    fx1_eth_putip(DEST_IP);
    uart_putc(':');
    uart_dec(DEST_PORT);
    uart_kv("pkt_px", PKT_PIXELS);
    uart_kv("frames", RAW_FRAMES);
    uart_puts(" (any UART key stops)\r\n");

    fx1_eth_info_t info;
    uint32_t r = fx1_eth_up(ETH_DMA_BASE, ETH_RING_LEN, 3000u, &info);
    if (r) {
        uart_puts("LOG RAW FAIL eth_up");
        uart_kx("err", r);
        uart_puts("\r\n");
        return (int)r;
    }
    fx1_eth.dest_lock = 1u;
    fx1_eth_set_dest(DEST_IP, DEST_PORT);
    if (DEST_IP != 0xffffffffu) {
        r = fx1_eth_arp_resolve(DEST_IP, 3000000u);
        uart_puts(r ? "LOG ETH destination ARP: no answer yet (retried every second)\r\n"
                    : "LOG ETH destination ARP: resolved\r\n");
    }
    fx1_eth.sx_width = RGB_WIDTH;
    fx1_eth.sx_height = RGB_HEIGHT;

    r = isp_rgb_open();
    if (r) {
        uart_puts("LOG RAW FAIL isp_rgb_open");
        uart_kx("err", r);
        uart_puts("\r\n");
        return (int)r;
    }
    rtp_raw_init(&rtp, RGB_WIDTH, RGB_HEIGHT, RGB_STRIDE, PKT_PIXELS, SRC_PORT);
    r = stream();
    isp_rgb_close();
    fx1_eth_log_status("end");
    uart_puts("LOG RAW end");
    uart_kv("captured", st.captured);
    uart_kv("sent", st.sent);
    uart_kv("pkts", rtp.pkts);
    uart_kv("tx_err", rtp.errors);
    uart_kx("last_tx_err", rtp.last_err);
    uart_kv("isp_err", st.isp_err);
    uart_kv("tx_wait_timeout", st.tx_wait_timeout);
    uart_kv("recoveries", isp_rgb.recoveries);
    uart_kx("ret", r);
    uart_puts("\r\n");
    return (int)r;
}
