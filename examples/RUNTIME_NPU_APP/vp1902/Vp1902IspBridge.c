#include "Vp1902IspBridge.h"

#include <string.h>
#include "isp/neon_isp_claim.h"
#include "isp/platform/fx1/fx1_isp_iq_loader.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "vp1902_iq_tables.h"

#ifdef FX1_VP1902
#include "fx1_vp1902_memory_map.h"
#include "uart.h"
#endif

#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
#ifndef FX1_ISP_TARGET_COMMON_VER_ID
#define FX1_ISP_TARGET_COMMON_VER_ID FX1_ISP_COMMON_VER_ID_RESET
#endif
#define VP1902_ISP_WIDTH  1920u
#define VP1902_ISP_HEIGHT 1080u

#ifdef FX1_VP1902
/* Standalone single-hart bare-metal CVA6 owner (no RVA atomics, MIE disabled). */
static const void *g_vp1902_isp_owner = NULL;
bool neon_isp_device_claim(const void *p)
{
    if (!p || g_vp1902_isp_owner) return false;
    g_vp1902_isp_owner = p;
    return true;
}
bool neon_isp_device_release(const void *p)
{
    if (!p || g_vp1902_isp_owner != p) return false;
    g_vp1902_isp_owner = NULL;
    return true;
}
bool neon_isp_device_available_to(const void *p)
{
    return !g_vp1902_isp_owner || g_vp1902_isp_owner == p;
}

static inline void hw_fence(void)
{
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}
static uint32_t hw_isp_read(void *u, uint32_t off)
{
    (void)u;
    hw_fence();
    uint32_t v = *(volatile const uint32_t *)(uintptr_t)(FX1_VP1902_ISP_BASE + off);
    hw_fence();
    return v;
}
static void hw_isp_write(void *u, uint32_t off, uint32_t v)
{
    (void)u;
    hw_fence();
    *(volatile uint32_t *)(uintptr_t)(FX1_VP1902_ISP_BASE + off) = v;
    hw_fence();
}
static void hw_isp_barrier(void *u)
{
    (void)u;
    hw_fence();
}
static uint32_t hw_cycles(void *u)
{
    (void)u;
    return fx1_cycles();
}

void vp1902_isp_default_port(Vp1902IspPort *port)
{
    if (!port) return;
    memset(port, 0, sizeof(*port));
    port->io.read = hw_isp_read;
    port->io.write = hw_isp_write;
    port->io.barrier = hw_isp_barrier;
    port->cycles = hw_cycles;
    port->cpu_hz = FX1_VP1902_CLOCK_HZ;
    port->ch2_rgb_base = FX1_VP1902_CH2_RGB_BASE;
    port->ch2_rgb_stride = FX1_VP1902_CH2_RGB_STRIDE;
}
#else
void vp1902_isp_default_port(Vp1902IspPort *port)
{
    if (port) memset(port, 0, sizeof(*port));
}
#endif

static inline uint32_t isp_rd(const Vp1902IspBridge *br, uint32_t off)
{
    return br->port.io.read(br->port.io.user, off);
}
static inline void isp_wr(const Vp1902IspBridge *br, uint32_t off, uint32_t val)
{
    br->port.io.write(br->port.io.user, off, val);
}
static inline void isp_bar(const Vp1902IspBridge *br)
{
    br->port.io.barrier(br->port.io.user);
}
static inline uint32_t isp_now(const Vp1902IspBridge *br)
{
    return br->port.cycles(br->port.cycles_user);
}
static void record_fault(Vp1902IspBridge *br, uint32_t code)
{
    if (!br->fault) br->fault = code;
}

