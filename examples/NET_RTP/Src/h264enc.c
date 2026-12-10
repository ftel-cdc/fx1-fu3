// ---------------------------------------------------------------------------
// NET_RTP: H.264 encoder (SISLAB 2.4.0)
// Encode configuration, encoder reset/init and one frame-by-frame activation.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "proto.h"
#include "h264enc.h"

app_cfg_t cfg;
app_run_t run;
uint32_t h264_perf_cycles;   // PERF_FRAME_CYCLES of the last frame (encoder clock), 0 if not ready

uint32_t slot_addr(uint32_t slot) { return CMB_BASE + slot * cfg.slot_stride; }

static uint32_t wait_idle(void) {
    for (uint32_t i = 0; i < POLL_LIMIT; ++i) {
        if ((h264_read(H264_STAT) & STAT_BUSY) == 0u) return 0u;
    }
    return ERR_BUSY_STUCK;
}

// clear_ref: zero the reference-frame area (3 frames). The CPU writes it one
// word at a time, about 0.6 s for 720p, so a STREAM sequence restart skips it:
// the new sequence starts with an IDR, which reads no reference frame.
static uint32_t encoder_setup(uint32_t clear_ref) {
    h264_write(H264_SCON, 0u);
    io_fence();
    if (wait_idle() != 0u) return ERR_BUSY_STUCK;
    h264_write(H264_SCON, SCON_SRST);
    h264_write(H264_SCON, 0u);
    io_fence();
    if (h264_read(H264_STAT) != 1u) return ERR_RESET;
    h264_write(H264_PERF_STATUS, 1u);
    if (clear_ref) {
        for (uint32_t offset = 0; offset < 3u * cfg.frame_bytes; offset += 4u) write32(REFM_BASE + offset, 0u);
    }
    io_fence();
    h264_write(H264_FMSIZE, (cfg.width << 16) | cfg.height);
    h264_write(H264_DFCON, cfg.dfcon);
    // QP, frame-by-frame mode, fixed enable, GOP N/M (1/1 = I-only).
    h264_write(H264_SPARA0, (cfg.qp << 21) | (1u << 9) | (1u << 8) | (cfg.gop_n << 4) | cfg.gop_m);
    h264_write(H264_SPARA1, (1u << 25) | cfg.frames);
    h264_write(H264_SPARA2, cfg.spara2);
    h264_write(H264_REFM, REFM_BASE);
    io_fence();
    return 0u;
}

uint32_t encoder_init(void) { return encoder_setup(1u); }

// Same configuration, without clearing the reference area (STREAM sequence restart).
uint32_t encoder_restart(void) { return encoder_setup(0u); }

// Encodes one frame from `cmb` into `nal`. Returns 0 and the NAL length.
uint32_t encode_frame(uint32_t index, uint32_t cmb, uint32_t nal, uint32_t final_frame,
                             uint32_t *nal_len, uint32_t *enc_cycles) {
    h264_write(H264_CMB, cmb);
    if (index == 0u || (cfg.flags & CFG_FLAG_NAL_KEEP) == 0u) h264_write(H264_NAL, nal);
    if (index != 0u) h264_write(H264_SPARA1, (1u << 25) | cfg.frames);
    io_fence();
#ifdef NET_RTP_CAM
    const uint64_t t_act = read_cycles();
#endif
    h264_write(H264_SCON, SCON_ECE | (final_frame ? SCON_STOP : 0u));

    const uint32_t expected = (index + 2u) & 0xffffu;
    uint32_t stat = 0u, done = 0u;
    for (uint32_t i = 0; i < POLL_LIMIT; ++i) {
        stat = h264_read(H264_STAT);
        if ((stat & STAT_ERROR) != 0u) break;
        if ((stat & STAT_NORMAL) != 0u && (stat & 0xffffu) == expected) {
            done = 1u;
            break;
        }
    }
    h264_write(H264_SCON, 0u);
    io_fence();
    if ((stat & STAT_ERROR) != 0u) return ERR_STAT_ERROR;
    if (!done) return ERR_TIMEOUT;
    if (wait_idle() != 0u) return ERR_BUSY_STUCK;

    const uint32_t bytes = h264_read(H264_STM_LEN) * 4u;
    const uint32_t limit = (cfg.deliver == DELIVER_STORE ? STORE_GUARD : 4u) * cfg.frame_bytes;
    if (bytes == 0u || bytes > limit) return ERR_NAL_LEN;
#ifdef NET_RTP_CAM
    // The encoder runs on its own clock (190 MHz in the -190mhz image), so its
    // PERF counters are not CPU cycles: report the activation time in mcycle
    // (CPU_CLOCK_HZ), SCON enable to idle, and keep PERF for the logs (one read).
    const uint32_t perf = h264_read(H264_PERF_STATUS);
    h264_perf_cycles = ((perf & 1u) != 0u && (perf >> 16) == ((index + 1u) & 0xffffu))
                       ? h264_read(H264_PERF_CYCLES) : 0u;
    *nal_len = bytes;
    *enc_cycles = (uint32_t)(read_cycles() - t_act);
    return 0u;
#endif
    // PERF snapshot for this frame (ordinal index + 1); not fatal if late.
    uint32_t cycles = 0u;
    for (uint32_t i = 0; i < 100000u; ++i) {
        const uint32_t perf = h264_read(H264_PERF_STATUS);
        if ((perf & 1u) != 0u && (perf >> 16) == ((index + 1u) & 0xffffu)) {
            cycles = h264_read(H264_PERF_CYCLES);
            break;
        }
    }
    *nal_len = bytes;
    *enc_cycles = cycles;
    return 0u;
}
