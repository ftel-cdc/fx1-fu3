/*
 * h264enc.c - SISLAB H.264 encoder driver core.
 *
 * Frame-by-frame mode (SPARA0.cmb_frame_mode = 1), one frame per activation,
 * closed GOP. The register sequence is the one the FX1 board runs
 * (FX1 fw/tests/cpu_h264_uart_app.c: encoder_init, encode_frame), plus the
 * PERF snapshot handshake of the SISLAB programming guide; it was verified
 * byte-identical against the RTL in xsim co-simulation and against the FX1
 * board streams (fpga_h264_linux sw/h264_bench/enc.c).
 *
 * Hardware access only through the HAL; no libc, no dynamic memory.
 */
#include "h264enc.h"
#include "h264enc_workaround.h"

#define IDLE_TIMEOUT_US     100000u     /* BUSY must clear within 100 ms */
#define PERF_TIMEOUT_US       3000u     /* PERF snapshot: microseconds after the completion, and only statistics */
#define DEFAULT_TIMEOUT_US  2000000u    /* per frame, when cfg.timeout_us = 0 */

static void zero(void *p, uint32_t n)
{
    uint8_t *b = (uint8_t *)p;
    while (n--) *b++ = 0;
}

static uint32_t rd(const struct h264enc_hal *hal, uint32_t off)
{
    return hal->reg_rd(hal->ctx, off);
}

static void wr(const struct h264enc_hal *hal, uint32_t off, uint32_t value)
{
    hal->reg_wr(hal->ctx, off, value);
}

static void barrier(const struct h264enc_hal *hal)
{
    if (hal->barrier) hal->barrier(hal->ctx);
}

uint32_t h264enc_version(void)
{
    return H264ENC_VERSION;
}

/* ---- Buffer sizes -------------------------------------------------------- */
uint32_t h264enc_frame_bytes(uint32_t width, uint32_t height)
{
    return width * height * 3u / 2u;
}

uint32_t h264enc_refm_bytes(uint32_t width, uint32_t height)
{
    return 3u * h264enc_frame_bytes(width, height);
}

uint32_t h264enc_nal_cap_bytes(uint32_t width, uint32_t height)
{
    return 4u * h264enc_frame_bytes(width, height) + H264ENC_NAL_SLACK;
}

uint32_t h264enc_cmb_stride(uint32_t width, uint32_t height)
{
    return (h264enc_frame_bytes(width, height) + 4095u) & ~4095u;
}

/* ---- GOP order -------------------------------------------------------------
 * Closed GOP encode order, as the RTL GOP counters run (h264_ctrl). Port of
 * encoding_order() in FX1 scripts/h264/h264_jtag_stream.py, made an
 * iterator. The last frame of a sequence is always a reference (P), as the
 * SISLAB guide requires (no trailing B without its future reference). */
int h264enc_gop_valid(uint32_t gop_m, uint32_t gop_n)
{
    return (gop_m == 1u && gop_n == 1u) || (gop_m >= 2u && gop_m <= 15u && gop_n == 2u);
}

int h264enc_gop_iter_init(struct h264enc_gop_iter *it, uint32_t gop_m, uint32_t gop_n, uint32_t total)
{
    if (!it) return H264ENC_ERR_PARAM;
    if (!h264enc_gop_valid(gop_m, gop_n) || total == 0u) return H264ENC_ERR_CFG;
    it->m = gop_m;
    it->n = gop_n;
    it->total = total;
    it->next = 0;
    it->gop_im = gop_m - gop_n + 2u;
    it->gop_in = 2u;
    it->i_poc = 0;
    it->i_poc_next = 0;
    it->gop_start = 0;
    return H264ENC_OK;
}