static uint32_t port_rd(void *u, uint32_t off)
{
    const Vp1902IspBridge *br = (const Vp1902IspBridge *)u;
    return br->port.io.read(br->port.io.user, off);
}
static void port_wr(void *u, uint32_t off, uint32_t val)
{
    const Vp1902IspBridge *br = (const Vp1902IspBridge *)u;
    br->port.io.write(br->port.io.user, off, val);
}
static void port_bar(void *u)
{
    const Vp1902IspBridge *br = (const Vp1902IspBridge *)u;
    br->port.io.barrier(br->port.io.user);
}
/* VP1902 CVA6 has cache disabled; explicit fence keeps CPU/ODMA ordering intact. */
static void port_prepare(void *u, uint32_t a, uint32_t n, bool out)
{
    (void)a; (void)n; (void)out;
    port_bar(u);
}
static void port_complete(void *u, uint32_t a, uint32_t n)
{
    (void)a; (void)n;
    port_bar(u);
}
static bool port_attach(void *u) { (void)u; return true; }
static void port_detach(void *u) { (void)u; }

void vp1902_isp_fill_baseline_profile(fx1_isp_profile_t *p)
{
    memset(p, 0, sizeof(*p));
    p->abi = FX1_ISP_PROFILE_ABI;
    fx1_isp_iq_payload_t *q = &p->iq;
    q->input.width = VP1902_ISP_WIDTH;
    q->input.height = VP1902_ISP_HEIGHT;
    q->blc.enabled = IQ_BLC_CTRL & 1u;
    q->blc.range_scale_enabled = (IQ_BLC_GAIN_SEL >> 8) & 1u;
    q->blc.pedestal = IQ_BLC_OFS_G0_DFT;
    q->blc.scale_q16[0] = IQ_BLC_SCALE_G0_R;
    q->blc.scale_q16[1] = IQ_BLC_SCALE_G0_GR;
    q->blc.scale_q16[2] = IQ_BLC_SCALE_G0_GB;
    q->blc.scale_q16[3] = IQ_BLC_SCALE_G0_B;
    q->lsc.enabled = IQ_LSC_CTRL & 1u;
    q->lsc.nx = IQ_LSC_NX;
    q->lsc.ny = IQ_LSC_NY;
    q->lsc.strength_q16 = IQ_LSC_STRENGTH;
    memcpy(q->lsc.gain_q18, lsc_table, sizeof(lsc_table));
    q->bpc.enabled = IQ_BPC_CTRL & 1u;
    q->bpc.threshold[0] = IQ_BPC_THRESH >> 16;
    q->bpc.threshold[1] = IQ_BPC_THRESH & 65535u;
    q->wb.enabled = IQ_WB_CTRL & 1u;
    q->wb.gain_q8[0] = IQ_WB_GAIN_R;
    q->wb.gain_q8[1] = IQ_WB_GAIN_G;
    q->wb.gain_q8[2] = IQ_WB_GAIN_B;
    q->dg.enabled = IQ_DG_CTRL & 1u;
    q->dg.gain_q8 = IQ_DG_GAIN;
    q->demosaic.width = VP1902_ISP_WIDTH;
    q->demosaic.height = VP1902_ISP_HEIGHT;
    q->ccm.enabled = IQ_CCM_CTRL & 1u;
    q->ccm.updated = (IQ_CCM_CTRL >> 2) & 1u;
    memcpy(q->ccm.matrix_q3_9, ccm_table, sizeof(ccm_table));
    q->gamma.enabled = IQ_GAMMA_CTRL & 1u;
    memcpy(q->gamma.curve, gamma_table, sizeof(gamma_table));
    q->csc.standard = IQ_CSC_CTRL;
    q->csc.contrast_q8 = 256u;
    q->csc.chroma_matrix_q14[0] = 16384;
    q->csc.chroma_matrix_q14[3] = 16384;
    q->gtm.enabled = IQ_GTM_CTRL & 1u;
    q->gtm.key_q8 = IQ_GTM_KEY;
    q->gtm.lwhite_q8 = IQ_GTM_LWHITE;
    q->gtm.roi_log2 = IQ_GTM_ROI_LOG2;
    q->cnf.enabled = IQ_CNF_CTRL & 1u;
    q->cnf.updated = (IQ_CNF_CTRL >> 2) & 1u;
    q->cnf.mas_valid = 1u;
    q->cnf.gf_eps = IQ_CNF_GF_EPS;
    q->cnf.blend_q8 = FX1_ISP_TUNE_CNF_BLEND_RESET;
    q->noise.enabled = IQ_NR_2D_CTRL & 1u;
    q->noise.mode = FX1_ISP_TUNE_NR_CTRL_MODE_RESET;
    q->noise.levels = FX1_ISP_TUNE_NR_CTRL_LEVELS_RESET;
    q->noise.median_enabled = FX1_ISP_TUNE_NR_CTRL_MEDIAN_EN_RESET;
    q->noise.variance_scale_q8 = FX1_ISP_TUNE_NR_SCALE_RESET;
    q->noise.variance_max = FX1_ISP_TUNE_NR_LIMITS_MAX_RESET;
    q->noise.blend_q8 = FX1_ISP_TUNE_NR_BLEND_RESET;
    q->noise.seed_variance = FX1_ISP_TUNE_NR_SEED_RESET;
    for (unsigned i = 0; i < 4u; ++i) {
        q->noise.subband_scale_q8[i] = 256u;
        q->noise.subband_l2_scale_q8[i] = 256u;
        q->noise.subband_l3_scale_q8[i] = 256u;
    }
    q->ee.enabled = IQ_EE_CTRL & 1u;
    q->ee.alpha_q15 = IQ_EE_ALPHA;
    q->ee.beta_q15 = IQ_EE_BETA;
    q->ee.clamp_pos = IQ_EE_CLAMP & 255u;
    q->ee.clamp_neg = (IQ_EE_CLAMP >> 8) & 255u;
    memcpy(q->ee.luma_q15, ee_table, 64u * sizeof(uint16_t));
    memcpy(q->ee.activity_q15, ee_table + 64u, 64u * sizeof(uint16_t));
    memcpy(q->ee.contrast_pos_q15, ee_table + 128u, 32u * sizeof(uint16_t));
    memcpy(q->ee.contrast_neg_q15, ee_table + 160u, 32u * sizeof(uint16_t));
    q->resizer.input_width = VP1902_ISP_WIDTH;
    q->resizer.input_height = VP1902_ISP_HEIGHT;
    q->output.width = VP1902_ISP_WIDTH;
    q->output.height = VP1902_ISP_HEIGHT;
    /* CH2-only RGB888 mode: no NV12 output strides, no 3A stats leases needed. */
    q->output.y_stride_bytes = 0u;
    q->output.uv_stride_bytes = 0u;
    p->statistics = (fx1_isp_statistics_config_t){0};
}

