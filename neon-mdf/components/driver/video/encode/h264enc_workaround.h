/*
 * h264enc_workaround.h - software fixes for known SISLAB H.264 2.4.0 hardware issues.
 *
 * Everything that compensates for an IP bug lives here, separate from the
 * driver core. Each workaround has an ID, a symptom description and an
 * enable flag:
 *   - compile time: H264ENC_WA1_ENABLE / H264ENC_WA2_ENABLE (default 1);
 *   - run time: WA1 by the flags of h264enc_wa1_init(), WA2 by
 *     h264enc_set_workarounds() on the driver context.
 *
 * Known-issue table (README.md has the full list, including the issues
 * that are documented limits rather than bugs):
 *
 *  ID   Symptom                                              Fix
 *  WA1  At some activation boundaries the next frame's start  h264enc_wa1_*: strip the
 *       code and first 3 NAL/slice-header bytes are missing  zeros after the RBSP stop
 *       (zeros at the end of the chunk). Only when the slice bit and restore 00 00 00 01
 *       data ends inside a 32-bit word; then STM_LEN is one  + I 65 88 80 / P 41 9a 00 /
 *       word short. The raw stream loses frames in a decoder B 01 9e 00 (cross-checked
 *       (about 40 % of I frames, also P and B). A word-      with the intact boundaries).
 *       aligned, contiguous or "keep" NAL base does not      Streaming, caller buffers.
 *       avoid it (FX1 board, 2026-11-27).
 *  WA2  Encoder state leaks from one sequence into the next  h264enc_wa2_idle_reset():
 *       unless the idle soft reset is pulsed before the      SCON 0 -> 0x80 -> 0, then
 *       sequence registers are written.                      check STAT == 1. Called by
 *                                                            h264enc_start().
 *  WA3  The NAL DMA writes past the counted end            Requirement: leave at least
 *       (STM_LEN * 4) in about 44 % of activations, broken   H264ENC_NAL_SLACK (1 KiB)
 *       (WA1) or not: exactly 512 bytes (one 128-beat        after every activation's
 *       burst; FX1 board self-test 2026-11-30, 115 of 260    data: h264enc_nal_cap_bytes()
 *       activations, never more). Memory after the chunk     and h264enc_wa3_next_nal()
 *       is corrupted.                                        include it.
 */
#ifndef H264ENC_WORKAROUND_H
#define H264ENC_WORKAROUND_H

#include <stdint.h>

#include "h264enc.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef H264ENC_WA1_ENABLE
#define H264ENC_WA1_ENABLE 1
#endif
#ifndef H264ENC_WA2_ENABLE
#define H264ENC_WA2_ENABLE 1
#endif

/* Workaround IDs (bit masks for h264enc_set_workarounds / ctx->wa_mask). */
#define H264ENC_WA1_NAL_REPAIR   (1u << 0)
#define H264ENC_WA2_IDLE_RESET   (1u << 1)
#define H264ENC_WA_DEFAULT \
    ((H264ENC_WA1_ENABLE ? H264ENC_WA1_NAL_REPAIR : 0u) | (H264ENC_WA2_ENABLE ? H264ENC_WA2_IDLE_RESET : 0u))

/* Enables the workarounds in `mask` on a driver context (others off).
 * Only WA2 acts inside the driver; WA1 is applied by the caller on the
 * output stream (h264enc_wa1_*), ctx->wa_mask just records the choice. */
void h264enc_set_workarounds(struct h264enc_ctx *ctx, uint32_t mask);

