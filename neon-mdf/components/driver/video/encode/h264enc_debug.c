/*
 * h264enc_debug.c - checks and diagnostics for the H.264 encoder driver (h264enc_debug.h).
 * Compiled out with -DH264ENC_DEBUG=0. Freestanding: no libc, no 64-bit
 * division (no libgcc helper needed on RV32).
 */
#include "h264enc_debug.h"

#if H264ENC_DEBUG

#include <stdarg.h>

#include "h264enc_workaround.h"

#define LINE_MAX_CHARS 192u

/* ---- Text ------------------------------------------------------------------ */
const char *h264enc_strerror(int err)
{
    switch (err) {
    case H264ENC_OK: return "ok";
    case H264ENC_ERR_PARAM: return "invalid argument";
    case H264ENC_ERR_HAL: return "required HAL function missing";
    case H264ENC_ERR_CFG: return "invalid configuration";
    case H264ENC_ERR_STATE: return "call not allowed in this state";
    case H264ENC_ERR_ALIGN: return "DMA address not aligned";
    case H264ENC_ERR_BUSY_STUCK: return "encoder stayed BUSY after disable";
    case H264ENC_ERR_RESET: return "STAT != 1 after the idle soft reset";
    case H264ENC_ERR_STAT: return "STAT.ERROR set by the encoder";
    case H264ENC_ERR_TIMEOUT: return "frame completion timed out";
    case H264ENC_ERR_NAL_LEN: return "STM_LEN is 0 or larger than the NAL buffer";
    case H264ENC_ERR_IRQ: return "interrupt arm/wait failed";
    case H264ENC_ERR_MEM: return "memory access failed";
    case H264ENC_ERR_NOSPACE: return "buffer too small";
    case H264ENC_ERR_DONE: return "sequence complete";
    default: return "unknown error";
    }
}

const char *h264enc_cfg_reason_str(int reason)
{
    switch (reason) {
    case H264ENC_CFG_OK: return "ok";
    case H264ENC_CFG_SIZE_ALIGN: return "width and height must be multiples of 16";
    case H264ENC_CFG_SIZE_MIN: return "width and height must be at least 48";
    case H264ENC_CFG_SIZE_MAX: return "width and height must be at most 2032 (11-bit FMSIZE fields)";
    case H264ENC_CFG_QP: return "qp must be 0..51";
    case H264ENC_CFG_FRAMES: return "frames must be 1..65535 (SPARA1.fmenc)";
    case H264ENC_CFG_GOP: return "GOP must be M=N=1 (I-only) or M in 2..15 with N=2 (closed GOP)";
    case H264ENC_CFG_CROP: return "crop_bottom must remove fewer than 16 rows (0..7)";
    case H264ENC_CFG_DFCON: return "DFCON has bits above bit 10 set";
    case H264ENC_CFG_SLICE_QP: return "slice_qp_delta must be 0..63 (6-bit SPARA2 field)";
    case H264ENC_CFG_NO_IRQ_HAL: return "use_irq needs HAL irq_arm and irq_wait";
    default: return "unknown reason";
    }
}

const char *h264enc_state_str(uint32_t state)
{
    switch (state) {
    case H264ENC_STATE_NONE: return "none";
    case H264ENC_STATE_INIT: return "init";
    case H264ENC_STATE_CONFIGURED: return "configured";
    case H264ENC_STATE_RUNNING: return "running";
    case H264ENC_STATE_DONE: return "done";
    case H264ENC_STATE_ERROR: return "error";
    default: return "?";
    }
}

/* ---- Formatter --------------------------------------------------------------- */
struct out {
    char *buf;
    uint32_t cap, n;
};

static void put(struct out *o, char c)
{
    if (o->n + 1u < o->cap) o->buf[o->n] = c;
    o->n++;
}