static bool wait_recovery(const Vp1902IspBridge *br, uint32_t previous, bool new_request)
{
    const uint32_t t0 = isp_now(br);
    const uint32_t timeout = 2u * br->port.cpu_hz;
    do {
        const uint32_t s = isp_rd(br, R(COMMON_RECOVERY_STATUS));
        if (!(s & M(COMMON_RECOVERY_STATUS_BUSY)) &&
            (!new_request ||
             ((s & M(COMMON_RECOVERY_STATUS_DONE)) &&
              isp_rd(br, R(COMMON_RECOVERY_SEQUENCE)) == previous + 1u))) {
            return true;
        }
    } while ((uint32_t)(isp_now(br) - t0) < timeout);
    return false;
}

static bool takeover(const Vp1902IspBridge *br)
{
    if (!wait_recovery(br, 0u, false)) return false;
    const uint32_t seq = isp_rd(br, R(COMMON_RECOVERY_SEQUENCE));
    isp_wr(br, R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
    if (!wait_recovery(br, seq, true)) return false;
    isp_wr(br, R(COMMON_RECOVERY_STATUS), M(COMMON_RECOVERY_STATUS_DONE));
    isp_wr(br, R(DMA_CTRL), 0u);
    isp_wr(br, R(COMMON_CTRL), 0u);
    isp_wr(br, R(TUNE_MODE), 0u);
    isp_wr(br, R(LSC_CTRL), 0u);
    isp_bar(br);
    if (isp_rd(br, R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY)) {
        isp_wr(br, R(LSC_LOAD_CTRL), M(LSC_LOAD_CTRL_LOAD_ABORT));
    }
    const uint32_t t0 = isp_now(br);
    const uint32_t timeout = 2u * br->port.cpu_hz;
    while ((isp_rd(br, R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY)) ||
           (isp_rd(br, R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_PREP_BUSY))) {
        if ((uint32_t)(isp_now(br) - t0) >= timeout) return false;
    }
    if (isp_rd(br, R(TUNE_MODE)) || isp_rd(br, R(DMA_CTRL)) ||
        (isp_rd(br, R(COMMON_CTRL)) & M(COMMON_CTRL_ISP_EN)) || isp_rd(br, R(LSC_CTRL))) {
        return false;
    }
    const uint32_t regs[] = {R(TUNE_ERROR), R(DMA_ERR), R(LSC_ERROR), R(EE_STATUS)};
    const uint32_t masks[] = {
        FX1_ISP_TUNE_ERROR_W1C_MASK, FX1_ISP_DMA_ERR_W1C_MASK,
        FX1_ISP_LSC_ERROR_W1C_MASK, FX1_ISP_EE_STATUS_W1C_MASK
    };
    for (unsigned i = 0; i < 4u; ++i) {
        const uint32_t flags = isp_rd(br, regs[i]) & masks[i];
        if (flags) isp_wr(br, regs[i], flags);
    }
    isp_bar(br);
    for (unsigned i = 0; i < 4u; ++i) {
        if (isp_rd(br, regs[i]) & masks[i]) return false;
    }
    return true;
}

static bool frame_is_newer(uint32_t candidate, uint32_t current)
{
    return (int32_t)(candidate - current) > 0;
}

void vp1902_isp_pump(Vp1902IspBridge *br)
{
    if (!br || !br->started || br->returning) return;

    /* Keep 568-byte observation on zero-wait-state DATA BRAM stack (avoids uncached DDR3 memset/memcpy
     * contention with NPU DFC bursts); mirror only ingress_ready for boot init. */
    neon_isp_session_observation_t obs;
    neon_camera_result_t r = br->ops->poll(&br->backend, &obs);
    if (!br->observation.hardware.ingress_ready && obs.hardware.ingress_ready) {
        br->observation.hardware.ingress_ready = true;
    }
    if (r != NEON_CAMERA_OK && r != NEON_CAMERA_NO_DATA && r != NEON_CAMERA_PENDING) {
        record_fault(br, 0xF200u + (uint32_t)r);
    }
    const neon_isp_session_observation_t *o = &obs;
    br->stream_error_seen = o->hardware.stream_error_seen;
    br->stream_drops = o->hardware.stream_drops;
    if (o->flags & NEON_ISP_OBS_FAULT) {
        record_fault(br, 0xF300u);
    }
    if (br->port.on_observation) {
        br->port.on_observation(br->port.obs_user, o);
    }

    uint32_t release_mask = 0u;
    if (o->output_count > 0u) {
        int best_idx = -1;
        for (unsigned i = 0u; i < o->output_count; ++i) {
            const neon_isp_frame_identity_t *id = &o->outputs[i].identity;
            ++br->total_frames;
            br->last_frame_id = id->ingress_frame;
            br->last_profile_id = id->profile_id;

            const bool want_capture = br->capture_armed || br->keep_latest;
            const bool usable = want_capture && !br->fault &&
                ((id->valid & (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE)) ==
                 (NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE)) &&
                o->outputs[i].rgb.valid && o->outputs[i].rgb.bytes >= FX1_ISP_CH2_RGB_SLOT_BYTES;
            if (usable) {
                if (best_idx < 0 ||
                    frame_is_newer(id->ingress_frame, o->outputs[best_idx].identity.ingress_frame)) {
                    best_idx = (int)i;
                }
            }
        }

        for (unsigned i = 0u; i < o->output_count; ++i) {
            const uint32_t bit = 1u << o->outputs[i].slot;
            if ((int)i == best_idx) {
                const neon_isp_frame_identity_t *wid = &o->outputs[i].identity;
                if (br->captured_valid) {
                    /* Replace previously captured-but-unclaimed slot with even newer frame. */
                    if (frame_is_newer(wid->ingress_frame, br->captured.frame_id)) {
                        const uint32_t old_bit = 1u << br->captured.slot;
                        br->held_mask &= ~old_bit;
                        release_mask |= old_bit;
                        ++br->captured.recycled_stale;
                        ++br->stale_recycled_total;
                    } else {
                        release_mask |= bit;
                        ++br->stale_recycled_total;
                        continue;
                    }
                }
                /* Enforce strict single-slot lock invariant (popcount(held_mask) <= 1):
                 * release any stale bit before locking the newest slot so 3/4 slots always rotate for ISP. */
                if (br->held_mask & ~bit) {
                    release_mask |= (br->held_mask & ~bit);
                }
                br->held_mask = bit;
                br->captured.slot = o->outputs[i].slot;
                br->captured.frame_id = wid->ingress_frame;
                br->captured.profile_id = wid->profile_id;
                br->captured.rgb_addr = o->outputs[i].rgb.address;
                br->captured.rgb_bytes = o->outputs[i].rgb.bytes;
                br->captured.sof_ts = wid->output_sof;
                br->captured.eof_ts = wid->output_eof;
                br->captured.stream_errors = wid->stream_errors;
                br->captured.done_csr_locked = isp_rd(br, R(CH2_ODMA_BUF_DONE)) & 15u;
                br->captured.free_csr_locked = isp_rd(br, R(CH2_ODMA_BUF_FREE)) & 15u;
                br->captured.done_csr_released = 0u;
                br->captured.free_csr_released = 0u;
                br->captured_valid = true;
            } else {
                release_mask |= bit;
                if (br->capture_armed) {
                    ++br->captured.recycled_stale;
                    ++br->stale_recycled_total;
                }
            }
        }
    }

    /* Always recycle any published slot that is not actively locked by the consumer. */
    release_mask |= br->backend.published & ~br->held_mask;
    if (release_mask && !br->backend.stopping) {
        r = br->ops->release_outputs(&br->backend, release_mask);
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_BUSY) {
            record_fault(br, 0xF400u + (uint32_t)r);
        }
    }
}

