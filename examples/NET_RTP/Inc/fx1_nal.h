/*
 * fx1_nal.h - SISLAB H.264 activation chunk -> NAL units, for RTP streaming.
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
 *   00 00 00 01                 intact; the next chunk starts with h1 h2 h3
 *   >= 3 zero bytes             broken: the next chunk gets the type header back
 *   00 00 00 01 0b (+ 0s)       end of stream (STOP); the next chunk starts a
 *                               sequence
 * A header that disagrees with the table at an intact boundary disables the
 * repair for that frame type (the SDK's consistency check); such a broken
 * boundary is counted as bad and the slice is sent without its header bytes.
 *
 * Memory: the chunk is read through fx1_nal_read() (platform, any alignment),
 * only the first FX1_NAL_HEAD and last FX1_NAL_TAIL bytes. The units point into
 * the chunk memory; restored header bytes are in unit.prefix.
 */
#ifndef FX1_NAL_H
#define FX1_NAL_H

#include <stdint.h>

#define FX1_NAL_HEAD      64u   /* SPS + PPS + slice start must be in the first 64 bytes */
#define FX1_NAL_TAIL      16u
#define FX1_NAL_MAX_UNITS 4u

/* Boundary carried from one chunk to the next. */
#define FX1_NAL_MODE_SEQ     0u   /* next chunk starts a sequence (SPS first) */
#define FX1_NAL_MODE_HDR     1u   /* previous chunk ended with 00 00 00 01 */
#define FX1_NAL_MODE_BROKEN  2u   /* previous chunk ended in zeros (WA1) */
#define FX1_NAL_MODE_CARRY   3u   /* previous chunk ended with 00 00 00 01 h1 h2 h3 */

typedef struct {
    uint8_t prefix[3];      /* NAL bytes that come before `addr` (restored header) */
    uint8_t prefix_len;
    uint8_t hdr;            /* first NAL byte (nal_ref_idc, nal_unit_type) */
    uint8_t type;           /* nal_unit_type */
    uint32_t addr;          /* rest of the NAL in the chunk memory */
    uint32_t len;
} fx1_nal_unit_t;

typedef struct {
    uint32_t mode;          /* FX1_NAL_MODE_* for the next chunk */
    uint8_t carry[3];       /* FX1_NAL_MODE_CARRY: header bytes 1..3 of the next slice */
    uint32_t no_repair;     /* bit per frame type (I, P, B): header disagreed */
    uint32_t chunks;        /* chunks split */
    uint32_t ok;            /* intact boundaries */
    uint32_t repaired;      /* broken boundaries repaired */
    uint32_t bad;           /* broken boundaries left as they were */
    uint32_t hdr_mismatch;  /* intact boundaries whose header disagreed with the table */
    uint32_t odd_tail;      /* chunks ending in none of the patterns above */
    uint32_t eos;           /* end-of-stream NALs dropped */
    uint32_t no_start;      /* sequence chunks without a start code in the head */
} fx1_nal_asm_t;

void fx1_nal_reset(fx1_nal_asm_t *a);

/* Splits the chunk [addr, addr + len) of one activation. type = 'I', 'P' or
 * 'B' (frame type of this activation); first = 1 for the first activation of
 * a sequence (also forced after an end-of-stream). Returns the number of units
 * written to u[] (0..FX1_NAL_MAX_UNITS, in stream order). The end-of-stream
 * NAL is not returned. */
uint32_t fx1_nal_split(fx1_nal_asm_t *a, uint32_t addr, uint32_t len, char type, int first,
                       fx1_nal_unit_t *u);

/* Platform: copy n bytes at addr (any alignment) to dst. */
void fx1_nal_read(uint32_t addr, uint8_t *dst, uint32_t n);

#endif /* FX1_NAL_H */
