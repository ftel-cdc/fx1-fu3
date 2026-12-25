/*
 * h264enc_split.h - SISLAB H.264 activation chunk -> NAL units in place (WA1, zero copy), for RTP.
 *
 * Ported unchanged in behaviour from fx1_v2_fpga camera_bringup/fw/net_rtp/fx1_nal.{h,c} (board-tested
 * with the FOX ISP -> H.264 -> ETH stream app); names follow h264enc. Use it instead of h264enc_wa1_*
 * when the output must not be copied: neon_video_enc_encode_frame() without an output callback leaves
 * the raw chunk in the output buffer, this splits it and repairs the WA1 boundary with prefix bytes.
 *
 * The SISLAB encoder (frame-by-frame mode) writes one chunk per activation:
 *   first activation of a sequence:  00 00 00 01 SPS  00 00 00 01 PPS
 *                                     00 00 00 01 slice ...
 *   every chunk ends with the start code of the NEXT slice; its first 3
 *   header bytes are the first bytes of the next chunk;
 *   the activation with STOP ends with the end-of-stream NAL 00 00 00 01 0b.
 * One slice per picture (checked on the board captures).
 *
 * SISLAB packer bug (sdk/video/encode/h264enc_workaround.h, WA1): when the
 * slice data does not end on a 32-bit word, the chunk ends in zero bytes
 * after the RBSP stop bit instead of the start code, and the next chunk
 * starts at header byte 4: the start code and 3 header bytes are lost. In a
 * closed GOP those bytes depend only on the frame type:
 *     I (IDR) 65 88 80     P 41 9a 00     B 01 9e 00
 *
 * The SDK assembler holds each chunk until the next one arrives (one frame of
 * latency). Here the decision is taken from the chunk's own tail, so every
 * chunk is turned into NAL units as soon as it is encoded. Tails seen on the
 * board (42 captures, 2026-11-30, fw/tests/host/test_fx1_nal.c):
 *   00 00 00 01 h1 h2 h3        intact; the next chunk starts at header byte 4
 *                               (most common): h1..h3 are carried over
 *   00 00 00 01 h1 h2 h3 h4     intact, one byte more (FX1 board 2026-12-25, QP 36, 1 IDR in 5): the
 *                               next chunk starts at header byte 5; h1..h4 are carried over. Before,
 *                               h4 (00 of an IDR) was lost and the picture did not decode
 *   00 00 00 01                 intact; the next chunk starts with h1 h2 h3
 *   >= 3 zero bytes             broken: the next chunk gets the type header back
 *   00 00 00 01 0b (+ 0s)       end of stream (STOP); the next chunk starts a
 *                               sequence
 * A header that disagrees with the table at an intact boundary disables the
 * repair for that frame type (the SDK's consistency check); such a broken
 * boundary is counted as bad and the slice is sent without its header bytes.
 *
 * Memory: the chunk is read with aligned 32-bit loads (DDR4 on the FPGA,
 * uncached), only the first H264ENC_SPLIT_HEAD and last H264ENC_SPLIT_TAIL
 * bytes. The units point into the chunk memory; restored header bytes are in
 * unit.prefix.
 */
#ifndef H264ENC_SPLIT_H
#define H264ENC_SPLIT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define H264ENC_SPLIT_HEAD      64u   /* SPS + PPS + slice start must be in the first 64 bytes */
#define H264ENC_SPLIT_TAIL      16u
#define H264ENC_SPLIT_MAX_UNITS 4u
#define H264ENC_SPLIT_PREFIX_MAX 4u   /* restored or carried header bytes of a unit */

/* Boundary carried from one chunk to the next. */
#define H264ENC_SPLIT_MODE_SEQ     0u   /* next chunk starts a sequence (SPS first) */
#define H264ENC_SPLIT_MODE_HDR     1u   /* previous chunk ended with 00 00 00 01 */
#define H264ENC_SPLIT_MODE_BROKEN  2u   /* previous chunk ended in zeros (WA1) */
#define H264ENC_SPLIT_MODE_CARRY   3u   /* previous chunk ended with 00 00 00 01 h1 h2 h3 [h4] */

typedef struct {
    uint8_t prefix[H264ENC_SPLIT_PREFIX_MAX]; /* NAL bytes that come before `addr` (restored header) */
    uint8_t prefix_len;
    uint8_t hdr;            /* first NAL byte (nal_ref_idc, nal_unit_type) */
    uint8_t type;           /* nal_unit_type */
    uint32_t addr;          /* rest of the NAL in the chunk memory */
    uint32_t len;
} h264enc_split_unit_t;

typedef struct {
    uint32_t mode;          /* H264ENC_SPLIT_MODE_* for the next chunk */
    uint8_t carry[H264ENC_SPLIT_PREFIX_MAX]; /* H264ENC_SPLIT_MODE_CARRY: first header bytes of the next slice */
    uint8_t carry_len;      /* 3 or 4 */
    uint32_t no_repair;     /* bit per frame type (I, P, B): header disagreed */
    uint32_t chunks;        /* chunks split */
    uint32_t ok;            /* intact boundaries */
    uint32_t carried4;      /* of these: with header byte 4 */
    uint32_t repaired;      /* broken boundaries repaired */
    uint32_t bad;           /* broken boundaries left as they were */
    uint32_t hdr_mismatch;  /* intact boundaries whose header disagreed with the table */
    uint32_t odd_tail;      /* chunks ending in none of the patterns above */
    uint32_t eos;           /* end-of-stream NALs dropped */
    uint32_t no_start;      /* sequence chunks without a start code in the head */
} h264enc_split_t;

void h264enc_split_reset(h264enc_split_t *a);

/* Splits the chunk [addr, addr + len) of one activation. type = 'I', 'P' or
 * 'B' (frame type of this activation); first = 1 for the first activation of
 * a sequence (also forced after an end-of-stream). Returns the number of units
 * written to u[] (0..H264ENC_SPLIT_MAX_UNITS, in stream order). The end-of-stream
 * NAL is not returned. */
uint32_t h264enc_split_chunk(h264enc_split_t *a, uint32_t addr, uint32_t len, char type, int first,
                       h264enc_split_unit_t *u);

/* Copies n bytes at addr (any alignment) to dst with aligned 32-bit loads. */
void h264enc_split_read(uint32_t addr, uint8_t *dst, uint32_t n);

#ifdef __cplusplus
}
#endif

#endif /* H264ENC_SPLIT_H */