void vp1902_isp_pump_fast(Vp1902IspBridge *br)
{
    if (!br || !br->started || br->returning) return;
    /* 1-CSR fast check: only invoke full poll() when a non-held CH2 slot actually completed. */
    const uint32_t done = isp_rd(br, R(CH2_ODMA_BUF_DONE)) & 15u;
    if (((done | br->backend.published) & ~br->held_mask) == 0u) {
        return;
    }
    vp1902_isp_pump(br);
}

int vp1902_isp_init(Vp1902IspBridge *br, const Vp1902IspPort *port)
{
    if (!br || !port || !port->io.read || !port->io.write || !port->io.barrier ||
        !port->cycles || port->cpu_hz == 0u) {
        return -1;
    }
    memset(br, 0, sizeof(*br));
    br->port = *port;
    if (port->initial_profile) {
        br->profile = *port->initial_profile;
    } else {
        vp1902_isp_fill_baseline_profile(&br->profile);
    }

    br->config = (neon_isp_session_config_t){
        .width = VP1902_ISP_WIDTH,
        .height = VP1902_ISP_HEIGHT,
        .y_stride = 0u,
        .uv_stride = 0u,
        .dma_alignment = 16u,
        .raw_depth = 10u,
        .bayer_pattern = 0u,
        .source = NEON_ISP_SOURCE_STREAM,
        .input_policy = NEON_ISP_INPUT_PAD,
        .stream_drop = true,
        .output_rgb888_640x640 = true,
        .stats_capture_mask = br->profile.statistics.engines,
    };

    if (!fx1_isp_iq_valid(&br->profile) || !fx1_isp_iq_geometry(&br->profile, &br->config)) {
        record_fault(br, 0xF100u);
        return -2;
    }
    const uint32_t ver_id = isp_rd(br, R(COMMON_VER_ID));
    const bool ver_ok = (ver_id == 0x00010007u || ver_id == 0x00010008u ||
                         ver_id == FX1_ISP_TARGET_COMMON_VER_ID);
    if (!ver_ok ||
        isp_rd(br, R(TUNE_ID)) != FX1_ISP_TUNE_ID_RESET) {
        record_fault(br, 0xF101u);
        return -3;
    }
    if (!takeover(br)) {
        record_fault(br, 0xF500u);
        return -4;
    }

    br->ops = fx1_isp_backend_ops();
    fx1_isp_backend_port_t bport = {
        .io = {br, port_rd, port_wr, port_bar},
        .prepare = port_prepare,
        .complete = port_complete,
        .attach = port_attach,
        .detach = port_detach,
    };
    if (fx1_isp_backend_init(&br->backend, &bport) != NEON_CAMERA_OK) {
        record_fault(br, 0xF600u);
        return -5;
    }
    br->backend.ch1_only = false;
    br->backend.ch2_rgb = true;
    br->backend.ch2_only = true;
    br->backend.ch2_rgb_base = port->ch2_rgb_base;
    br->backend.ch2_rgb_slot_stride = port->ch2_rgb_stride;
    br->backend.vp_direct_ingress = false;

    neon_camera_result_t r = br->ops->claim(&br->backend, br);
    if (r != NEON_CAMERA_OK) {
        record_fault(br, 0xF800u + (uint32_t)r);
        return -6;
    }
    neon_isp_session_profile_t prof = {&br->profile, sizeof(br->profile), 1u};
    r = br->ops->begin(&br->backend, &br->config, &prof);
    if (r != NEON_CAMERA_PENDING && r != NEON_CAMERA_OK) {
        record_fault(br, 0xF700u + (uint32_t)r);
        br->ops->release(&br->backend, br);
        return -7;
    }
    br->started = true;

    const uint32_t t0 = isp_now(br);
    const uint32_t timeout = 2u * br->port.cpu_hz;
    while (!br->observation.hardware.ingress_ready && !br->fault &&
           (uint32_t)(isp_now(br) - t0) < timeout) {
        vp1902_isp_pump(br);
    }
    if (!br->observation.hardware.ingress_ready && !br->fault) {
        record_fault(br, 0xF900u);
    }
    if (!br->fault && (((isp_rd(br, R(OUTPUT_ENABLE)) & 7u) != 4u) ||
                       ((isp_rd(br, R(CH1_ODMA_BUF_FREE)) & 15u) != 0u))) {
        record_fault(br, 0xF901u);
    }
    return br->fault ? -8 : 0;
}