int h264enc_gop_iter_next(struct h264enc_gop_iter *it, struct h264enc_frame_info *fi)
{
    if (!it || !fi) return H264ENC_ERR_PARAM;
    if (it->next >= it->total) return H264ENC_ERR_DONE;
    const uint32_t fm_num = it->next + 1u;
    uint32_t poc;
    char type;
    if (it->m == 1u) {
        poc = it->next;
        type = 'I';
    } else {
        const uint32_t m = it->m, n = it->n;
        if (it->gop_im == m - n + 2u || fm_num == 1u) {
            if (fm_num > 1u) it->gop_start += m;
            type = 'I';
            poc = 0;
            it->i_poc = 0;
            it->i_poc_next = 0;
        } else if (it->gop_in == 2u) {
            type = 'P';
            if (fm_num == it->total)
                poc = it->i_poc + 1u;
            else if (it->gop_im == m - 1u)
                poc = m - 1u;
            else
                poc = it->i_poc + n;
            it->i_poc_next = poc;
        } else {
            type = 'B';
            poc = it->i_poc + 1u;
            it->i_poc = it->i_poc_next;
        }
        if (it->gop_im == m) {
            it->gop_im = 1u;
            it->gop_in = 2u;
        } else {
            it->gop_im++;
            it->gop_in = it->gop_in == n ? 1u : it->gop_in + 1u;
        }
    }
    fi->index = it->next;
    fi->display = it->m == 1u ? poc : it->gop_start + poc;
    fi->type = type;
    fi->final = fm_num == it->total ? 1u : 0u;
    it->next++;
    return H264ENC_OK;
}

int h264enc_gop_order(uint32_t gop_m, uint32_t gop_n, uint32_t total, struct h264enc_frame_info *order)
{
    struct h264enc_gop_iter it;
    if (!order) return H264ENC_ERR_PARAM;
    int err = h264enc_gop_iter_init(&it, gop_m, gop_n, total);
    for (uint32_t i = 0; err == H264ENC_OK && i < total; ++i) err = h264enc_gop_iter_next(&it, &order[i]);
    return err;
}

int h264enc_frame_info(struct h264enc_ctx *ctx, uint32_t encode_idx, struct h264enc_frame_info *fi)
{
    if (!ctx || !fi) return H264ENC_ERR_PARAM;
    if (ctx->state < H264ENC_STATE_CONFIGURED) return H264ENC_ERR_STATE;
    const struct h264enc_cfg *c = &ctx->cfg;
    if (encode_idx >= c->frames) return H264ENC_ERR_PARAM;
    struct h264enc_gop_iter *it = &ctx->gop;
    if (ctx->gop_last_valid && ctx->gop_last.index == encode_idx) {
        *fi = ctx->gop_last;
        return H264ENC_OK;
    }
    if (it->m != c->gop_m || it->n != c->gop_n || it->total != c->frames || encode_idx < it->next) {
        int err = h264enc_gop_iter_init(it, c->gop_m, c->gop_n, c->frames);
        if (err) return err;
    }
    struct h264enc_frame_info e;
    do {
        int err = h264enc_gop_iter_next(it, &e);
        if (err) return err;
    } while (e.index < encode_idx);
    ctx->gop_last = e;
    ctx->gop_last_valid = 1u;
    *fi = e;
    return H264ENC_OK;
}

char h264enc_frame_type(struct h264enc_ctx *ctx, uint32_t encode_idx)
{
    struct h264enc_frame_info fi;
    return h264enc_frame_info(ctx, encode_idx, &fi) == H264ENC_OK ? fi.type : (char)0;
}

uint32_t h264enc_frame_display(struct h264enc_ctx *ctx, uint32_t encode_idx)
{
    struct h264enc_frame_info fi;
    return h264enc_frame_info(ctx, encode_idx, &fi) == H264ENC_OK ? fi.display : 0xFFFFFFFFu;
}

/* ---- Configuration ------------------------------------------------------- */
void h264enc_cfg_init(struct h264enc_cfg *cfg, uint32_t width, uint32_t visible_height)
{
    if (!cfg) return;
    const uint32_t coded = (visible_height + 15u) & ~15u;
    cfg->width = width;
    cfg->height = coded;
    cfg->crop_bottom = (coded - visible_height) / 2u;
    cfg->qp = 28u;
    cfg->gop_m = H264ENC_GOP_IONLY_M;
    cfg->gop_n = H264ENC_GOP_IONLY_N;
    cfg->frames = 1u;
    cfg->dfcon = H264ENC_DFCON_ENABLE;
    cfg->use_irq = 0u;
    cfg->timeout_us = DEFAULT_TIMEOUT_US;
    cfg->slice_qp_delta = 0;
}

