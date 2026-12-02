/*
 * h264enc_workaround.c - software fixes for known SISLAB H.264 2.4.0 hardware issues.
 * See h264enc_workaround.h for the symptoms and the known-issue table.
 *
 * WA1 is a port of nal.c (fpga_h264_linux sw/h264_bench), itself a port of
 * assemble() in FX1 scripts/h264/fx1_uart_test.py made streaming. The only
 * change is the buffer policy: the held chunk lives in a caller buffer (copy
 * mode) or stays in the caller's memory (reference mode) instead of a
 * realloc'd one. The byte-level behaviour is unchanged (tests/test_wa1*.c).
 */
#include "h264enc_workaround.h"

static const uint8_t START_CODE[4] = {0, 0, 0, 1};
/* Header bytes 1..3 by frame type in a closed GOP: I (IDR), P, B. */
static const uint8_t TYPE_HDR[3][3] = {{0x65, 0x88, 0x80}, {0x41, 0x9a, 0x00}, {0x01, 0x9e, 0x00}};
/* NAL header bytes accepted after a start code by the boundary test. */
static const uint8_t VALID_HDR[13] = {0x01, 0x05, 0x06, 0x07, 0x08, 0x21, 0x25,
                                      0x41, 0x45, 0x61, 0x65, 0x67, 0x68};

static void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
        uint32_t *d = (uint32_t *)(void *)dst;
        const uint32_t *s = (const uint32_t *)(const void *)src;
        for (; n >= 4u; n -= 4u) *d++ = *s++;
        dst = (uint8_t *)d;
        src = (const uint8_t *)s;
    }
    while (n--) *dst++ = *src++;
}

static int same3(const uint8_t *a, const uint8_t *b)
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
}

void h264enc_set_workarounds(struct h264enc_ctx *ctx, uint32_t mask)
{
    if (ctx) ctx->wa_mask = mask & H264ENC_WA_DEFAULT;
}

/* ======================================================================
 * WA1 - NAL packer bug repair
 * ====================================================================== */
const char *h264enc_wa1_boundary_name(int boundary)
{
    switch (boundary) {
    case H264ENC_WA1_FIRST: return "first";
    case H264ENC_WA1_OK: return "ok";
    case H264ENC_WA1_REPAIRED: return "repaired";
    case H264ENC_WA1_BAD: return "BAD";
    default: return "error";
    }
}

static int type_index(char t)
{
    return t == 'I' ? 0 : t == 'P' ? 1 : t == 'B' ? 2 : t == 'S' ? 3 : -1;
}

/* Header bytes 1..3 to restore before a chunk of type ti; 'S' (SPS of a new
 * sequence) uses the SPS of the first chunk of the stream. */
static const uint8_t *fixed_hdr(const struct h264enc_wa1 *wa, int ti)
{
    if (ti < 0) return 0;
    if (ti == 3) return wa->have_sps ? wa->sps_hdr : 0;
    return TYPE_HDR[ti];
}

/* prev[-n:] + next[:n] into buf; returns the length and the prev part length. */
static uint32_t join(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen, uint32_t n,
                     uint8_t *buf, uint32_t *prev_part)
{
    const uint32_t a = plen < n ? plen : n, b = nlen < n ? nlen : n;
    copy_bytes(buf, prev + plen - a, a);
    copy_bytes(buf + a, next, b);
    *prev_part = a;
    return a + b;
}

static int valid_nal_header(uint8_t h)
{
    for (uint32_t i = 0; i < sizeof VALID_HDR; ++i)
        if (VALID_HDR[i] == h) return 1;
    return 0;
}

/* fx1_uart_test.py boundary_ok(): a start code + valid header in the 16-byte
 * window around the boundary, or a start code at either edge. */
int h264enc_wa1_boundary_ok(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen)
{
    uint8_t w[16];
    uint32_t pp;
    if (!prev || !next) return 0;
    const uint32_t n = join(prev, plen, next, nlen, 8u, w, &pp);
    for (uint32_t i = 0; i + 3u < n; ++i)
        if (w[i] == 0 && w[i + 1] == 0 && w[i + 2] == 1 && valid_nal_header(w[i + 3])) return 1;
    if (nlen >= 3u && next[0] == 0 && next[1] == 0 && next[2] == 1) return 1;
    if (plen >= 3u && prev[plen - 3] == 0 && prev[plen - 2] == 0 && prev[plen - 1] == 1) return 1;
    return 0;
}