void vp1902_isp_set_keep_latest(Vp1902IspBridge *br, bool enable)
{
    if (!br || !br->started) return;
    if (enable) {
        /* Guarantee at most 1 slot locked before enabling keep_latest (3/4 slots always free for ISP). */
        const uint32_t keep_bit = br->captured_valid ? (1u << br->captured.slot) : 0u;
        if (br->held_mask & ~keep_bit) {
            br->held_mask = keep_bit;
            vp1902_isp_pump(br);
        }
        br->keep_latest = true;
        return;
    }
    br->keep_latest = false;
    if (!br->capture_armed && br->captured_valid) {
        const uint32_t bit = 1u << br->captured.slot;
        br->held_mask &= ~bit;
        br->captured_valid = false;
        vp1902_isp_pump(br);
    }
}

int vp1902_isp_acquire_latest(Vp1902IspBridge *br, uint32_t timeout_cycles, Vp1902IspFrame *out)
{
    if (!br || !out || !br->started || br->fault || br->backend.stopping) {
        return -1;
    }
    /* Fast zero-wait path: when keep_latest pre-latched the newest CH2 slot during NPU,
     * do one fresh poll to pick up any even newer EOF and hand it over immediately (<5 us). */
    if (br->keep_latest) {
        vp1902_isp_pump(br);
        br->keep_latest = false;
        if (br->captured_valid && !br->fault) {
            *out = br->captured;
            br->captured_valid = false;
            return 0;
        }
    }
    /* Release any stale held slot if caller recovered from an earlier error. */
    if (br->held_mask) {
        br->held_mask = 0u;
        br->captured_valid = false;
        vp1902_isp_pump(br);
    }
    memset(&br->captured, 0, sizeof(br->captured));
    br->captured_valid = false;
    br->capture_armed = true;

    const uint32_t t0 = isp_now(br);
    do {
        vp1902_isp_pump(br);
        if (br->captured_valid || br->fault) break;
    } while ((uint32_t)(isp_now(br) - t0) < timeout_cycles);

    br->capture_armed = false;
    if (!br->captured_valid || br->fault) {
        br->held_mask = 0u;
        br->captured_valid = false;
        vp1902_isp_pump(br);
        return -1;
    }
    *out = br->captured;
    br->captured_valid = false;
    return 0;
}

