// ---------------------------------------------------------------------------
// NET_RTP: STREAM
// Continuous encode -> NAL split (SISLAB boundary repair) -> RTP/UDP over Ethernet.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "camera.h"
#include "commands.h"
#include "fx1_eth.h"
#include "fx1_nal.h"

// STREAM payload: frames:u32 (0 = until the host sends any byte) flags:u32
// (bit 0: one LOG line per frame) status_ms:u32 (0 = 1000).
// Continuous encode + RTP send with the current CFG (I-only or IP GOP; any
// source). Every activation's chunk is split into NAL units at once
// (fw/eth/fx1_nal.c, with the SISLAB boundary repair) and sent as RTP with
// the 90 kHz capture time; SPS/PPS go before every IDR. Two NAL areas: an
// area is reused only after the MAC has read every packet from it. Without a
// destination (no ETH_CFG dest, no subscriber yet) frames are encoded and
// counted but not sent. The encoder sequence restarts after CFG frames
// (SPARA1 is 16 bits). One "LOG STREAM" line per status period.
// Response: frames, sent, no_dest, bytes, rtp_pkts, repaired, bad, late,
// tx_errors, wall_ms, max_enc_cycles, sequences.
uint32_t stream_host_stop;   // 1: the last STREAM ended on a host byte