int h264enc_cfg_check(const struct h264enc_cfg *c)
{
    if (!c) return H264ENC_CFG_SIZE_MIN;
    if ((c->width & 15u) || (c->height & 15u)) return H264ENC_CFG_SIZE_ALIGN;
    if (c->width < 48u || c->height < 48u) return H264ENC_CFG_SIZE_MIN;
    if (c->width > 2032u || c->height > 2032u) return H264ENC_CFG_SIZE_MAX;
    if (c->qp > 51u) return H264ENC_CFG_QP;
    if (c->frames < 1u || c->frames > 0xFFFFu) return H264ENC_CFG_FRAMES;
    if (!h264enc_gop_valid(c->gop_m, c->gop_n)) return H264ENC_CFG_GOP;
    if (c->crop_bottom * 2u >= 16u) return H264ENC_CFG_CROP;
    if (c->dfcon & ~H264ENC_DFCON_MASK) return H264ENC_CFG_DFCON;
    if (c->slice_qp_delta > 63u) return H264ENC_CFG_SLICE_QP;
    return H264ENC_CFG_OK;
}

int h264enc_init(struct h264enc_ctx *ctx, const struct h264enc_hal *hal)
{
    if (!ctx || !hal) return H264ENC_ERR_PARAM;
    zero(ctx, (uint32_t)sizeof *ctx);
    if (!hal->reg_rd || !hal->reg_wr || !hal->now_us || !hal->delay_us || !hal->mem_zero)
        return H264ENC_ERR_HAL;
    ctx->hal = hal;
    ctx->wa_mask = H264ENC_WA_DEFAULT;
    ctx->state = H264ENC_STATE_INIT;
    return H264ENC_OK;
}

int h264enc_config(struct h264enc_ctx *ctx, const struct h264enc_cfg *cfg)
{
    if (!ctx || !cfg) return H264ENC_ERR_PARAM;
    if (ctx->state == H264ENC_STATE_NONE) return H264ENC_ERR_STATE;
    if (ctx->state == H264ENC_STATE_RUNNING) return H264ENC_ERR_STATE;
    if (h264enc_cfg_check(cfg) != H264ENC_CFG_OK) return H264ENC_ERR_CFG;
    if (cfg->use_irq && (!ctx->hal->irq_arm || !ctx->hal->irq_wait)) return H264ENC_ERR_CFG;
    ctx->cfg = *cfg;
    if (ctx->cfg.timeout_us == 0u) ctx->cfg.timeout_us = DEFAULT_TIMEOUT_US;
    ctx->gop.total = 0;            /* invalidate the frame-order cache */
    ctx->gop_last_valid = 0;
    ctx->state = H264ENC_STATE_CONFIGURED;
    return H264ENC_OK;
}

/* ---- Sequence -------------------------------------------------------------- */
int h264enc_wait_idle(const struct h264enc_hal *hal, uint32_t timeout_us)
{
    if (!hal) return H264ENC_ERR_PARAM;
    const uint64_t end = hal->now_us(hal->ctx) + timeout_us;
    do {
        if ((rd(hal, H264ENC_REG_STAT) & H264ENC_STAT_BUSY) == 0u) return H264ENC_OK;
        hal->delay_us(hal->ctx, 0);
    } while (hal->now_us(hal->ctx) < end);
    return H264ENC_ERR_BUSY_STUCK;
}

uint32_t h264enc_read_reg(const struct h264enc_ctx *ctx, uint32_t off)
{
    return rd(ctx->hal, off);
}