/* v / 10 without a 64-bit division helper. */
static uint64_t div10(uint64_t v, uint32_t *rem)
{
    uint64_t q = 0, r = 0;
    for (int bit = 63; bit >= 0; --bit) {
        r = (r << 1) | ((v >> bit) & 1u);
        if (r >= 10u) {
            r -= 10u;
            q |= (uint64_t)1 << bit;
        }
    }
    *rem = (uint32_t)r;
    return q;
}

static void put_num(struct out *o, uint64_t v, int neg, unsigned base, int upper, unsigned width, int zero_pad,
                    int left)
{
    char tmp[24];
    unsigned n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    do {
        if (base == 16u) {
            tmp[n++] = digits[v & 15u];
            v >>= 4;
        } else if (v <= 0xFFFFFFFFu) {
            const uint32_t w = (uint32_t)v;
            tmp[n++] = (char)('0' + w % 10u);
            v = w / 10u;
        } else {
            uint32_t r;
            v = div10(v, &r);
            tmp[n++] = (char)('0' + r);
        }
    } while (v && n < sizeof tmp);
    unsigned len = n + (neg ? 1u : 0u);
    if (!left && !zero_pad)
        for (; len < width; ++len) put(o, ' ');
    if (neg) put(o, '-');
    if (!left && zero_pad)
        for (; len < width; ++len) put(o, '0');
    while (n) put(o, tmp[--n]);
    if (left)
        for (; len < width; ++len) put(o, ' ');
}

static int vformat(char *buf, uint32_t cap, const char *fmt, va_list ap)
{
    struct out o = {buf, cap, 0};
    if (!buf || !cap) return 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            put(&o, *p);
            continue;
        }
        ++p;
        int zero_pad = 0, left = 0, lng = 0;
        unsigned width = 0;
        for (;; ++p) {
            if (*p == '0') zero_pad = 1;
            else if (*p == '-') left = 1;
            else break;
        }
        while (*p >= '0' && *p <= '9') width = width * 10u + (unsigned)(*p++ - '0');
        while (*p == 'l') { lng++; p++; }
        switch (*p) {
        case 'd': case 'i': {
            const int64_t v = lng >= 2 ? (int64_t)va_arg(ap, long long) : (int64_t)va_arg(ap, int32_t);
            const int neg = v < 0;
            put_num(&o, neg ? (uint64_t)0 - (uint64_t)v : (uint64_t)v, neg, 10u, 0, width, zero_pad, left);
            break;
        }
        case 'u': case 'x': case 'X': {
            const uint64_t v = lng >= 2 ? (uint64_t)va_arg(ap, unsigned long long) : (uint64_t)va_arg(ap, uint32_t);
            put_num(&o, v, 0, *p == 'u' ? 10u : 16u, *p == 'X', width, zero_pad, left);
            break;
        }
        case 'c': put(&o, (char)va_arg(ap, int)); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            unsigned len = 0;
            if (!s) s = "(null)";
            for (const char *q = s; *q; ++q) len++;
            if (!left)
                for (unsigned k = len; k < width; ++k) put(&o, ' ');
            for (; *s; ++s) put(&o, *s);
            if (left)
                for (unsigned k = len; k < width; ++k) put(&o, ' ');
            break;
        }
        case '%': put(&o, '%'); break;
        case '\0': --p; break;
        default: put(&o, '%'); put(&o, *p); break;
        }
    }
    const uint32_t end = o.n < cap ? o.n : cap - 1u;
    buf[end] = 0;
    return (int)end;
}