/* ======================================================================
 * WA1 - SISLAB NAL packer bug repair (streaming stream assembler).
 *
 * Mechanism (FX1 board + xsim co-simulation; last-word probe, FX1 log
 * logs/20261130_101743_nal_lastword_probe.log): every activation writes, at
 * the end of its chunk, the start code and the first 3 header bytes of the
 * NEXT slice. The output is always whole 32-bit words (STM_LEN * 4).
 *   - Slice data ends on a word boundary: the chunk ends with the full word
 *     00 00 00 01 and the 3 header bytes start the next chunk. Never broken.
 *   - Slice data ends inside a word (start code at byte 1, 2 or 3 of a
 *     word): the chunk ends in zeros after the RBSP stop bit and STM_LEN is
 *     one word short. The last word "01 hh hh hh" is usually written to
 *     memory right after STM_LEN * 4 but not counted (39 of 41 broken
 *     boundaries; the other 2 had a stray word first or no header in the
 *     gap), so "read one more word" is not a reliable fix. The next chunk
 *     starts with header byte 4. (h264enc_debug.h h264enc_dbg_nal_lastword() reports
 *     that word, for diagnosis only.)
 * In a closed GOP the 3 header bytes depend only on the frame type
 * (nal_unit_type/ref_idc, first_mb = 0, slice_type, pps_id = 0, top bits of
 * frame_num, which restarts at every IDR):
 *     I (IDR) 65 88 80     P 41 9a 00     B 01 9e 00
 * The assembler checks every chunk boundary; a broken one is repaired when
 * the previous chunk ends in >= 3 zero bytes and the header bytes learned
 * from intact boundaries of the same frame type agree with the table
 * (a conflict leaves the boundary BAD, bytes unchanged). Only zero bytes may
 * follow an RBSP stop bit, so stripping them is safe.
 *
 * Streaming: each chunk is held until the next one arrives (one frame of
 * latency), then emitted through the callback. h264enc_wa1_finish() emits
 * the last chunk; if the run stopped early (no STOP activation), it first
 * removes the dangling next-slice fragment at its end so the stream
 * decodes cleanly. The end-of-stream NAL after STOP is kept.
 *
 * Buffers: no dynamic memory.
 *   copy mode       hold != NULL: the assembler copies each chunk into the
 *                   caller's hold buffer (hold_cap >= largest chunk, see
 *                   h264enc_wa1_hold_bytes()). The chunk memory may be reused
 *                   right after push() returns (one reusable NAL buffer).
 *   reference mode  hold == NULL: the assembler keeps a pointer; the caller
 *                   keeps the chunk unchanged until the next push()/finish()
 *                   (e.g. all chunks stored in memory, or two NAL buffers).
 * Chunks must be in normal (cacheable or uncached RAM) memory that byte
 * loads can read; on Linux copy device memory out with hal->mem_rd first.
 *
 * Behaviour is byte-identical to the reference implementation verified on
 * the FX1 board samples and in co-simulation (fpga_h264_linux nal.c, a port
 * of assemble() in FX1 scripts/h264/fx1_uart_test.py, made streaming).
 * ====================================================================== */

/* State of the boundary before a pushed chunk. */
enum h264enc_wa1_boundary {
    H264ENC_WA1_FIRST = 0,      /* first chunk, nothing before it */
    H264ENC_WA1_OK = 1,         /* start code present */
    H264ENC_WA1_REPAIRED = 2,   /* start code + header restored */
    H264ENC_WA1_BAD = 3         /* broken, could not be repaired */
};

/* Chunk types for h264enc_wa1_push(). */
#define H264ENC_WA1_TYPE_I   'I'
#define H264ENC_WA1_TYPE_P   'P'
#define H264ENC_WA1_TYPE_B   'B'
#define H264ENC_WA1_TYPE_SPS 'S'   /* first chunk of a later sequence (starts with the SPS) */

/* Flags for h264enc_wa1_init(). */
#define H264ENC_WA1_F_REPAIR  (1u << 0)   /* repair broken boundaries (else only report) */
#define H264ENC_WA1_F_TRIM    (1u << 1)   /* remove a dangling next-slice fragment
                                             (finish, and before a new sequence) */
#define H264ENC_WA1_F_DEFAULT (H264ENC_WA1_F_REPAIR | H264ENC_WA1_F_TRIM)

/* Output callback: return 0, or non-zero on error (sticky wa->error). */
typedef int (*h264enc_emit_fn)(void *ctx, const uint8_t *data, uint32_t len);

struct h264enc_wa1 {
    h264enc_emit_fn emit;
    void *emit_ctx;
    uint32_t flags;
    uint8_t *hold;              /* copy mode buffer, NULL = reference mode */
    uint32_t hold_cap;
    const uint8_t *prev;        /* held chunk */
    uint32_t prev_len;
    uint32_t have_prev;
    /* Header bytes 1..3 learned at intact boundaries per type (I, P, B, S),
     * up to 4 distinct values each. */
    uint8_t seen[4][4][3];
    uint32_t nseen[4];
    uint8_t sps_hdr[3];         /* SPS header bytes of the first chunk */
    uint32_t have_sps;
    /* Counters. */
    uint32_t chunks;            /* chunks pushed */
    uint32_t repaired;          /* boundaries repaired */
    uint32_t bad;               /* broken boundaries left as they are */
    uint32_t trimmed;           /* dangling next-slice fragments removed */
    uint32_t out_bytes;         /* bytes emitted */
    uint32_t needed;            /* largest chunk that did not fit the hold buffer */
    int error;                  /* 0, or the first H264ENC_ERR_* (emit failed,
                                   chunk too large for the hold buffer) */
};

