/*
 * h264enc_split.c - SISLAB H.264 activation chunk -> NAL units in place (see h264enc_split.h).
 * Port of fx1_v2_fpga camera_bringup/fw/net_rtp/fx1_nal.c; the platform read is local.
 *
 * Same repair rule as the SDK WA1 assembler (sdk/video/encode/
 * h264enc_workaround.c) and scripts/h264/fx1_uart_test.py assemble(), but
 * decided from the chunk's own tail, so no chunk is held back. Checked
 * against the board captures by fw/tests/host/test_fx1_nal.c.
 */
#include "h264enc_split.h"

void h264enc_split_read(uint32_t addr, uint8_t *dst, uint32_t n)
{
    while (n) {
        const uint32_t w = *(volatile const uint32_t *)(uintptr_t)(addr & ~3u);
        for (uint32_t off = addr & 3u; off < 4u && n; off++, n--, addr++) *dst++ = (uint8_t)(w >> (8u * off));
    }
}

/* Header bytes 1..3 by frame type in a closed GOP: I (IDR), P, B. */
static const uint8_t TYPE_HDR[3][3] = {{0x65, 0x88, 0x80}, {0x41, 0x9a, 0x00}, {0x01, 0x9e, 0x00}};

static int type_index(char t)
{
    return t == 'I' ? 0 : t == 'P' ? 1 : t == 'B' ? 2 : -1;
}