int h264enc_start(struct h264enc_ctx *ctx, uint32_t refm_addr)
{
    if (!ctx) return H264ENC_ERR_PARAM;
    if (ctx->state < H264ENC_STATE_CONFIGURED) return H264ENC_ERR_STATE;
    if (refm_addr % H264ENC_REFM_ALIGN) return H264ENC_ERR_ALIGN;
    const struct h264enc_hal *hal = ctx->hal;
    const struct h264enc_cfg *c = &ctx->cfg;
    int err;

    ctx->state = H264ENC_STATE_ERROR;   /* until the sequence registers are written */
    if (ctx->wa_mask & H264ENC_WA2_IDLE_RESET) {
        err = h264enc_wa2_idle_reset(hal, IDLE_TIMEOUT_US, &ctx->last_stat);
    } else {
        wr(hal, H264ENC_REG_SCON, 0);
        barrier(hal);
        err = h264enc_wait_idle(hal, IDLE_TIMEOUT_US);
    }
    if (err) return err;
    wr(hal, H264ENC_REG_PERF_STATUS, H264ENC_PERF_VALID);   /* clear a stale snapshot */
    if (hal->mem_zero(hal->ctx, refm_addr, h264enc_refm_bytes(c->width, c->height)) != 0)
        return H264ENC_ERR_MEM;
    barrier(hal);
    wr(hal, H264ENC_REG_FMSIZE, H264ENC_FMSIZE(c->width, c->height));
    wr(hal, H264ENC_REG_DFCON, c->dfcon);
    wr(hal, H264ENC_REG_SPARA0, H264ENC_SPARA0(c->qp, c->gop_n, c->gop_m));
    wr(hal, H264ENC_REG_SPARA1, H264ENC_SPARA1(c->frames));
    wr(hal, H264ENC_REG_SPARA2, H264ENC_SPARA2(c->crop_bottom, c->slice_qp_delta));
    wr(hal, H264ENC_REG_REFM, refm_addr);
    barrier(hal);
    ctx->refm = refm_addr;
    ctx->next_index = 0;
    ctx->perf_lag = 0;
    ctx->state = H264ENC_STATE_RUNNING;
    return H264ENC_OK;
}

int h264enc_next_frame(struct h264enc_ctx *ctx, struct h264enc_frame_info *fi)
{
    if (!ctx || !fi) return H264ENC_ERR_PARAM;
    if (ctx->state == H264ENC_STATE_DONE) return H264ENC_ERR_DONE;
    if (ctx->state != H264ENC_STATE_RUNNING) return H264ENC_ERR_STATE;
    return h264enc_frame_info(ctx, ctx->next_index, fi);
}

static int frame_done(uint32_t stat, uint32_t expected)
{
    return (stat & H264ENC_STAT_NORMAL) && H264ENC_STAT_FMCNT(stat) == expected;
}