void cmd_stream(const uint8_t *p, uint32_t len) {
    stream_host_stop = 0u;
    if (len != 12u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    if (!cfg.valid) { send_response(ERR_NOT_CFG, 0, 0u); return; }
    if (!fx1_eth.up) { send_response(ERR_ETH_NOT_UP, 0, 0u); return; }
    const uint32_t area_bytes = NAL_BYTES / 2u;
    if (!((cfg.gop_m == 1u && cfg.gop_n == 1u) || (cfg.gop_m == 2u && cfg.gop_n == 2u)) ||
        2u * cfg.frame_bytes + 4096u > area_bytes || (cfg.flags & CFG_FLAG_NAL_KEEP) != 0u) {
        send_response(ERR_BAD_CFG, 0, 0u);
        return;
    }
    const uint32_t total = get_u32(p), sflags = get_u32(p + 4);
    const uint32_t status_ms = get_u32(p + 8) ? get_u32(p + 8) : 1000u;
    const uint32_t status_cycles = status_ms * (CPU_CLOCK_HZ / 1000u);

    uint32_t result = encoder_init();
    if (result == 0u && cfg.source == SRC_CAMERA) result = cam_writer_start();
    fx1_nal_asm_t as;
    fx1_nal_reset(&as);
    fx1_eth.sx_streaming = 1u;
    fx1_eth.sx_width = cfg.width;
    fx1_eth.sx_height = cfg.height;
    fx1_eth.sx_fps_milli = cfg.fps_milli;
    fx1_eth.sx_frames = 0u;
    uart_puts("LOG STREAM start ");
    uart_dec(cfg.width); uart_putc('x'); uart_dec(cfg.height);
    uart_puts(" fps_milli="); uart_dec(cfg.fps_milli);
    uart_puts(" qp="); uart_dec(cfg.qp);
    uart_puts(cfg.gop_m == 1u ? " gop=I" : " gop=IP");
    uart_puts(" source="); uart_dec(cfg.source);
    uart_puts(" frames="); uart_dec(total);
    uart_puts(" seq="); uart_dec(cfg.frames);
    uart_puts(fx1_eth_dest_ok() ? " dest=yes" : " dest=waiting");
    uart_puts("\r\n");

    const uint64_t t0 = read_cycles();
    uint64_t next = t0, t_status = t0, t_prev_cap = t0;
    uint32_t mark[2] = {fx1_eth_tx_mark(), fx1_eth_tx_mark()};
    uint32_t ts90 = 0u, ts_rem = 0u, seq_i = 0u, done = 0u, sent = 0u, no_dest = 0u, txerr = 0u;
    uint32_t late = 0u, bytes_total = 0u, max_cycles = 0u, sequences = 1u;
    uint32_t w_frames = 0u, w_bytes = 0u, w_pkts0 = fx1_eth.st.rtp_pkts, w_cycles = 0u;
    while (result == 0u && (total == 0u || done < total)) {
        if (uart_rx_ready()) {   // any host byte stops the stream
            (void)uart_getc_timeout(1u);
            stream_host_stop = 1u;
            break;
        }
        if (cfg.period_cycles != 0u) {
            while (read_cycles() < next) fx1_eth_poll();
        } else {
            fx1_eth_poll();
        }
        const uint64_t t_cap = read_cycles();
        uint32_t cmb = slot_addr(done % cfg.slots);
        if (cfg.source == SRC_CAMERA) {
            result = cam_frame(&cmb);
            if (result != 0u) break;
        }
        const uint32_t area = done & 1u;
        const uint32_t nal = NAL_BASE + area * area_bytes;
        if (fx1_eth_tx_wait(mark[area], 500000u) != 0u) { result = ERR_ETH_TX; break; }
        uint32_t bytes = 0u, cycles = 0u;
        result = encode_frame(seq_i, cmb, nal, seq_i + 1u == cfg.frames, &bytes, &cycles);
        if (result != 0u) break;
        // 90 kHz from mcycle (100 MHz): ts += delta * 9 / 10000, remainder kept.
        uint32_t delta = (uint32_t)(t_cap - t_prev_cap);
        if (delta > 400000000u) delta = 400000000u;
        t_prev_cap = t_cap;
        const uint32_t acc = ts_rem + delta * 9u;
        ts90 += acc / 10000u;
        ts_rem = acc % 10000u;
        const char type = (cfg.gop_m == 1u || (seq_i & 1u) == 0u) ? 'I' : 'P';
        fx1_nal_unit_t u[FX1_NAL_MAX_UNITS];
        const uint32_t n = fx1_nal_split(&as, nal, bytes, type, seq_i == 0u, u);
        if (fx1_eth_dest_ok()) {
            if (fx1_rtp_send_au(u, n, ts90) == 0u) sent++;
            else txerr++;
        } else {
            fx1_rtp_note_au(u, n);   // SPS/PPS for the first IDR sent to a later subscriber
            no_dest++;
        }
        mark[area] = fx1_eth_tx_mark();
        const uint64_t t_done = read_cycles();
        if (cfg.period_cycles != 0u) {
            next += cfg.period_cycles;
            if (t_done > next) { late++; next = t_done; }   // do not try to catch up
        }
        done++;
        bytes_total += bytes;
        if (cycles > max_cycles) max_cycles = cycles;
        w_frames++;
        w_bytes += bytes;
        w_cycles += cycles / 1000u;   // units of 10 us
        fx1_eth.sx_frames = done;
        if ((sflags & 1u) != 0u) {
            uart_puts("LOG F"); uart_dec(done - 1u);
            uart_puts(" bytes="); uart_dec(bytes);
            uart_puts(" units="); uart_dec(n);
            uart_puts(" cyc="); uart_dec(cycles);
            uart_puts("\r\n");
        }
        if (++seq_i == cfg.frames) {   // new sequence: SPS/PPS/IDR again
            seq_i = 0u;
            sequences++;
            h264_write(H264_SCON, 0u);
            result = encoder_restart();   // no reference clear: a short sequence must not stall
        }
        if (t_done - t_status >= status_cycles) {
            const uint32_t ms = (uint32_t)((t_done - t_status) / (CPU_CLOCK_HZ / 1000u));
            uart_puts("LOG STREAM t="); uart_dec((uint32_t)((t_done - t0) / CPU_CLOCK_HZ));
            uart_puts(" frames="); uart_dec(done);
            uart_puts(" fps_x10="); uart_dec(ms ? w_frames * 10000u / ms : 0u);
            uart_puts(" kbps="); uart_dec(ms ? w_bytes * 8u / ms : 0u);
            uart_puts(" pkts="); uart_dec(fx1_eth.st.rtp_pkts - w_pkts0);
            uart_puts(" enc_ms="); uart_dec(w_frames ? w_cycles / w_frames / 100u : 0u);
            uart_puts(" sent="); uart_dec(sent);
            uart_puts(" no_dest="); uart_dec(no_dest);
            uart_puts(" late="); uart_dec(late);
            uart_puts(" rep="); uart_dec(as.repaired);
            uart_puts(" bad="); uart_dec(as.bad + as.odd_tail);
            uart_puts(" txerr="); uart_dec(txerr + fx1_eth.st.tx_err);
            uart_puts(" txfull="); uart_dec(fx1_eth.st.tx_full_timeout);
            uart_puts(" link="); uart_dec(fx1_eth_link());
#ifdef NET_RTP_CAM
            uart_puts(" perf="); uart_dec(h264_perf_cycles);
            if (cfg.source == SRC_CAMERA) cam_log_stats();
#endif
            if (fx1_eth_dest_ok()) {
                uart_puts(" dest=");
                fx1_eth_putip(fx1_eth.dest_ip);
                uart_putc(':');
                uart_dec(fx1_eth.dest_port);
            }
            uart_puts("\r\n");
            t_status = t_done;
            w_frames = w_bytes = w_cycles = 0u;
            w_pkts0 = fx1_eth.st.rtp_pkts;
        }
    }
    h264_write(H264_SCON, 0u);
    (void)fx1_eth_tx_wait(fx1_eth_tx_mark(), 100000u);
    fx1_eth.sx_streaming = 0u;
    const uint32_t wall_ms = (uint32_t)((read_cycles() - t0) / (CPU_CLOCK_HZ / 1000u));
    if (result != 0u) {
        log_field("LOG STREAM FAIL ", result);
        log_field(" STAT=", h264_read(H264_STAT));
        uart_puts("\r\n");
    }
    fx1_eth_log_status("stream end");
    const uint32_t words[12] = {done, sent, no_dest, bytes_total, fx1_eth.st.rtp_pkts, as.repaired,
                                as.bad + as.odd_tail, late, txerr, wall_ms, max_cycles, sequences};
    send_response(result, words, 12u);
}