static int same3(const uint8_t *a, const uint8_t *b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

static int slice_type(uint8_t hdr)
{
    const uint8_t t = hdr & 0x1fu;
    return t == 1u || t == 5u;
}

void h264enc_split_reset(h264enc_split_t *a)
{
    uint8_t *p = (uint8_t *)a;
    for (uint32_t i = 0; i < (uint32_t)sizeof *a; ++i) p[i] = 0;
    a->mode = H264ENC_SPLIT_MODE_SEQ;
}

static void put_unit(h264enc_split_unit_t *u, const uint8_t *pre, uint32_t pre_len, uint8_t hdr, uint32_t addr,
                     uint32_t len)
{
    for (uint32_t i = 0; i < H264ENC_SPLIT_PREFIX_MAX; ++i) u->prefix[i] = i < pre_len ? pre[i] : 0u;
    u->prefix_len = (uint8_t)pre_len;
    u->hdr = hdr;
    u->type = hdr & 0x1fu;
    u->addr = addr;
    u->len = len;
}

uint32_t h264enc_split_chunk(h264enc_split_t *a, uint32_t addr, uint32_t len, char type, int first,
                       h264enc_split_unit_t *u)
{
    uint8_t head[H264ENC_SPLIT_HEAD], tail[H264ENC_SPLIT_TAIL], carried[H264ENC_SPLIT_PREFIX_MAX];
    if (len == 0u) return 0u;
    const uint32_t hn = len < H264ENC_SPLIT_HEAD ? len : H264ENC_SPLIT_HEAD;
    const uint32_t tn = len < H264ENC_SPLIT_TAIL ? len : H264ENC_SPLIT_TAIL;
    const uint32_t tbase = len - tn;             /* chunk offset of tail[0] */
    const int ti = type_index(type);
    const uint8_t *pre = 0;
    uint32_t n = 0u, start = 0u, pre_len = 0u;
    h264enc_split_read(addr, head, hn);
    h264enc_split_read(addr + tbase, tail, tn);
    a->chunks++;
#define TB(i) tail[(i) - tbase]

    /* ---- start of the chunk ---- */
    if (first || a->mode == H264ENC_SPLIT_MODE_SEQ) {
        /* SPS, PPS, slice: every start code in the head; the last one opens the slice */
        uint32_t sc[H264ENC_SPLIT_MAX_UNITS], nsc = 0u;
        for (uint32_t i = 0; i + 3u <= hn && nsc < H264ENC_SPLIT_MAX_UNITS;) {
            if (head[i] == 0u && head[i + 1u] == 0u && head[i + 2u] == 1u) {
                sc[nsc++] = i + 3u;
                i += 3u;
            } else {
                i++;
            }
        }
        if (nsc == 0u) {
            a->no_start++;
        } else {
            for (uint32_t k = 0; k + 1u < nsc; ++k) {
                uint32_t e = sc[k + 1u] - 3u;
                while (e > sc[k] && head[e - 1u] == 0u) e--;   /* zero_byte of the next start code */
                if (e > sc[k]) put_unit(&u[n++], 0, 0u, head[sc[k]], addr + sc[k], e - sc[k]);
            }
            start = sc[nsc - 1u];
        }
    } else if (a->mode == H264ENC_SPLIT_MODE_CARRY) {
        /* intact boundary: the first header bytes were at the end of the previous
         * chunk, this chunk starts with the next one */
        for (uint32_t i = 0; i < H264ENC_SPLIT_PREFIX_MAX; ++i) carried[i] = a->carry[i]; /* reused below */
        pre = carried;
        pre_len = a->carry_len;
        a->carried4 += pre_len == 4u;
        a->ok++;
        if (ti >= 0 && !same3(a->carry, TYPE_HDR[ti])) {
            a->hdr_mismatch++;
            a->no_repair |= 1u << ti;
        }
    } else if (a->mode == H264ENC_SPLIT_MODE_HDR) {
        /* intact boundary: the slice header bytes open the chunk (a start code
         * there is accepted too) */
        if (hn >= 4u && head[0] == 0u && head[1] == 0u && head[2] == 0u && head[3] == 1u) start = 4u;
        else if (hn >= 3u && head[0] == 0u && head[1] == 0u && head[2] == 1u) start = 3u;
        a->ok++;
        if (ti >= 0 && hn >= start + 3u && !same3(head + start, TYPE_HDR[ti])) {
            a->hdr_mismatch++;
            a->no_repair |= 1u << ti;
        }
    } else {
        /* broken boundary: start code and header bytes 1..3 are missing */
        if (ti >= 0 && (a->no_repair & (1u << ti)) == 0u) {
            pre = TYPE_HDR[ti];
            pre_len = 3u;
            a->repaired++;
        } else {
            a->bad++;
        }
    }

    /* ---- end of the chunk: what the next chunk starts with ---- */
    uint32_t end = len;
    if (tn >= 4u && TB(len - 4u) == 0u && TB(len - 3u) == 0u && TB(len - 2u) == 0u && TB(len - 1u) == 1u) {
        end = len - 4u;                           /* ... 00 00 00 01 */
        a->mode = H264ENC_SPLIT_MODE_HDR;
    } else if (tn >= 6u && TB(len - 6u) == 0u && TB(len - 5u) == 0u && TB(len - 4u) == 1u &&
               slice_type(TB(len - 3u))) {
        end = len - 6u;                           /* ... 00 00 00 01 h1 h2 h3 */
        a->carry[0] = TB(len - 3u);
        a->carry[1] = TB(len - 2u);
        a->carry[2] = TB(len - 1u);
        a->carry_len = 3u;
        a->mode = H264ENC_SPLIT_MODE_CARRY;
    } else if (tn >= 8u && TB(len - 8u) == 0u && TB(len - 7u) == 0u && TB(len - 6u) == 0u && TB(len - 5u) == 1u &&
               slice_type(TB(len - 4u))) {
        end = len - 8u;                           /* ... 00 00 00 01 h1 h2 h3 h4 */
        for (uint32_t i = 0; i < 4u; ++i) a->carry[i] = TB(len - 4u + i);
        a->carry_len = 4u;
        a->mode = H264ENC_SPLIT_MODE_CARRY;
    } else {
        uint32_t e = len;
        while (e > tbase && TB(e - 1u) == 0u) e--;
        if (e >= tbase + 4u && TB(e - 1u) == 0x0bu && TB(e - 2u) == 1u && TB(e - 3u) == 0u &&
            TB(e - 4u) == 0u) {
            end = e - 4u;                         /* end of stream: dropped */
            a->mode = H264ENC_SPLIT_MODE_SEQ;
            a->eos++;
        } else if (len - e >= 3u) {
            end = e;                              /* zeros after the RBSP stop bit */
            a->mode = H264ENC_SPLIT_MODE_BROKEN;
        } else {
            /* Neither; e.g. a dangling start code + 1..3 header bytes (a run
             * that stopped without STOP). Drop the fragment if there is one. */
            a->odd_tail++;
            end = e;
            for (uint32_t k = 1; k <= 3u; ++k) {
                if (e < tbase + k + 3u) break;
                const uint32_t s = e - k - 3u;
                if (TB(s) == 0u && TB(s + 1u) == 0u && TB(s + 2u) == 1u && slice_type(TB(s + 3u))) {
                    end = s;
                    break;
                }
            }
            a->mode = H264ENC_SPLIT_MODE_BROKEN;
        }
    }
    while (end > start && end > tbase && TB(end - 1u) == 0u) end--;   /* zero_byte, trailing zeros */
#undef TB

    if (end > start || pre_len) {
        uint8_t h;
        if (pre_len) h = pre[0];
        else if (start < hn) h = head[start];
        else h264enc_split_read(addr + start, &h, 1u);
        put_unit(&u[n++], pre, pre_len, h, addr + start, end > start ? end - start : 0u);
    }
    return n;
}