int h264enc_encode_frame(struct h264enc_ctx *ctx, uint32_t cmb_addr, uint32_t nal_addr,
                         uint32_t nal_cap, int final, struct h264enc_frame_stats *st)
{
    struct h264enc_frame_stats local;
    struct h264enc_frame_info fi;
    if (!ctx) return H264ENC_ERR_PARAM;
    if (ctx->state == H264ENC_STATE_DONE) return H264ENC_ERR_DONE;
    if (ctx->state != H264ENC_STATE_RUNNING) return H264ENC_ERR_STATE;
    if (!st) st = &local;
    zero(st, (uint32_t)sizeof *st);
    if (nal_cap == 0u) return H264ENC_ERR_PARAM;
    const int keep_nal = nal_addr == H264ENC_NAL_KEEP;
    if ((cmb_addr % H264ENC_CMB_ALIGN) || (!keep_nal && (nal_addr % H264ENC_NAL_ALIGN))) return H264ENC_ERR_ALIGN;
    if (keep_nal && ctx->next_index == 0u) return H264ENC_ERR_PARAM;
    const struct h264enc_hal *hal = ctx->hal;
    const struct h264enc_cfg *c = &ctx->cfg;
    const uint32_t index = ctx->next_index;
    int err = h264enc_frame_info(ctx, index, &fi);
    if (err) return err;
    st->index = index;
    st->display = fi.display;
    st->type = fi.type;

    /* FMCNT counts frames done + 1: frame `index` is done at index + 2. */
    const uint32_t expected = (index + 2u) & 0xFFFFu;
    const uint32_t use_irq = c->use_irq;
    uint32_t stat = 0;

    wr(hal, H264ENC_REG_CMB, cmb_addr);
    if (!keep_nal) wr(hal, H264ENC_REG_NAL, nal_addr);
    wr(hal, H264ENC_REG_SPARA1, H264ENC_SPARA1(c->frames));
    barrier(hal);
    if (use_irq && hal->irq_arm(hal->ctx) != 0) {
        ctx->state = H264ENC_STATE_ERROR;
        return H264ENC_ERR_IRQ;
    }
    wr(hal, H264ENC_REG_SCON, H264ENC_SCON_ECE | (use_irq ? H264ENC_SCON_GIE : 0u) |
                                  (final ? H264ENC_SCON_STOP : 0u));

    const uint64_t end = hal->now_us(hal->ctx) + c->timeout_us;
    for (;;) {
        if (use_irq) {
            const uint64_t now = hal->now_us(hal->ctx);
            const int r = hal->irq_wait(hal->ctx, now < end ? (uint32_t)(end - now) : 0u);
            if (r < 0) { err = H264ENC_ERR_IRQ; break; }
            if (r > 0) st->irqs++;
        }
        stat = rd(hal, H264ENC_REG_STAT);   /* also clears the interrupt line */
        if (stat & H264ENC_STAT_ERROR) { err = H264ENC_ERR_STAT; break; }
        if (frame_done(stat, expected)) break;
        if (hal->now_us(hal->ctx) >= end) { err = H264ENC_ERR_TIMEOUT; break; }
        if (use_irq) {
            if (hal->irq_arm(hal->ctx) != 0) { err = H264ENC_ERR_IRQ; break; }
        } else {
            hal->delay_us(hal->ctx, 0);
        }
    }
    wr(hal, H264ENC_REG_SCON, 0);   /* disable before reading the results */
    barrier(hal);
    st->stat = stat;
    ctx->last_stat = stat;
    if (err) {
        ctx->state = H264ENC_STATE_ERROR;
        return err;
    }
    if (h264enc_wait_idle(hal, IDLE_TIMEOUT_US) != H264ENC_OK) {
        ctx->state = H264ENC_STATE_ERROR;
        return H264ENC_ERR_BUSY_STUCK;
    }

    const uint32_t bytes = rd(hal, H264ENC_REG_STM_LEN) * 4u;
    st->nal_bytes = bytes;
    if (bytes == 0u || bytes > nal_cap) {
        ctx->state = H264ENC_STATE_ERROR;
        return H264ENC_ERR_NAL_LEN;
    }
    if (!h264enc_wa3_slack_ok(bytes, nal_cap)) st->flags |= H264ENC_FRAME_SLACK_LOW;   /* WA3 */

    /* PERF snapshot of this activation: valid and ordinal == FMCNT - 1.
     * The completion can precede the final deblocking retirement, so
     * `valid` alone may still show the previous frame. Not fatal.
     * The PERF block can miss an activation (FX1 FPGA image, NPU on the same
     * DDR): its ordinal then stays behind until the next sequence. That frame
     * waits for the time limit; the later ones expect the new ordinal. */
    const uint32_t ordinal = (index + 1u - ctx->perf_lag) & 0xFFFFu;
    const uint64_t pend = hal->now_us(hal->ctx) + PERF_TIMEOUT_US;
    do {
        const uint32_t perf = rd(hal, H264ENC_REG_PERF_STATUS);
        if ((perf & H264ENC_PERF_VALID) && H264ENC_PERF_ORDINAL(perf) == ordinal) {
            st->perf_status = perf;
            st->cycles = rd(hal, H264ENC_REG_PERF_CYCLES);
            st->mem_wait = rd(hal, H264ENC_REG_PERF_MEM_WAIT);
            st->rd_bytes = rd(hal, H264ENC_REG_PERF_RD_BYTES);
            st->wr_bytes = rd(hal, H264ENC_REG_PERF_WR_BYTES);
            st->perf_valid = 1u;
            break;
        }
        st->perf_status = perf;
        hal->delay_us(hal->ctx, 0);
    } while (hal->now_us(hal->ctx) < pend);
    if (!st->perf_valid && (st->perf_status & H264ENC_PERF_VALID))
        ctx->perf_lag = (ctx->perf_lag + ordinal - H264ENC_PERF_ORDINAL(st->perf_status)) & 0xFFFFu;

    ctx->next_index = index + 1u;
    if (final || ctx->next_index >= c->frames) ctx->state = H264ENC_STATE_DONE;
    return H264ENC_OK;
}

int h264enc_stop(struct h264enc_ctx *ctx)
{
    if (!ctx) return H264ENC_ERR_PARAM;
    if (ctx->state == H264ENC_STATE_NONE) return H264ENC_ERR_STATE;
    const struct h264enc_hal *hal = ctx->hal;
    wr(hal, H264ENC_REG_SCON, 0);
    barrier(hal);
    const int err = h264enc_wait_idle(hal, IDLE_TIMEOUT_US);
    if (ctx->state > H264ENC_STATE_CONFIGURED) ctx->state = H264ENC_STATE_CONFIGURED;
    return err;
}