int vp1902_isp_release_frame(Vp1902IspBridge *br, Vp1902IspFrame *frame)
{
    if (!br || !frame || !br->started || frame->slot >= FX1_ISP_CH2_RGB_SLOT_COUNT) {
        return -1;
    }
    const uint32_t bit = 1u << frame->slot;
    br->held_mask &= ~bit;
    br->captured_valid = false;

    if (br->backend.published & bit) {
        neon_camera_result_t r = NEON_CAMERA_BUSY;
        for (unsigned tries = 0u; tries < 64u; ++tries) {
            r = br->ops->release_outputs(&br->backend, bit);
            if (r != NEON_CAMERA_BUSY) break;
            isp_bar(br);
        }
        /* Transient NEON_CAMERA_BUSY is non-fatal (matches vp1902_isp_pump): held_mask bit is
         * already cleared, so the next vp1902_isp_pump() automatically returns it to FREE. */
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_BUSY) {
            record_fault(br, 0xF410u + (uint32_t)r);
            return -2;
        }
    }
    /* Immediately recycle any other non-held published slots so CH2_ODMA_BUF_FREE recovers now. */
    const uint32_t extra = br->backend.published & ~br->held_mask;
    if (extra && !br->backend.stopping) {
        (void)br->ops->release_outputs(&br->backend, extra);
    }
    frame->done_csr_released = isp_rd(br, R(CH2_ODMA_BUF_DONE)) & 15u;
    frame->free_csr_released = isp_rd(br, R(CH2_ODMA_BUF_FREE)) & 15u;
    return 0;
}