/* fx1_uart_test.py learn_headers(), one boundary at a time: the header bytes
 * after the last start code that begins in the previous chunk's tail. */
static void learn(struct h264enc_wa1 *wa, const uint8_t *prev, uint32_t plen, const uint8_t *next,
                  uint32_t nlen, int ti)
{
    uint8_t w[32];
    uint32_t pp;
    const uint32_t n = join(prev, plen, next, nlen, 16u, w, &pp);
    long pos = -1;
    for (long i = (long)pp; i >= 0; --i) {   /* rfind(00 00 01, 0, pp + 3) */
        const uint32_t u = (uint32_t)i;
        if (u + 3u <= n && u + 3u <= pp + 3u && w[u] == 0 && w[u + 1] == 0 && w[u + 2] == 1) {
            pos = i;
            break;
        }
    }
    if (pos < 0 || (uint32_t)pos + 6u > n || ti < 0) return;
    const uint8_t *h = w + pos + 3;
    for (uint32_t k = 0; k < wa->nseen[ti]; ++k)
        if (same3(wa->seen[ti][k], h)) return;
    if (wa->nseen[ti] < 4u) {
        copy_bytes(wa->seen[ti][wa->nseen[ti]], h, 3u);
        wa->nseen[ti]++;
    }
}

/* The fixed header of type ti agrees with what the stream showed so far. */
static int consistent(const struct h264enc_wa1 *wa, int ti)
{
    const uint8_t *hdr = fixed_hdr(wa, ti);
    if (!hdr) return 0;
    if (wa->nseen[ti] == 0u) return 1;
    return wa->nseen[ti] == 1u && same3(wa->seen[ti][0], hdr);
}

static void emit(struct h264enc_wa1 *wa, const uint8_t *d, uint32_t n)
{
    if (!n) return;
    wa->out_bytes += n;
    if (wa->emit && wa->emit(wa->emit_ctx, d, n) != 0 && !wa->error) wa->error = H264ENC_ERR_MEM;
}

/* Every activation also writes the start code + first 3 header bytes of the
 * NEXT slice at the end of its chunk (that is where the packer bug zeroes
 * them). When no next activation follows (a run that stops early, or a new
 * sequence after a run without STOP), that fragment is a truncated NAL.
 * Remove it, together with the zero bytes before it. Only a bare start code,
 * or a slice NAL (type 1 or 5) of at most 3 bytes, is removed (how much of
 * the header is already written depends on the AXI timing); the
 * end-of-stream NAL after STOP (00 00 00 01 0b) stays. */
static void trim_dangling(struct h264enc_wa1 *wa)
{
    const uint8_t *p = wa->prev;
    uint32_t end = wa->prev_len;
    if (!wa->have_prev || !(wa->flags & H264ENC_WA1_F_TRIM)) return;
    while (end && p[end - 1] == 0) end--;          /* padding after the fragment */
    for (uint32_t k = 0; k <= 3u; ++k) {           /* fragment bytes after 00 00 01 */
        if (end < k + 3u) break;
        uint32_t sc = end - k - 3u;
        if (p[sc] == 0 && p[sc + 1] == 0 && p[sc + 2] == 1) {
            const uint32_t t = k ? p[sc + 3] & 0x1fu : 1u;
            if (t != 1u && t != 5u) return;
            while (sc && p[sc - 1] == 0) sc--;
            wa->prev_len = sc;
            wa->trimmed++;
            return;
        }
    }
}

uint32_t h264enc_wa1_hold_bytes(uint32_t max_chunk_bytes)
{
    return max_chunk_bytes;
}

int h264enc_wa1_init(struct h264enc_wa1 *wa, uint8_t *hold, uint32_t hold_cap, uint32_t flags,
                     h264enc_emit_fn emit_fn, void *emit_ctx)
{
    if (!wa) return H264ENC_ERR_PARAM;
    uint8_t *b = (uint8_t *)wa;
    for (uint32_t i = 0; i < (uint32_t)sizeof *wa; ++i) b[i] = 0;
    if (!H264ENC_WA1_ENABLE) flags &= ~H264ENC_WA1_F_REPAIR;
    wa->flags = flags;
    wa->hold = hold;
    wa->hold_cap = hold ? hold_cap : 0u;
    wa->emit = emit_fn;
    wa->emit_ctx = emit_ctx;
    return H264ENC_OK;
}