/* Hold buffer size for chunks up to max_chunk_bytes (copy mode). */
uint32_t h264enc_wa1_hold_bytes(uint32_t max_chunk_bytes);

/* flags: H264ENC_WA1_F_*. With H264ENC_WA1_ENABLE = 0 the repair flag is
 * ignored (report only). */
int h264enc_wa1_init(struct h264enc_wa1 *wa, uint8_t *hold, uint32_t hold_cap, uint32_t flags,
                     h264enc_emit_fn emit, void *emit_ctx);

/* Adds the chunk of the next activation; type = frame type of that chunk
 * ('I', 'P', 'B') or 'S' for the first chunk of a later sequence. Returns
 * the state of the boundary before it (enum h264enc_wa1_boundary), or
 * H264ENC_ERR_NOSPACE if the chunk does not fit the hold buffer (it is then
 * emitted unchecked and wa->needed reports the size required). */
int h264enc_wa1_push(struct h264enc_wa1 *wa, const uint8_t *chunk, uint32_t len, char type);

/* Emits the held chunk (without a dangling next-slice fragment, with
 * H264ENC_WA1_F_TRIM). Returns 0 or wa->error. */
int h264enc_wa1_finish(struct h264enc_wa1 *wa);

/* Boundary test used by the assembler (also used by h264enc_debug.c): 1 if a start
 * code with a valid NAL header spans or touches the boundary. */
int h264enc_wa1_boundary_ok(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen);

const char *h264enc_wa1_boundary_name(int boundary);

/* ======================================================================
 * WA2 - idle soft reset before every sequence.
 *
 * Symptom: without it, state of the previous sequence (frame counters,
 * GOP position, DMA pointers) leaks into the next one; STAT keeps the old
 * frame count. Fix: SCON = 0, wait for BUSY = 0, SCON = SRST (0x80),
 * SCON = 0, then STAT must read 1. The SISLAB guide makes the same reset
 * part of its initialization; in co-simulation a second sequence then
 * repeats the first one's cycles and bytes exactly.
 * Returns H264ENC_OK, H264ENC_ERR_BUSY_STUCK or H264ENC_ERR_RESET; *stat
 * (may be NULL) receives STAT after the reset.
 * ====================================================================== */
int h264enc_wa2_idle_reset(const struct h264enc_hal *hal, uint32_t idle_timeout_us, uint32_t *stat);


/* ======================================================================
 * WA3 - NAL DMA overrun after a broken (WA1) activation.
 *
 * Symptom (FX1 board, 2026-11-30): the NAL DMA writes after the counted
 * data. In a broken (WA1) activation the first word there is the uncounted
 * "01 hh hh hh", followed by stale data. Measured by the SDK self-test with a
 * marker over a 4 KiB window (sdk/logs/20261130_142425_sdk_h264enc_board_check):
 * 115 of 260 activations (QCIF/CIF/720p, I and IP) were overrun, broken or
 * not, each time by exactly 512 bytes (one 128-beat burst) and never more.
 * The rest left the memory after the chunk untouched.
 * Requirement (no register fix exists): every NAL destination needs slack
 * after the data it can receive:
 *   - a reused NAL buffer: capacity >= largest chunk + H264ENC_NAL_SLACK
 *     (h264enc_nal_cap_bytes() includes it);
 *   - chunks stored one after another: start the next activation's area at
 *     h264enc_wa3_next_nal() (end + slack, 64-byte aligned), and keep the
 *     slack at the end of the store; never place other live data (REFM, CMB,
 *     tables) right after a NAL area.
 * H264ENC_NAL_SLACK = 1 KiB = one maximum AXI4 burst (256 x 32-bit beats).
 * h264enc_debug.h h264enc_dbg_nal_overrun() measures the overrun with a marker.
 * h264enc_encode_frame() sets H264ENC_FRAME_SLACK_LOW in the frame stats
 * when STM_LEN * 4 + slack exceeds the nal_cap it was given.
 * ====================================================================== */

/* DMA address for the next activation's NAL area after a chunk of
 * nal_bytes at nal_addr: nal_addr + nal_bytes + H264ENC_NAL_SLACK, rounded
 * up to 64 bytes. */
uint32_t h264enc_wa3_next_nal(uint32_t nal_addr, uint32_t nal_bytes);

/* 1 if nal_bytes of data still leave H264ENC_NAL_SLACK bytes in nal_cap. */
int h264enc_wa3_slack_ok(uint32_t nal_bytes, uint32_t nal_cap);

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_WORKAROUND_H */