int h264enc_dbg_snprintf(char *buf, uint32_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const int n = vformat(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

void h264enc_dbg_printf(h264enc_print_fn fn, void *pctx, const char *fmt, ...)
{
    char line[LINE_MAX_CHARS];
    va_list ap;
    if (!fn) return;
    va_start(ap, fmt);
    vformat(line, sizeof line, fmt, ap);
    va_end(ap);
    fn(pctx, line);
}

/* ---- Register decoding ----------------------------------------------------- */
const char *h264enc_dbg_reg_name(uint32_t off)
{
    static const char *const names[H264ENC_REG_COUNT] = {
        "SCON", "STAT", "FMSIZE", "DFCON", "SPARA0", "SPARA1", "SPARA2", "REFM",
        "NAL", "CMB", "STM_LEN", "PERF_STATUS", "PERF_CYCLES", "PERF_MEM_WAIT", "PERF_RD_BYTES",
        "PERF_WR_BYTES",
    };
    return (off & 3u) == 0u && off / 4u < H264ENC_REG_COUNT ? names[off / 4u] : "?";
}

const char *h264enc_dbg_decode_stat(uint32_t s, char *buf, uint32_t cap)
{
    const uint32_t fmcnt = H264ENC_STAT_FMCNT(s);
    h264enc_dbg_snprintf(buf, cap, "%s%s%sfmcnt=%u (frames done %u)%s",
                         (s & H264ENC_STAT_NORMAL) ? "NORMAL " : "", (s & H264ENC_STAT_ERROR) ? "ERROR " : "",
                         (s & H264ENC_STAT_BUSY) ? "BUSY " : "", fmcnt, fmcnt ? fmcnt - 1u : 0u,
                         s == H264ENC_STAT_AFTER_RESET ? " [reset value]" : "");
    return buf;
}

const char *h264enc_dbg_decode_scon(uint32_t s, char *buf, uint32_t cap)
{
    h264enc_dbg_snprintf(buf, cap, "%s%s%s%s%s", s ? "" : "disabled", (s & H264ENC_SCON_ECE) ? "ECE " : "",
                         (s & H264ENC_SCON_GIE) ? "GIE " : "", (s & H264ENC_SCON_STOP) ? "STOP " : "",
                         (s & H264ENC_SCON_SRST) ? "SRST" : "");
    return buf;
}

const char *h264enc_dbg_decode_perf(uint32_t p, char *buf, uint32_t cap)
{
    h264enc_dbg_snprintf(buf, cap, "%s ordinal=%u%s%s%s%s", (p & H264ENC_PERF_VALID) ? "valid" : "not-valid",
                         H264ENC_PERF_ORDINAL(p), (p & H264ENC_PERF_OVF_CYCLES) ? " ovf-cycles" : "",
                         (p & H264ENC_PERF_OVF_MEM_WAIT) ? " ovf-memwait" : "",
                         (p & H264ENC_PERF_OVF_RD) ? " ovf-rd" : "", (p & H264ENC_PERF_OVF_WR) ? " ovf-wr" : "");
    return buf;
}

const char *h264enc_dbg_decode_reg(uint32_t off, uint32_t v, char *buf, uint32_t cap)
{
    switch (off) {
    case H264ENC_REG_SCON: return h264enc_dbg_decode_scon(v, buf, cap);
    case H264ENC_REG_STAT: return h264enc_dbg_decode_stat(v, buf, cap);
    case H264ENC_REG_PERF_STATUS: return h264enc_dbg_decode_perf(v, buf, cap);
    case H264ENC_REG_FMSIZE:
        h264enc_dbg_snprintf(buf, cap, "%ux%u", H264ENC_FMSIZE_W(v), H264ENC_FMSIZE_H(v));
        break;
    case H264ENC_REG_DFCON:
        h264enc_dbg_snprintf(buf, cap, "deblocking %s alpha=%u beta=%u", (v & 1u) ? "on" : "off",
                             (v >> 6) & 0x1Fu, (v >> 1) & 0x1Fu);
        break;
    case H264ENC_REG_SPARA0:
        h264enc_dbg_snprintf(buf, cap, "qp=%u frame_mode=%u open_gop=%u fixed1=%u N=%u M=%u", (v >> 21) & 0x3Fu,
                             (v >> 9) & 1u, (v >> 10) & 1u, (v >> 8) & 1u, (v >> 4) & 0xFu, v & 0xFu);
        break;
    case H264ENC_REG_SPARA1:
        h264enc_dbg_snprintf(buf, cap, "cmb_on_mem=%u log2_fg=%u log2_fn=%u log2_poc=%u fmenc=%u", v >> 25,
                             (v >> 24) & 1u, (v >> 20) & 0xFu, (v >> 16) & 0xFu, v & 0xFFFFu);
        break;
    case H264ENC_REG_SPARA2:
        h264enc_dbg_snprintf(buf, cap, "crop_bottom=%u (%u rows) slice_qp_delta=%u", (v >> 6) & 0x7FFu,
                             ((v >> 6) & 0x7FFu) * 2u, v & 0x3Fu);
        break;
    case H264ENC_REG_STM_LEN:
        h264enc_dbg_snprintf(buf, cap, "%u words = %u bytes", v, v * 4u);
        break;
    case H264ENC_REG_PERF_CYCLES: case H264ENC_REG_PERF_MEM_WAIT:
    case H264ENC_REG_PERF_RD_BYTES: case H264ENC_REG_PERF_WR_BYTES:
        h264enc_dbg_snprintf(buf, cap, "%u", v);
        break;
    default:
        if (buf && cap) buf[0] = 0;
        break;
    }
    return buf;
}

void h264enc_dbg_dump_regs(const struct h264enc_ctx *ctx, h264enc_print_fn fn, void *pctx)
{
    char dec[96];
    if (!ctx || !ctx->hal || !fn) return;
    h264enc_dbg_printf(fn, pctx, "h264enc registers (driver state %s, next frame %u, last STAT 0x%08x)",
                       h264enc_state_str(ctx->state), ctx->next_index, ctx->last_stat);
    for (uint32_t off = 0; off < H264ENC_REG_COUNT * 4u; off += 4u) {
        const uint32_t v = h264enc_read_reg(ctx, off);
        h264enc_dbg_printf(fn, pctx, "  %-13s +0x%02x = 0x%08x  %s", h264enc_dbg_reg_name(off), off, v,
                           h264enc_dbg_decode_reg(off, v, dec, sizeof dec));
    }
}

/* ---- Configuration -------------------------------------------------------- */
int h264enc_dbg_check_cfg(const struct h264enc_ctx *ctx, const struct h264enc_cfg *cfg, char *why, uint32_t cap)
{
    int reason = cfg ? h264enc_cfg_check(cfg) : H264ENC_CFG_SIZE_MIN;
    if (reason == H264ENC_CFG_OK && ctx && cfg->use_irq &&
        (!ctx->hal || !ctx->hal->irq_arm || !ctx->hal->irq_wait))
        reason = H264ENC_CFG_NO_IRQ_HAL;
    if (why && cap) {
        if (!cfg) h264enc_dbg_snprintf(why, cap, "no configuration");
        else if (reason == H264ENC_CFG_OK) h264enc_dbg_snprintf(why, cap, "ok");
        else
            h264enc_dbg_snprintf(why, cap, "%s (width=%u height=%u qp=%u M=%u N=%u frames=%u crop=%u dfcon=0x%x)",
                                 h264enc_cfg_reason_str(reason), cfg->width, cfg->height, cfg->qp, cfg->gop_m,
                                 cfg->gop_n, cfg->frames, cfg->crop_bottom, cfg->dfcon);
    }
    return reason == H264ENC_CFG_OK ? H264ENC_OK : H264ENC_ERR_CFG;
}

void h264enc_dbg_print_cfg(const struct h264enc_cfg *c, h264enc_print_fn fn, void *pctx)
{
    if (!c || !fn) return;
    const char *gop = c->gop_m == 1u ? "I-only" : c->gop_m == 2u ? "IP" : "IPB";
    h264enc_dbg_printf(fn, pctx, "h264enc cfg %ux%u (visible %ux%u) qp=%u GOP M=%u N=%u (%s) frames=%u dfcon=0x%x %s"
                       " timeout=%u us", c->width, c->height, c->width, c->height - 2u * c->crop_bottom, c->qp,
                       c->gop_m, c->gop_n, gop, c->frames, c->dfcon, c->use_irq ? "irq" : "poll", c->timeout_us);
    h264enc_dbg_printf(fn, pctx, "  buffers: frame %u B, CMB stride %u B, REFM %u B, NAL cap %u B (incl. %u B slack)",
                       h264enc_frame_bytes(c->width, c->height), h264enc_cmb_stride(c->width, c->height),
                       h264enc_refm_bytes(c->width, c->height), h264enc_nal_cap_bytes(c->width, c->height),
                       H264ENC_NAL_SLACK);
    char why[160];
    if (h264enc_dbg_check_cfg(0, c, why, sizeof why) != H264ENC_OK)
        h264enc_dbg_printf(fn, pctx, "  INVALID: %s", why);
    if (c->gop_m > 2u)
        h264enc_dbg_printf(fn, pctx, "  note: B frames are encoded after their future reference: the source must "
                           "supply future frames (not possible from a live camera)");
    /* About 2420 cycles per macroblock (I frame, 100 MHz; B frames ~40 % more). */
    const uint32_t mbs = (c->width / 16u) * (c->height / 16u);
    const uint32_t est_us = mbs * 2420u / 100u * (c->gop_m > 2u ? 14u : 10u) / 10u;
    if (c->timeout_us && c->timeout_us < 4u * est_us)
        h264enc_dbg_printf(fn, pctx, "  note: timeout %u us is below 4x the expected frame time (~%u us at 100 MHz)",
                           c->timeout_us, est_us);
}

/* ---- Results ---------------------------------------------------------------- */
void h264enc_dbg_print_stats(const struct h264enc_cfg *c, const struct h264enc_frame_stats *st, h264enc_print_fn fn,
                             void *pctx)
{
    if (!st || !fn) return;
    uint32_t mbs = c ? (c->width / 16u) * (c->height / 16u) : 0u;
    if (!mbs) mbs = 1u;
    const uint32_t per_mb = st->cycles / mbs, per_mb_10 = (st->cycles % mbs) * 10u / mbs;
    const uint32_t wait_pct = st->cycles >= 100u ? st->mem_wait / (st->cycles / 100u) : 0u;
    h264enc_dbg_printf(fn, pctx, "frame %u %c disp=%u bytes=%u cycles=%u (%u.%u/MB) mem_wait=%u (%u%%) rd=%u wr=%u "
                       "perf=%s stat=0x%08x irqs=%u%s", st->index, st->type ? st->type : '?', st->display,
                       st->nal_bytes, st->cycles, per_mb, per_mb_10, st->mem_wait, wait_pct, st->rd_bytes,
                       st->wr_bytes, st->perf_valid ? "valid" : "MISSING", st->stat, st->irqs,
                       (st->flags & H264ENC_FRAME_SLACK_LOW) ? " SLACK-LOW(WA3)" : "");
}

/* ---- NAL stream -------------------------------------------------------------- */
struct bits {
    const uint8_t *d;
    uint32_t n, pos, bit, zeros;
};

static int bit_get(struct bits *b)
{
    if (b->bit == 0u) {
        if (b->pos >= b->n) return -1;
        /* Skip an emulation prevention byte (00 00 03). */
        if (b->zeros >= 2u && b->d[b->pos] == 3u) {
            b->pos++;
            b->zeros = 0;
            if (b->pos >= b->n) return -1;
        }
        b->zeros = b->d[b->pos] == 0u ? b->zeros + 1u : 0u;
    }
    const int v = (b->d[b->pos] >> (7u - b->bit)) & 1;
    if (++b->bit == 8u) {
        b->bit = 0;
        b->pos++;
    }
    return v;
}

static int ue(struct bits *b, uint32_t *v)
{
    uint32_t lz = 0;
    int bit;
    while ((bit = bit_get(b)) == 0)
        if (++lz > 31u) return -1;
    if (bit < 0) return -1;
    uint32_t x = 0;
    for (uint32_t i = 0; i < lz; ++i) {
        bit = bit_get(b);
        if (bit < 0) return -1;
        x = (x << 1) | (uint32_t)bit;
    }
    *v = (1u << lz) - 1u + x;
    return 0;
}

/* Slice type ('I', 'P', 'B', 0) of a slice NAL whose payload starts at d. */
static char slice_type(const uint8_t *d, uint32_t n)
{
    struct bits b = {d, n < 16u ? n : 16u, 0, 0, 0};
    uint32_t first_mb, type;
    if (ue(&b, &first_mb) || ue(&b, &type)) return 0;
    type %= 5u;
    return type == 0u ? 'P' : type == 1u ? 'B' : type == 2u ? 'I' : 0;
}

void h264enc_dbg_scan_nal(const uint8_t *d, uint32_t len, struct h264enc_nal_report *r)
{
    if (!r) return;
    uint8_t *z = (uint8_t *)r;
    for (uint32_t i = 0; i < (uint32_t)sizeof *r; ++i) z[i] = 0;
    r->bytes = len;
    r->first_type = r->last_type = 0xFFu;
    if (!d) return;
    uint32_t zeros = 0;
    for (uint32_t i = 0; i < len; ++i) {
        const uint8_t c = d[i];
        if (c == 0u) {
            zeros++;
            continue;
        }
        if (zeros >= 2u && c == 1u) {           /* start code; header at i + 1 */
            if (r->nal_units == 0u) r->leading = i + 1u - (zeros >= 3u ? 4u : 3u);
            r->nal_units++;
            if (i + 1u < len) {
                const uint32_t t = d[i + 1] & 0x1Fu;
                r->type_count[t]++;
                if (r->first_type == 0xFFu) r->first_type = t;
                r->last_type = t;
                if (t == 5u) {
                    r->slices_i++;
                } else if (t == 1u) {
                    const char st = slice_type(d + i + 2, len - (i + 2u));
                    if (st == 'P') r->slices_p++;
                    else if (st == 'B') r->slices_b++;
                    else if (st == 'I') r->slices_i++;
                    else r->slices_other++;
                }
            }
        } else if (zeros >= 3u) {               /* zeroed start code (WA1 signature) */
            if (r->missing < H264ENC_DBG_MAX_OFFS) r->missing_off[r->missing] = i - zeros;
            r->missing++;
        } else if (zeros == 2u && c == 2u) {
            r->forbidden++;
        }
        zeros = 0;
    }
    if (r->nal_units == 0u) r->leading = len;
}

void h264enc_dbg_print_nal_report(const struct h264enc_nal_report *r, h264enc_print_fn fn, void *pctx)
{
    if (!r || !fn) return;
    h264enc_dbg_printf(fn, pctx, "NAL scan: %u bytes, %u NAL units (SPS %u PPS %u IDR %u non-IDR %u SEI %u EOS %u), "
                       "slices I %u P %u B %u other %u", r->bytes, r->nal_units, r->type_count[7], r->type_count[8],
                       r->type_count[5], r->type_count[1], r->type_count[6], r->type_count[11], r->slices_i,
                       r->slices_p, r->slices_b, r->slices_other);
    h264enc_dbg_printf(fn, pctx, "NAL scan: first type %u, last type %u, leading bytes %u, forbidden 00 00 02: %u, "
                       "zeroed start codes (WA1 signature): %u", r->first_type, r->last_type, r->leading,
                       r->forbidden, r->missing);
    for (uint32_t k = 0; k < r->missing && k < H264ENC_DBG_MAX_OFFS; ++k)
        h264enc_dbg_printf(fn, pctx, "  zeroed start code at offset 0x%x", r->missing_off[k]);
}

static void hex_bytes(char *buf, uint32_t cap, const uint8_t *d, uint32_t n)
{
    uint32_t pos = 0;
    static const char hx[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n && pos + 3u < cap; ++i) {
        buf[pos++] = hx[d[i] >> 4];
        buf[pos++] = hx[d[i] & 15u];
        if (i + 1u < n) buf[pos++] = ' ';
    }
    if (cap) buf[pos < cap ? pos : cap - 1u] = 0;
}

int h264enc_dbg_boundary(const uint8_t *prev, uint32_t plen, const uint8_t *next, uint32_t nlen, char *buf,
                         uint32_t cap)
{
    int cls;
    if (h264enc_wa1_boundary_ok(prev, plen, next, nlen)) {
        cls = (plen >= 4u && prev[plen - 4] == 0 && prev[plen - 3] == 0 && prev[plen - 2] == 0 &&
               prev[plen - 1] == 1) ? 1 : 0;
    } else {
        cls = (plen >= 3u && prev[plen - 1] == 0 && prev[plen - 2] == 0 && prev[plen - 3] == 0) ? 2 : 3;
    }
    if (buf && cap) {
        static const char *const names[4] = {"ok", "ok (start code word at the chunk end, header in the next chunk)",
                                             "BROKEN (zeros after the stop bit, start code + header missing: WA1)",
                                             "BROKEN (no start code, no zero tail: not repairable)"};
        char tail[32], head[32];
        const uint32_t tn = plen < 8u ? plen : 8u, hn = nlen < 8u ? nlen : 8u;
        hex_bytes(tail, sizeof tail, prev ? prev + plen - tn : prev, prev ? tn : 0u);
        hex_bytes(head, sizeof head, next, next ? hn : 0u);
        h264enc_dbg_snprintf(buf, cap, "%s; tail %s | head %s", names[cls], tail, head);
    }
    return cls;
}

int h264enc_dbg_nal_lastword(const struct h264enc_hal *hal, uint32_t nal_addr, uint32_t nal_bytes, uint32_t *word)
{
    static const uint8_t hdr[3][3] = {{0x65, 0x88, 0x80}, {0x41, 0x9a, 0x00}, {0x01, 0x9e, 0x00}};
    uint8_t b[4];
    if (word) *word = 0;
    if (!hal || !hal->mem_rd) return H264ENC_ERR_HAL;
    if (hal->mem_rd(hal->ctx, nal_addr + nal_bytes, b, 4u) != 0) return H264ENC_ERR_MEM;
    if (word) *word = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    if (b[0] != 0x01) return 0;
    for (uint32_t t = 0; t < 3u; ++t)
        if (b[1] == hdr[t][0] && b[2] == hdr[t][1] && b[3] == hdr[t][2]) return 1;
    return 0;
}

int h264enc_dbg_nal_prefill(const struct h264enc_hal *hal, uint32_t addr, uint32_t len, uint32_t marker)
{
    if (!hal || !hal->mem_wr) return H264ENC_ERR_HAL;
    for (uint32_t off = 0; off + 4u <= len; off += 4u)
        if (hal->mem_wr(hal->ctx, addr + off, &marker, 4u) != 0) return H264ENC_ERR_MEM;
    if (hal->barrier) hal->barrier(hal->ctx);
    return H264ENC_OK;
}

int h264enc_dbg_nal_overrun(const struct h264enc_hal *hal, uint32_t end_addr, uint32_t window, uint32_t marker,
                            uint32_t *overrun)
{
    uint32_t last = 0, v;
    int hit_end = 0;
    if (overrun) *overrun = 0;
    if (!hal || !hal->mem_rd) return H264ENC_ERR_HAL;
    for (uint32_t off = 0; off + 4u <= window; off += 4u) {
        if (hal->mem_rd(hal->ctx, end_addr + off, &v, 4u) != 0) return H264ENC_ERR_MEM;
        if (v != marker) {
            last = off + 4u;
            hit_end = off + 8u > window;
        }
    }
    if (overrun) *overrun = last;
    return hit_end;
}

#else
/* H264ENC_DEBUG = 0: h264enc_debug.h provides inline stubs; keep this unit non-empty. */
typedef int h264enc_debug_disabled;
#endif /* H264ENC_DEBUG */