static int hold_chunk(struct h264enc_wa1 *wa, const uint8_t *chunk, uint32_t len)
{
    if (!wa->hold) {                     /* reference mode */
        wa->prev = chunk;
    } else {
        if (len > wa->hold_cap) {
            if (len > wa->needed) wa->needed = len;
            if (!wa->error) wa->error = H264ENC_ERR_NOSPACE;
            emit(wa, chunk, len);        /* keep the data, unchecked */
            wa->have_prev = 0;
            return H264ENC_ERR_NOSPACE;
        }
        copy_bytes(wa->hold, chunk, len);
        wa->prev = wa->hold;
    }
    wa->prev_len = len;
    wa->have_prev = 1u;
    return H264ENC_OK;
}

int h264enc_wa1_push(struct h264enc_wa1 *wa, const uint8_t *chunk, uint32_t len, char type)
{
    int state = H264ENC_WA1_FIRST;
    if (!wa || (!chunk && len)) return H264ENC_ERR_PARAM;
    if (wa->chunks == 0u && len >= 7u && chunk[0] == 0 && chunk[1] == 0 && chunk[2] == 0 &&
        chunk[3] == 1 && (chunk[4] & 0x1f) == 7) {
        copy_bytes(wa->sps_hdr, chunk + 4, 3u);
        wa->have_sps = 1u;
    }
    wa->chunks++;
    if (wa->have_prev) {
        const int ti = type_index(type);
        learn(wa, wa->prev, wa->prev_len, chunk, len, ti);
        if (h264enc_wa1_boundary_ok(wa->prev, wa->prev_len, chunk, len)) {
            state = H264ENC_WA1_OK;
        } else if ((wa->flags & H264ENC_WA1_F_REPAIR) && consistent(wa, ti) && wa->prev_len >= 3u &&
                   wa->prev[wa->prev_len - 1] == 0 && wa->prev[wa->prev_len - 2] == 0 &&
                   wa->prev[wa->prev_len - 3] == 0) {
            uint32_t n = wa->prev_len;
            while (n && wa->prev[n - 1] == 0) n--;
            emit(wa, wa->prev, n);
            emit(wa, START_CODE, 4u);
            emit(wa, fixed_hdr(wa, ti), 3u);
            wa->have_prev = 0;
            wa->repaired++;
            state = H264ENC_WA1_REPAIRED;
        } else {
            wa->bad++;
            state = H264ENC_WA1_BAD;
        }
        if (wa->have_prev && type == 'S') trim_dangling(wa);
        if (wa->have_prev) emit(wa, wa->prev, wa->prev_len);
        wa->have_prev = 0;
    }
    const int err = hold_chunk(wa, chunk, len);
    return err ? err : state;
}

int h264enc_wa1_finish(struct h264enc_wa1 *wa)
{
    if (!wa) return H264ENC_ERR_PARAM;
    trim_dangling(wa);
    if (wa->have_prev) emit(wa, wa->prev, wa->prev_len);
    wa->have_prev = 0;
    return wa->error;
}

/* ======================================================================
 * WA2 - idle soft reset before every sequence
 * ====================================================================== */
int h264enc_wa2_idle_reset(const struct h264enc_hal *hal, uint32_t idle_timeout_us, uint32_t *stat)
{
    if (!hal) return H264ENC_ERR_PARAM;
    hal->reg_wr(hal->ctx, H264ENC_REG_SCON, 0);
    if (hal->barrier) hal->barrier(hal->ctx);
    if (h264enc_wait_idle(hal, idle_timeout_us) != H264ENC_OK) return H264ENC_ERR_BUSY_STUCK;
    hal->reg_wr(hal->ctx, H264ENC_REG_SCON, H264ENC_SCON_SRST);
    hal->reg_wr(hal->ctx, H264ENC_REG_SCON, 0);
    if (hal->barrier) hal->barrier(hal->ctx);
    const uint32_t s = hal->reg_rd(hal->ctx, H264ENC_REG_STAT);
    if (stat) *stat = s;
    return s == H264ENC_STAT_AFTER_RESET ? H264ENC_OK : H264ENC_ERR_RESET;
}

/* ======================================================================
 * WA3 - NAL DMA overrun: slack after every NAL area
 * ====================================================================== */
uint32_t h264enc_wa3_next_nal(uint32_t nal_addr, uint32_t nal_bytes)
{
    return (nal_addr + nal_bytes + H264ENC_NAL_SLACK + 63u) & ~63u;
}

int h264enc_wa3_slack_ok(uint32_t nal_bytes, uint32_t nal_cap)
{
    return nal_cap >= H264ENC_NAL_SLACK && nal_bytes <= nal_cap - H264ENC_NAL_SLACK;
}