static bool finish_return(Vp1902IspBridge *br)
{
    if (!wait_recovery(br, br->return_sequence, true)) return false;
    isp_wr(br, R(COMMON_RECOVERY_STATUS), M(COMMON_RECOVERY_STATUS_DONE));
    isp_wr(br, R(TUNE_MODE), 0u);
    isp_wr(br, R(DMA_CTRL), 0u);
    isp_wr(br, R(COMMON_CTRL), 0u);
    isp_bar(br);
    if (br->started) br->ops->release(&br->backend, br);
    br->started = false;
    br->held_mask = 0u;
    br->captured_valid = false;
    br->capture_armed = false;
    br->keep_latest = false;
    br->returning = false;
    return true;
}

bool vp1902_isp_stop(Vp1902IspBridge *br)
{
    if (!br) return true;
    if (br->returning) return finish_return(br);
    if (!br->started) {
        if (!wait_recovery(br, 0u, false)) return false;
        br->return_sequence = isp_rd(br, R(COMMON_RECOVERY_SEQUENCE));
        br->returning = true;
        isp_wr(br, R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
        return finish_return(br);
    }

    br->capture_armed = false;
    br->keep_latest = false;
    br->captured_valid = false;
    br->held_mask = 0u;
    (void)br->ops->stop(&br->backend);

    const uint32_t t0 = isp_now(br);
    const uint32_t timeout = 2u * br->port.cpu_hz;
    do {
        (void)br->ops->poll(&br->backend, &br->observation);
        const uint32_t p = br->backend.published;
        if (p) (void)br->ops->release_outputs(&br->backend, p);
        if ((br->observation.flags & NEON_ISP_OBS_DRAINED) && !br->backend.published &&
            !(isp_rd(br, R(CH2_ODMA_BUF_DONE)) & 15u)) {
            br->return_sequence = isp_rd(br, R(COMMON_RECOVERY_SEQUENCE));
            br->returning = true;
            isp_wr(br, R(COMMON_CTRL), M(COMMON_CTRL_SOFT_RST));
            return finish_return(br);
        }
    } while ((uint32_t)(isp_now(br) - t0) < timeout);
    return false;
}

void vp1902_isp_get_status(const Vp1902IspBridge *br, Vp1902IspStatus *st)
{
    if (!br || !st) return;
    memset(st, 0, sizeof(*st));
    st->common_ver_id = isp_rd(br, R(COMMON_VER_ID));
    st->tune_id = isp_rd(br, R(TUNE_ID));
    st->tune_rev = isp_rd(br, R(TUNE_REV));
    st->output_enable = isp_rd(br, R(OUTPUT_ENABLE));
    st->common_status = isp_rd(br, R(COMMON_STATUS));
    st->dma_ctrl = isp_rd(br, R(DMA_CTRL));
    st->dma_stat = isp_rd(br, R(DMA_STAT));
    st->input_stream_frames = isp_rd(br, R(INPUT_STREAM_FRAME_COUNT));
    st->ch1_frame_count = isp_rd(br, R(CH1_ODMA_FRAME_COUNT));
    st->ch1_buf_done = isp_rd(br, R(CH1_ODMA_BUF_DONE));
    st->ch1_buf_free = isp_rd(br, R(CH1_ODMA_BUF_FREE));
    st->ch2_frame_count = isp_rd(br, R(CH2_ODMA_FRAME_COUNT));
    st->ch2_buf_done = isp_rd(br, R(CH2_ODMA_BUF_DONE));
    st->ch2_buf_free = isp_rd(br, R(CH2_ODMA_BUF_FREE));
    for (unsigned i = 0u; i < 4u; ++i) {
        st->ch2_slot_frame[i] = isp_rd(br, R(TUNE_CH2_BUF0_FRAME) + 4u * i);
    }
    st->ch2_geom_status = isp_rd(br, R(CH2_GEOMETRY_STATUS));
    st->ch2_out_w = isp_rd(br, R(CH2_RESIZER_OUT_W));
    st->ch2_out_h = isp_rd(br, R(CH2_RESIZER_OUT_H));
    st->tune_error = isp_rd(br, R(TUNE_ERROR));
    st->dma_err = isp_rd(br, R(DMA_ERR));
    st->lsc_error = isp_rd(br, R(LSC_ERROR));
    st->total_frames = br->total_frames;
    st->last_frame_id = br->last_frame_id;
    st->last_profile_id = br->last_profile_id;
    st->stream_error_seen = br->stream_error_seen;
    st->stream_drops = br->stream_drops;
    st->stale_recycled_total = br->stale_recycled_total;
    st->fault = br->fault;
    st->started = br->started;
}
