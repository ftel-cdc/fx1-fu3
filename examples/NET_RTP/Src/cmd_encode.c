// ---------------------------------------------------------------------------
// NET_RTP: encode commands
// CFG, PATTERN, START (encode run, store or UART stream) and DUMP.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"
#include "uart.h"
#include "proto.h"
#include "h264enc.h"
#include "pattern.h"
#include "camera.h"
#include "commands.h"

// CFG payload: width:u16 height:u16 fps_milli:u32 frames:u32 qp:u8 source:u8
//              deliver:u8 slots:u8 dfcon:u32 spara2:u32 flags:u32  (28 bytes)
void cmd_cfg(const uint8_t *p, uint32_t len) {
    cfg.valid = 0u;
    if (len != 28u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    const uint32_t w = get_u16(p), h = get_u16(p + 2);
    const uint32_t fps_milli = get_u32(p + 4), frames = get_u32(p + 8);
    const uint32_t qp = p[12], source = p[13], deliver = p[14], slots = p[15];
    const uint32_t frame_bytes = w * h * 3u / 2u;
    const uint32_t stride = (frame_bytes + 4095u) & ~4095u;
    uint32_t error = 0u;
    if (w < 64u || h < 64u || (w & 15u) != 0u || (h & 15u) != 0u || w > MAX_WIDTH || h > MAX_HEIGHT) error = 1u;
    if (frames == 0u || frames > MAX_FRAMES || qp > 51u || slots == 0u) error = 1u;
    if (source > SRC_CAMERA || deliver > DELIVER_STORE) error = 1u;
    if (!error && (3u * frame_bytes > REFM_BYTES || slots > CMB_BYTES / stride)) error = 1u;
    if (!error && deliver == DELIVER_STREAM && 4u * frame_bytes > NAL_BYTES) error = 1u;
    if (!error && deliver == DELIVER_STORE &&
        16u * frames + 64u + STORE_GUARD * frame_bytes > STORE_BYTES) error = 1u;
    if (error) {
        const uint32_t words[2] = {CMB_BYTES / (stride ? stride : 1u), MAX_WIDTH << 16 | MAX_HEIGHT};
        send_response(ERR_BAD_CFG, words, 2u);
        return;
    }
    if (deliver == DELIVER_STORE && STORE_BYTES == 0u) { send_response(ERR_NO_STORE, 0, 0u); return; }
    if (!ddr_ready()) { send_response(ERR_DDR_NOT_READY, 0, 0u); return; }
    /* A live camera has no future frames: I-only/IP encode the latest slot
     * (>= 4 slots); B frames (GOP M > 2) are captured at their display time and
     * encoded later (cam_capture_slot), which needs a larger ring (>= 16). */
#ifdef NET_RTP_CAM
    /* camera_bringup writer: two fixed 1920x1080 slots, so no B frames, and the
     * coded picture is 1920 wide and at most 1088 rows (camera_xv.c). */
    if (source == SRC_CAMERA && (w != XV_WIDTH || h > XV_HEIGHT + 8u || CFG_GOP_M(get_u32(p + 24)) > 2u)) {
        send_response(ERR_BAD_CFG, 0, 0u);
        return;
    }
#else
    if (source == SRC_CAMERA && (slots < 4u || (CFG_GOP_M(get_u32(p + 24)) > 2u && slots < 16u))) {
        send_response(ERR_BAD_CFG, 0, 0u);
        return;
    }
#endif
    cfg.width = w;
    cfg.height = h;
    cfg.frame_bytes = frame_bytes;
    cfg.slot_stride = stride;
    cfg.slots = slots;
    cfg.fps_milli = fps_milli;
    cfg.frames = frames;
    cfg.qp = qp;
    cfg.source = source;
    cfg.deliver = deliver;
    cfg.dfcon = get_u32(p + 16);
    cfg.spara2 = get_u32(p + 20);
    cfg.flags = get_u32(p + 24);
    cfg.gop_m = CFG_GOP_M(cfg.flags) ? CFG_GOP_M(cfg.flags) : 1u;
    cfg.gop_n = CFG_GOP_N(cfg.flags) ? CFG_GOP_N(cfg.flags) : 1u;
    if (!((cfg.gop_m == 1u && cfg.gop_n == 1u) || (cfg.gop_m >= 2u && cfg.gop_n == 2u)) ||
        (cfg.gop_m > 1u && ((cfg.flags & CFG_FLAG_ORDER) == 0u || frames > MAX_ORDER_FRAMES))) {
        send_response(ERR_BAD_CFG, 0, 0u);
        return;
    }
    cfg.period_cycles = 0u;
    if (fps_milli != 0u && (cfg.flags & CFG_FLAG_NOPACE) == 0u) {
        // CPU_CLOCK_HZ * 1000 / fps_milli without 64-bit division.
        cfg.period_cycles = (CPU_CLOCK_HZ / fps_milli) * 1000u +
                            ((CPU_CLOCK_HZ % fps_milli) * 1000u) / fps_milli;
    }
    cfg.valid = 1u;
    // The camera writer enabled by an earlier camera run keeps writing camera
    // frames into the CMB slots (with the old geometry), so a following
    // PATTERN or load run would encode camera data. Stop it before the host
    // fills the slots; START restarts it for a camera run. Not gated on
    // cam.ready: the writer may have been started by the firmware that ran
    // before a BOOT.
    cam_writer_stop();
    delay_us(20000u);
    const uint32_t words[5] = {frame_bytes, stride, CMB_BASE, CMB_BYTES / stride, cfg.period_cycles};
    send_response(0u, words, 5u);
}

void cmd_pattern(void) {
    if (!cfg.valid) { send_response(ERR_NOT_CFG, 0, 0u); return; }
    const uint64_t t0 = read_cycles();
    for (uint32_t k = 0; k < cfg.slots; ++k) pattern_frame(slot_addr(k), k);
    const uint32_t cycles = (uint32_t)(read_cycles() - t0);
    send_response(0u, &cycles, 1u);
}

uint32_t store_table(uint32_t frame) { return STORE_BASE + 16u * frame; }

void cmd_start(void) {
    if (!cfg.valid) { send_response(ERR_NOT_CFG, 0, 0u); return; }
    run.frames_done = 0u;
    run.total_bytes = 0u;
    run.max_cycles = 0u;
    run.late = 0u;
    run.store_used = 0u;
    run.sum_cycles_lo = 0u;
    run.sum_cycles_hi = 0u;

    uint32_t result = encoder_init();
    if (result == 0u && cfg.source == SRC_CAMERA) result = cam_writer_start();
    cap.next = 0u;
    cap.late = 0u;
    const int cam_b = cfg.source == SRC_CAMERA && cfg.gop_m > 2u;
    uart_puts("LOG START ");
    uart_dec(cfg.width); uart_putc('x'); uart_dec(cfg.height);
    uart_puts(" frames="); uart_dec(cfg.frames);
    uart_puts(" fps_milli="); uart_dec(cfg.fps_milli);
    uart_puts(" qp="); uart_dec(cfg.qp);
    uart_puts(" period="); uart_dec(cfg.period_cycles);
    uart_puts("\r\n");

    const uint64_t t0 = read_cycles();
    uint64_t next = t0;
    uint32_t store_ptr = STORE_BASE + ((16u * cfg.frames + 63u) & ~63u);
    for (uint32_t i = 0; result == 0u && i < cfg.frames; ++i) {
        if (uart_rx_ready()) {   // any host byte aborts the run
            (void)uart_getc_timeout(1u);
            result = ERR_ABORTED;
            break;
        }
        if (cfg.period_cycles != 0u && !cam_b) {
            while (read_cycles() < next) {}
        }
        const uint64_t t_start = read_cycles();
        // Inter GOPs encode out of display order: the host's table gives the
        // display index of activation i; source frames loop over the slots.
        uint32_t display = i;
        if ((cfg.flags & CFG_FLAG_ORDER) != 0u) {
            const uint32_t word = read32(STAGING_BASE + 4u * (i / 2u));
            display = (i & 1u) ? (word >> 16) : (word & 0xffffu);
        }
        uint32_t cmb = slot_addr(display % cfg.slots);
        uint32_t cap_late = 0u;
        if (cfg.source == SRC_CAMERA && cam_b) {
            const uint32_t late0 = cap.late;
            uint32_t slot = 0u;
            result = cam_capture_slot(display, t0, &slot);
            if (result != 0u) break;
            cap_late = cap.late - late0;
            cmb = slot_addr(slot);
        } else if (cfg.source == SRC_CAMERA) {
            result = cam_frame(&cmb);   // latest complete camera frame, kept until the next call
            if (result != 0u) break;
        }
        uint32_t nal = NAL_BASE;
        if (cfg.deliver == DELIVER_STORE) {
            if (store_ptr - STORE_BASE > STORE_BYTES - STORE_GUARD * cfg.frame_bytes) {
                result = ERR_STORE_FULL;   // frames_done frames are stored and can be dumped
                break;
            }
            nal = store_ptr;
        }
        uint32_t bytes = 0u, cycles = 0u;
        result = encode_frame(i, cmb, nal, i + 1u == cfg.frames, &bytes, &cycles);
        if (result != 0u) break;
        const uint64_t t_done = read_cycles();
        uint32_t flags = 0u;
        if (cfg.period_cycles != 0u && !cam_b) {
            next += cfg.period_cycles;
            if (t_done > next) { flags |= FRAME_FLAG_LATE; run.late++; }
        }
        if (cap_late != 0u) { flags |= FRAME_FLAG_LATE; run.late++; }
        const uint32_t ts_start = (uint32_t)((t_start - t0) >> TS_SHIFT);
        const uint32_t ts_done = (uint32_t)((t_done - t0) >> TS_SHIFT);
        run.frames_done = i + 1u;
        run.total_bytes += bytes;
        if (cycles > run.max_cycles) run.max_cycles = cycles;
        const uint32_t lo = run.sum_cycles_lo + cycles;
        run.sum_cycles_hi += lo < run.sum_cycles_lo;
        run.sum_cycles_lo = lo;
        if (cfg.deliver == DELIVER_STORE) {
            write32(store_table(i) + 0u, store_ptr);
            write32(store_table(i) + 4u, bytes);
            write32(store_table(i) + 8u, cycles);
            write32(store_table(i) + 12u, ts_done);  // table: addr, bytes, cycles, t_done
            store_ptr += (cfg.flags & (CFG_FLAG_NAL_CONTIG | CFG_FLAG_NAL_KEEP)) ? bytes : ((bytes + 63u) & ~63u);
            run.store_used = store_ptr - STORE_BASE;
        } else {
            send_frame(i, nal, bytes, cycles, ts_start, ts_done, flags);
        }
        if ((cfg.flags & CFG_FLAG_VERBOSE) != 0u) {
            uart_puts("LOG F"); uart_dec(i);
            uart_puts(" bytes="); uart_dec(bytes);
            uart_puts(" cyc="); uart_dec(cycles);
            if (flags & FRAME_FLAG_LATE) uart_puts(" LATE");
            uart_puts("\r\n");
        }
    }
    h264_write(H264_SCON, 0u);
    const uint32_t wall = (uint32_t)((read_cycles() - t0) >> TS_SHIFT);
    write32(STATUS_ADDR, result == 0u ? STATUS_PASS : result);
    if (result != 0u) {
        log_field("LOG START FAIL ", result);
        log_field(" STAT=", h264_read(H264_STAT));
        uart_puts("\r\n");
    }
    const uint32_t words[8] = {run.frames_done, run.total_bytes, run.sum_cycles_lo, run.sum_cycles_hi,
                               run.max_cycles, run.late, wall, run.store_used};
    send_response(result, words, 8u);
}

void cmd_dump(const uint8_t *p, uint32_t len) {
    if (len != 8u) { send_response(ERR_BAD_LEN, 0, 0u); return; }
    if (STORE_BYTES == 0u) { send_response(ERR_NO_STORE, 0, 0u); return; }
    const uint32_t first = get_u32(p), count = get_u32(p + 4);
    if (first > run.frames_done || count > run.frames_done - first) { send_response(ERR_BAD_CFG, 0, 0u); return; }
    for (uint32_t i = first; i < first + count; ++i) {
        const uint32_t t = store_table(i);
        send_frame(i, read32(t), read32(t + 4u), read32(t + 8u), 0u, read32(t + 12u), 0u);
    }
    send_response(0u, &count, 1u);
}
