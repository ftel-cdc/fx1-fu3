#include "fx1_isp_backend.h"
#include "fx1_isp_profile_txn.h"
#include "fx1_isp_iq_loader.h"
#include "fx1_isp_stats.h"
#include "isp/neon_isp_geometry.h"
#include "isp/neon_isp_claim.h"
#include "fx1_isp/fx1_isp_csr.h"
#include "fx1_isp/fx1_isp_csr_ext.h"
#ifndef FX1_ISP_COMMON_VER_ID_V107
#define FX1_ISP_COMMON_VER_ID_V107 0x00010007u
#endif
#ifndef FX1_ISP_COMMON_VER_ID_V108
#define FX1_ISP_COMMON_VER_ID_V108 0x00010008u
#endif
#ifndef FX1_ISP_TARGET_COMMON_VER_ID
#define FX1_ISP_TARGET_COMMON_VER_ID FX1_ISP_COMMON_VER_ID_RESET
#endif
static inline bool fx1_isp_ver_id_ok(uint32_t v)
{
    return v == FX1_ISP_COMMON_VER_ID_V107 || v == FX1_ISP_COMMON_VER_ID_V108 ||
           v == FX1_ISP_TARGET_COMMON_VER_ID;
}
#define R(n) FX1_ISP_##n##_OFFSET
#define M(n) FX1_ISP_##n##_MASK
/* NV12 output CSR selection; shared IQ/input configuration is unchanged. */
#define O(n) (b->ch1_only ? R(CH1_##n) : R(n))
#define GEOMETRY (b->ch1_only ? R(CH1_GEOMETRY_STATUS) : R(CH0_GEOMETRY_STATUS))
static uint32_t rd(fx1_isp_backend_t *b, uint32_t r) { return b->port.io.read(b->port.io.user, r); }
static void wr(fx1_isp_backend_t *b, uint32_t r, uint32_t v) { b->port.io.write(b->port.io.user, r, v); }
static void barrier(fx1_isp_backend_t *b) { b->port.io.barrier(b->port.io.user); }
static uint32_t rgb_slot_address(const fx1_isp_backend_t *b, unsigned slot)
{ return b->ch2_rgb_base + b->ch2_rgb_slot_stride * slot; }
static bool overlaps_rgb_pool(const fx1_isp_backend_t *b,uint32_t address,uint32_t bytes)
{
    uint64_t end=(uint64_t)address+bytes;
    const uint64_t base = b->ch2_rgb_base;
    const uint64_t limit = base + (uint64_t)b->ch2_rgb_slot_stride * FX1_ISP_CH2_RGB_SLOT_COUNT;
    return bytes && (uint64_t)address<limit && base<end;
}
/* Engines ordered AEC/AWB/AF throughout diagnostics. */
static const uint32_t stat_owner[] = {R(TUNE_AEC_STATUS), R(AWB_RESULT_STATUS), R(TUNE_AF_STATUS)};
static const uint32_t stat_event[] = {R(AEC_STATUS), R(AWB_STATUS), R(AF_STATUS)};
static const uint32_t stat_drop[] = {R(TUNE_AEC_DROPS), R(AWB_DROP_COUNT), R(TUNE_AF_DROPS)};
static const uint32_t stat_cmd[] = {R(TUNE_AEC_CMD), R(AWB_RESULT_CTRL), R(TUNE_AF_CMD)};
static bool stats_empty(fx1_isp_backend_t *b)
{
    for (unsigned i = 0; i < 3; ++i)
        if (rd(b, stat_owner[i]) & (i == 1 ? 0x27u : 0x0fu)) return false;
    return true;
}
static bool idle(fx1_isp_backend_t *b)
{
    /* COMMON BUSY aggregates unretired contexts/output masters. Builder/prep
     * checks are additional requirements of IDLE writes, not timeout guesses. */
    return !(rd(b, R(COMMON_STATUS)) & M(COMMON_STATUS_BUSY)) &&
        !rd(b, R(DMA_STAT)) && !(rd(b, R(IDMA_BUF_VALID)) & 15u) &&
        !(rd(b, R(COMMON_RECOVERY_STATUS)) & M(COMMON_RECOVERY_STATUS_BUSY)) &&
        !(rd(b, R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_PREP_BUSY)) &&
        !(rd(b, R(GTM_STATUS)) & M(GTM_STATUS_BUSY)) &&
        !(rd(b, R(NR_2D_STATUS)) & M(NR_2D_STATUS_BUSY)) &&
        !(rd(b, R(TUNE_STATUS)) & M(TUNE_STATUS_CHECK_BUSY));
}
static neon_camera_result_t claim(void *device, const void *owner)
{
    fx1_isp_backend_t *b = device;
    if (!b || b->owner || !neon_isp_device_claim(owner)) return NEON_CAMERA_BUSY;
    b->owner = owner;
    return NEON_CAMERA_OK;
}
static void release(void *device, const void *owner)
{
    fx1_isp_backend_t *b = device;
    if (b->owner != owner) return;
    if (b->attached) {
        fx1_isp_irq_gate(&b->port.io);
        b->port.detach(b->port.io.user);
        b->attached = false;
    }
    (void)neon_isp_device_release(owner);
    b->owner = NULL;
}
static bool recovery_snapshot(fx1_isp_backend_t *b);
static neon_camera_result_t begin(void *device, const neon_isp_session_config_t *c,
                                   const neon_isp_session_profile_t *p)
{
    fx1_isp_backend_t *b = device;
    if (!b->owner) return NEON_CAMERA_INVALID;
    bool use_rgb = b->ch2_rgb || c->output_rgb888_640x640;
    bool ch2_only = use_rgb && !c->y_stride && !c->uv_stride;
    bool use_ch1 = !ch2_only && (b->ch1_only || use_rgb);
    uint32_t width, height;
    uint32_t required = M(TUNE_CAPS_PROFILE) | M(TUNE_CAPS_RECOVERY_REPORT) |
        M(TUNE_CAPS_FRAME_ID) | M(TUNE_CAPS_WB_GB) | M(TUNE_CAPS_AEC_LEASE) | M(TUNE_CAPS_AF_LEASE);
    if (c->input_policy == NEON_ISP_INPUT_PAD && c->bayer_pattern) required |= M(TUNE_CAPS_INPUT_PAD);
    if (c->source == NEON_ISP_SOURCE_STREAM && !b->vp_direct_ingress) required |= M(TUNE_CAPS_INPUT_STREAM);
    if (c->stats_capture_mask) required |= M(TUNE_CAPS_LEASE_GEOMETRY);
    if (c->stats_capture_mask & 2u) required |= M(TUNE_CAPS_AWB_COLOR);
    b->capabilities = rd(b, R(TUNE_CAPS));
    b->version = rd(b, R(COMMON_VER_ID)); b->tune_id = rd(b, R(TUNE_ID));
    if(!fx1_isp_profile_valid(p)) return NEON_CAMERA_UNSUPPORTED;
    required|=fx1_isp_iq_caps(p->data);
    if (!fx1_isp_profile_valid(p) || !fx1_isp_iq_geometry(p->data,c) || (c->raw_depth != 12 && c->raw_depth != 10) || neon_isp_active_geometry(c, &width, &height) != NEON_CAMERA_OK ||
        c->dma_alignment < 16 || (c->raw_stride | c->y_stride | c->uv_stride) & 15u ||
        !fx1_isp_ver_id_ok(b->version) ||
        b->tune_id != FX1_ISP_TUNE_ID_RESET || (b->capabilities & required) != required)
        return NEON_CAMERA_UNSUPPORTED; /* No MMIO mutation before this return. */
    if(use_rgb && ((!use_ch1 && !ch2_only) || width!=1920u || height!=1080u))
        return NEON_CAMERA_UNSUPPORTED;
    if (b->ch0_scale && (use_rgb || use_ch1 || b->ch0_crop_height || !b->ch0_out_width || !b->ch0_out_height ||
                         b->ch0_out_width > width || b->ch0_out_height > height || c->y_stride < b->ch0_out_width))
        return NEON_CAMERA_UNSUPPORTED;
    const fx1_isp_ch2_stream_t *s2 = &b->ch2_stream;
    if (s2->enabled) {
        if (use_rgb || use_ch1 || !s2->crop_width || !s2->crop_height ||
            ((s2->crop_x | s2->crop_y | s2->crop_width | s2->crop_height) & 1u) ||
            (uint32_t)s2->crop_x + s2->crop_width > width || (uint32_t)s2->crop_y + s2->crop_height > height ||
            s2->out_width > s2->crop_width || s2->out_height > s2->crop_height ||
            s2->out_width > FX1_ISP_CH2_RGB_WIDTH || s2->out_height > FX1_ISP_CH2_RGB_HEIGHT)
            return NEON_CAMERA_UNSUPPORTED;
        for (unsigned i = 0; i < FX1_ISP_CH2_RGB_SLOT_COUNT; ++i)
            if (!s2->address[i] || (s2->address[i] & 15u)) return NEON_CAMERA_UNSUPPORTED;
    }
    const uint64_t rgb_pool_end = (uint64_t)b->ch2_rgb_base +
        (uint64_t)b->ch2_rgb_slot_stride * FX1_ISP_CH2_RGB_SLOT_COUNT;
    if (use_rgb && ((b->ch2_rgb_base & 15u) != 0u ||
                    b->ch2_rgb_slot_stride < FX1_ISP_CH2_RGB_SLOT_BYTES ||
                    (b->ch2_rgb_slot_stride & 15u) != 0u || rgb_pool_end > UINT32_MAX))
        return NEON_CAMERA_UNSUPPORTED;
    for (unsigned i = 0; i < 4; ++i) {
        if ((c->inputs[i].address | c->outputs[i].y.address | c->outputs[i].uv.address) & 15u)
            return NEON_CAMERA_UNSUPPORTED;
        if (ch2_only && (c->outputs[i].y.address || c->outputs[i].y.bytes ||
                         c->outputs[i].uv.address || c->outputs[i].uv.bytes))
            return NEON_CAMERA_INVALID;
    }
    if (use_rgb) for (unsigned i=0;i<NEON_ISP_SESSION_SLOTS;++i)
        if (overlaps_rgb_pool(b,c->inputs[i].address,c->inputs[i].bytes) ||
            overlaps_rgb_pool(b,c->outputs[i].y.address,c->outputs[i].y.bytes) ||
            overlaps_rgb_pool(b,c->outputs[i].uv.address,c->outputs[i].uv.bytes))
            return NEON_CAMERA_INVALID;
    /* Do not steal residual hardware ownership. A dirty device stays claimed
     * for explicit stop/recovery; never blanket-reset someone else's results. */
    if (!idle(b) || !stats_empty(b) || rd(b, R(ODMA_BUF_DONE)) || rd(b, R(ODMA_BUF_FREE)) ||
        (use_ch1 && rd(b,R(CH1_ODMA_BUF_FREE))) ||
        ((use_rgb || s2->enabled) && rd(b,R(CH2_ODMA_BUF_FREE))) ||
        rd(b, R(CH1_ODMA_BUF_DONE)) || rd(b, R(CH2_ODMA_BUF_DONE)) ||
        rd(b, R(DMA_CTRL)) & (M(DMA_CTRL_IDMA_EN) | M(DMA_CTRL_ODMA_EN))) return NEON_CAMERA_HW_ERROR;
    b->ch1_only = use_ch1;
    b->ch2_rgb = use_rgb;
    b->ch2_only = ch2_only;
    b->config = *c;
    b->stream_error_seen = 0;
    b->counter_tracking = false;
    b->published = b->rgb_published = b->submitted = 0; b->head = b->output_head = 0;
    for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) b->rgb_slot[i] = NEON_ISP_SESSION_SLOTS;
    b->faulted = b->stopping = b->reset_requested = false;
    b->recovery_valid = b->outputs_armed = false;
    b->evidence = (neon_isp_hw_snapshot_t){0};
    b->transaction = (neon_isp_session_transaction_t){.profile = *p, .mode = NEON_ISP_APPLY_NEXT};
    fx1_isp_irq_gate(&b->port.io);
    if (!b->port.attach(b->port.io.user)) return NEON_CAMERA_HW_ERROR;
    b->attached = true;
    /* A clean ownership bitmap does not prove rotation pointer zero. Copy any
     * previous recovery before requesting a stopped DMA-scope recovery; it is
     * the authoritative pointer/AXI/context reset prerequisite, not a delay. */
    if (!recovery_snapshot(b)) return NEON_CAMERA_HW_ERROR;
    b->setup_sequence = rd(b, R(COMMON_RECOVERY_SEQUENCE));
    wr(b, R(COMMON_CTRL), 0);
    wr(b, R(DMA_CTRL), M(DMA_CTRL_SOFT_RESET)); barrier(b);
    b->setup_step = 0;
    b->phase = FX1_SETUP_RECOVERY;
    return NEON_CAMERA_PENDING;
}
static neon_camera_result_t progress_setup(fx1_isp_backend_t *b)
{
    if (b->phase == FX1_SETUP_RECOVERY) {
        if (!b->recovery_valid || b->recovery_sequence != b->setup_sequence + 1u || !idle(b))
            return NEON_CAMERA_PENDING;
        if (b->setup_step == 0u) {
            /* Mode exit can expose a legacy selector from the previous owner.
             * Stop consumers and abort its open load BEFORE clearing sticky
             * errors. Never select a resident here: mesh changes invalidate all. */
            wr(b, R(COMMON_CTRL), 0); wr(b, R(DMA_CTRL), 0);
            wr(b, R(TUNE_MODE), 0); barrier(b);
            wr(b,R(LSC_CTRL),0);wr(b,R(EE_CTRL),0);wr(b,R(GAMMA_CTRL),0);wr(b,R(GTM_CTRL),0);
            if(rd(b,R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY))
                wr(b,R(LSC_LOAD_CTRL),M(LSC_LOAD_CTRL_LOAD_ABORT));
            barrier(b);b->setup_step=1u;
            return NEON_CAMERA_PENDING;
        }
        if (rd(b,R(TUNE_MODE)) || rd(b,R(TUNE_STATUS)) ||
            (rd(b,R(COMMON_CTRL)) & M(COMMON_CTRL_ISP_EN)) || rd(b,R(DMA_CTRL)) || rd(b,R(LSC_CTRL)))
            return NEON_CAMERA_HW_ERROR;
        if(rd(b,R(LSC_LOAD_STATUS)) & M(LSC_LOAD_STATUS_LOAD_BUSY))return NEON_CAMERA_PENDING;
        if (b->setup_step == 1u) {
            /* Copy residual evidence after mode exit/abort. W1C only the
             * observed bits, then verify on a separate owner turn (set wins). */
            uint32_t tune=rd(b,R(TUNE_ERROR)) & FX1_ISP_TUNE_ERROR_W1C_MASK;
            uint32_t dma=rd(b,R(DMA_ERR)) & FX1_ISP_DMA_ERR_W1C_MASK;
            uint32_t lsc=rd(b,R(LSC_ERROR)) & FX1_ISP_LSC_ERROR_W1C_MASK;
            uint32_t ee=rd(b,R(EE_STATUS)) & FX1_ISP_EE_STATUS_W1C_MASK;
            b->evidence.tune_error|=tune;b->evidence.dma_error|=dma;
            b->evidence.lsc_error|=lsc;b->evidence.ee_status|=ee;
            if(tune)wr(b,R(TUNE_ERROR),tune);
            if(dma)wr(b,R(DMA_ERR),dma);
            if(lsc)wr(b,R(LSC_ERROR),lsc);
            if(ee)wr(b,R(EE_STATUS),ee);
            barrier(b);b->setup_step=2u;
            return NEON_CAMERA_PENDING;
        }
        if(rd(b,R(TUNE_ERROR)) || rd(b,R(DMA_ERR)) || rd(b,R(LSC_ERROR)) ||
           (rd(b,R(EE_STATUS)) & FX1_ISP_EE_STATUS_W1C_MASK))return NEON_CAMERA_HW_ERROR;
        b->bank_resident_valid[0]=b->bank_resident_valid[1]=false;
        b->admission_origin = rd(b, R(TUNE_NEXT_FRAME));
        b->retirement_origin = rd(b, R(IDMA_FRAME_COUNT));
        b->counter_tracking = true;
        b->phase = FX1_SETUP_WIDTH;
        return NEON_CAMERA_PENDING;
    }
    if (rd(b, R(TUNE_ERROR))) return NEON_CAMERA_HW_ERROR;
    if (rd(b, R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_PREP_BUSY)) return NEON_CAMERA_PENDING;
    if (b->phase == FX1_SETUP_WIDTH) {
        wr(b, R(COMMON_FRAME_WIDTH), b->config.width); b->phase = FX1_SETUP_HEIGHT;
    } else if (b->phase == FX1_SETUP_HEIGHT) {
        wr(b, R(COMMON_FRAME_HEIGHT), b->config.height); b->phase = FX1_SETUP_BAYER;
    } else if(b->phase==FX1_SETUP_BAYER) {
        wr(b,R(COMMON_BAYER),b->config.bayer_pattern);b->phase=FX1_SETUP_FORMAT;
    } else if(b->phase==FX1_SETUP_FORMAT) {
        wr(b, R(COMMON_INPUT_FORMAT), (b->config.raw_depth == 10 ? 1u : 0u) |
            (b->config.input_policy == NEON_ISP_INPUT_CROP ? M(COMMON_INPUT_FORMAT_CROP) : 0u));
        b->phase=FX1_SETUP_MESH;
    } else if(b->phase==FX1_SETUP_MESH) {
        const fx1_isp_profile_t *p=b->transaction.profile.data;
        if(p->iq.lsc.enabled) wr(b,R(LSC_MESH_NODES),p->iq.lsc.nx|((uint32_t)p->iq.lsc.ny<<8));
        b->phase=FX1_SETUP_REST;
    } else {
        /* The guard above observes PREP_BUSY on every poll after MESH.
         * Verify accepted geometry before entering profile mode or INIT. */
        const fx1_isp_profile_t *p=b->transaction.profile.data;
        if(p->iq.lsc.enabled &&
           (rd(b,R(LSC_MESH_NODES))!=(p->iq.lsc.nx|((uint32_t)p->iq.lsc.ny<<8)) ||
            !(rd(b,R(LSC_PROFILE_STATUS)) & M(LSC_PROFILE_STATUS_GEOMETRY_VALID))))
            return NEON_CAMERA_HW_ERROR;
        if (!b->vp_direct_ingress) {
            wr(b, R(INPUT_SRC_CTRL), b->config.source == NEON_ISP_SOURCE_STREAM ?
                M(INPUT_SRC_CTRL_SEL) | (b->config.stream_drop ? M(INPUT_SRC_CTRL_DROP) : 0u) : 0u);
        }
        /* IDLE-class configuration in stopped legacy mode, before TUNE_MODE/ISP_EN.
         * Program crop/resizer geometry before OUTPUT_ENABLE so isp_geom never
         * evaluates an enabled CH2 while CH2_RESIZER_CTRL is still 0 (1920x1080). */
        wr(b, R(OFMT_CTRL), 0);
        if (!b->ch2_only) {
            if (!b->ch1_only && b->ch0_crop_height) {
                wr(b, R(CH0_CROP_ORIGIN), (uint32_t)b->ch0_crop_top << 16);
                wr(b, R(CH0_CROP_SIZE), ((uint32_t)b->ch0_crop_height << 16) | b->config.width);
                wr(b, R(CH0_CROP_CTRL), M(CH0_CROP_CTRL_ENABLE));
            } else {
                wr(b, b->ch1_only ? R(CH1_CROP_CTRL) : R(CH0_CROP_CTRL), 0);
            }
            wr(b, O(RESIZER_CTRL), b->ch0_scale ? ((uint32_t)b->ch0_scale << 3) | 5u : 0u);
            if (b->ch1_only) { wr(b, R(CH1_CROP_ORIGIN), 0); wr(b, R(CH1_CROP_SIZE), 0); }
        } else {
            /* Strictly disable CH0 & CH1 pipelines (clears any residual resident monitor state). */
            wr(b, R(CH0_CROP_CTRL), 0);
            wr(b, R(RESIZER_CTRL), 0);
            wr(b, R(CH1_CROP_CTRL), 0);
            wr(b, R(CH1_CROP_ORIGIN), 0);
            wr(b, R(CH1_CROP_SIZE), 0);
            wr(b, R(CH1_RESIZER_CTRL), 0);
            wr(b, R(CH1_ODMA_Y_STRIDE), 0);
            wr(b, R(CH1_ODMA_UV_STRIDE), 0);
        }
        if (b->ch2_rgb) {
            wr(b, R(CH2_CROP_ORIGIN), 420u);
            wr(b, R(CH2_CROP_SIZE), (1080u << 16) | 1080u);
            wr(b, R(CH2_CROP_CTRL), 1u);
            wr(b, R(CH2_RESIZER_CTRL), 0x85u);
            wr(b, R(CH2_ODMA_Y_STRIDE), FX1_ISP_CH2_RGB_STRIDE);
            for (unsigned i = 0; i < 4; ++i) {
                wr(b, R(CH2_ODMA_Y_ADDR_L0) + 16u * i, rgb_slot_address(b,i));
                wr(b, R(CH2_ODMA_Y_ADDR_H0) + 16u * i, 0);
            }
        } else if (b->ch2_stream.enabled) {
            const fx1_isp_ch2_stream_t *s = &b->ch2_stream;
            wr(b, R(CH2_CROP_ORIGIN), ((uint32_t)s->crop_y << 16) | s->crop_x);
            wr(b, R(CH2_CROP_SIZE), ((uint32_t)s->crop_height << 16) | s->crop_width);
            wr(b, R(CH2_CROP_CTRL), 1u);
            wr(b, R(CH2_RESIZER_CTRL), ((uint32_t)s->scale << 3) | 5u);
            wr(b, R(CH2_ODMA_Y_STRIDE), FX1_ISP_CH2_RGB_STRIDE);
            for (unsigned i = 0; i < FX1_ISP_CH2_RGB_SLOT_COUNT; ++i) {
                wr(b, R(CH2_ODMA_Y_ADDR_L0) + 16u * i, s->address[i]);
                wr(b, R(CH2_ODMA_Y_ADDR_H0) + 16u * i, 0);
            }
        } else if (b->ch1_only) {
            wr(b, R(CH2_CROP_CTRL), 0); wr(b, R(CH2_CROP_ORIGIN), 0); wr(b, R(CH2_CROP_SIZE), 0);
            wr(b, R(CH2_RESIZER_CTRL), 0);
        }
        wr(b, R(OUTPUT_ENABLE), b->ch2_only ? 4u : (b->ch1_only ? (b->ch2_rgb ? 6u : 2u) :
            (b->ch2_stream.enabled ? 5u : 1u)));
        if (b->config.source == NEON_ISP_SOURCE_DDR) wr(b, R(IDMA_STRIDE), b->config.raw_stride);
        if (!b->ch2_only) {
            wr(b, O(ODMA_Y_STRIDE), b->config.y_stride); wr(b, O(ODMA_UV_STRIDE), b->config.uv_stride);
        }
        for (unsigned i = 0; i < 4; ++i) {
            const neon_isp_session_buffer_t *v = &b->config.outputs[i];
            if (b->config.source == NEON_ISP_SOURCE_DDR) {
                wr(b, R(IDMA_BUF_ADDR_L0) + 8u * i, b->config.inputs[i].address);
                wr(b, R(IDMA_BUF_ADDR_H0) + 8u * i, 0);
            }
            if (!b->ch2_only) {
                wr(b, O(ODMA_Y_ADDR_L0) + 16u * i, v->y.address);
                wr(b, O(ODMA_Y_ADDR_H0) + 16u * i, 0);
                wr(b, O(ODMA_UV_ADDR_L0) + 16u * i, v->uv.address);
                wr(b, O(ODMA_UV_ADDR_H0) + 16u * i, 0);
            }
        }
        wr(b, R(TUNE_MODE), M(TUNE_MODE_ENABLE)); barrier(b);
        wr(b, R(COMMON_CTRL), M(COMMON_CTRL_ISP_EN)); barrier(b);
        b->phase = FX1_PROFILE_LOAD; b->bank = 0;
    }
    barrier(b);
    return NEON_CAMERA_PENDING;
}
/* Stable copy; never request another recovery while BUSY. Evidence persists
 * after DONE W1C, including across subsequent NO_DATA polls. */
static bool recovery_snapshot(fx1_isp_backend_t *b)
{
    uint32_t seq = rd(b, R(COMMON_RECOVERY_SEQUENCE));
    uint32_t s = rd(b, R(COMMON_RECOVERY_STATUS));
    b->evidence.recovery_live_status = s; b->evidence.recovery_live_sequence = seq;
    b->evidence.valid |= NEON_ISP_DIAG_RECOVERY_LIVE;
    if (s & M(COMMON_RECOVERY_STATUS_BUSY)) return false;
    if (!(s & M(COMMON_RECOVERY_STATUS_DONE))) return true;
    neon_isp_hw_snapshot_t copy = b->evidence;
    copy.recovery_status = s; copy.recovery_sequence = seq;
    copy.recovery_count = (s & M(COMMON_RECOVERY_STATUS_COUNT)) >> FX1_ISP_COMMON_RECOVERY_STATUS_COUNT_SHIFT;
    if (copy.recovery_count > 4) return false;
    for (unsigned i = 0; i < copy.recovery_count; ++i) {
        copy.recovery_records[i].ingress_frame = rd(b, R(COMMON_ABORT0_FRAME) + 8u * i);
        copy.recovery_records[i].outcome = rd(b, R(COMMON_ABORT0_OUTCOME) + 8u * i);
    }
    barrier(b);
    if (rd(b, R(COMMON_RECOVERY_SEQUENCE)) != seq || rd(b, R(COMMON_RECOVERY_STATUS)) != s) return false;
    copy.valid |= NEON_ISP_DIAG_RECOVERY;
    b->evidence = copy; b->recovery_sequence = seq; b->recovery_valid = true;
    wr(b, R(COMMON_RECOVERY_STATUS), M(COMMON_RECOVERY_STATUS_DONE)); barrier(b);
    return true;
}
static bool discard_stats(fx1_isp_backend_t *b)
{
    bool empty = true;
    const uint32_t frame[] = {R(TUNE_AEC_FRAME), R(AWB_FRAME_ID), R(TUNE_AF_FRAME)};
    const uint32_t profile[] = {R(TUNE_AEC_PROFILE), R(TUNE_AWB_PROFILE), R(TUNE_AF_PROFILE)};
    const uint32_t event_mask[] = {FX1_ISP_AEC_STATUS_W1C_MASK, FX1_ISP_AWB_STATUS_W1C_MASK, FX1_ISP_AF_STATUS_W1C_MASK};
    for (unsigned i = 0; i < 3; ++i) {
        if (!b->stopping && (b->config.stats_capture_mask & (1u << i))) {
            b->evidence.stats_status[i] = rd(b, stat_event[i]);
            b->evidence.stats_drop[i] = rd(b, stat_drop[i]);
            if (rd(b, stat_owner[i]) & 7u) empty = false;
            continue; /* Owner captures payload via read_stats, not blanket discard. */
        }
        b->evidence.stats_status[i] = rd(b, stat_event[i]);
        b->evidence.stats_drop[i] = rd(b, stat_drop[i]);
        /* Two banks: bounded drain. Discard intentionally copies identity, not
         * statistics payload. No algorithm is enabled on this profile. */
        for (unsigned n = 0; n < 2; ++n) {
            uint32_t s = rd(b, stat_owner[i]);
            uint32_t lease = i == 1 ? 4u : 1u, ready = i == 1 ? 3u : 6u;
            if (!(s & lease)) {
                if (!(s & ready)) break;
                wr(b, stat_cmd[i], 1); barrier(b); s = rd(b, stat_owner[i]);
                if (!(s & lease)) { empty = false; break; }
            }
            b->stats_frame[i] = rd(b, frame[i]); b->stats_profile[i] = rd(b, profile[i]);
            ++b->stats_discarded[i];
            wr(b, stat_cmd[i], 2); barrier(b);
        }
        if (rd(b, stat_owner[i]) & 7u) empty = false;
        uint32_t event = b->evidence.stats_status[i] & event_mask[i];
        if (event) wr(b, stat_event[i], event);
    }
    b->evidence.valid |= NEON_ISP_DIAG_STATS;
    return empty;
}
static void snapshot(fx1_isp_backend_t *b, fx1_isp_irq_bits_t irq)
{
    neon_isp_hw_snapshot_t *e = &b->evidence;
    e->ingress_ready=b->outputs_armed && (b->config.source!=NEON_ISP_SOURCE_STREAM ||
        (rd(b,R(DMA_CTRL))&(b->vp_direct_ingress ? M(DMA_CTRL_ODMA_EN) : M(DMA_CTRL_IDMA_EN)))!=0);
    e->lsc_profile_status=rd(b,R(LSC_PROFILE_STATUS));e->lsc_load_status=rd(b,R(LSC_LOAD_STATUS));
    e->profile_load_stage=(uint32_t)b->phase|((uint32_t)b->table_stage<<16);
    e->tune_mode=rd(b,R(TUNE_MODE));
    e->valid |= NEON_ISP_DIAG_COMMON | NEON_ISP_DIAG_DMA | NEON_ISP_DIAG_OUTPUT | NEON_ISP_DIAG_TUNE;
    e->common_status = rd(b, R(COMMON_STATUS)); e->common_irq = irq.common;
    e->dma_status = rd(b, R(DMA_STAT)); e->dma_error = rd(b, R(DMA_ERR)); e->dma_irq = irq.dma;
    e->output_status[0] = rd(b, R(ODMA_BUF_DONE));
    e->output_status[1] = rd(b, R(CH1_ODMA_BUF_DONE)); e->output_status[2] = rd(b, R(CH2_ODMA_BUF_DONE));
    e->output_geometry[0] = rd(b, R(CH0_GEOMETRY_STATUS));
    e->output_geometry[1] = rd(b, R(CH1_GEOMETRY_STATUS));
    e->output_geometry[2] = rd(b, R(CH2_GEOMETRY_STATUS));
    e->output_irq = irq.output; e->tune_status = rd(b, R(TUNE_STATUS)); e->tune_error = rd(b, R(TUNE_ERROR));
    e->active_id = rd(b, R(TUNE_ACTIVE_ID)); e->active_frame = rd(b, R(TUNE_ACTIVE_FRAME));
    e->next_frame = rd(b, R(TUNE_NEXT_FRAME));
    if (b->counter_tracking && !b->stopping && !b->faulted) {
        /* A stable retirement bracket makes the admission sample conservative.
         * These diagnostics describe ISP contexts, never sensor identities. */
        uint32_t retired_before = rd(b, R(IDMA_FRAME_COUNT));
        uint32_t next = rd(b, R(TUNE_NEXT_FRAME));
        uint32_t retired_after = rd(b, R(IDMA_FRAME_COUNT));
        if (retired_before == retired_after) {
            uint32_t admitted = next - b->admission_origin;
            uint32_t retired = retired_after - b->retirement_origin;
            e->pipeline_admitted = admitted;
            e->pipeline_retired = retired;
            uint32_t active = admitted - retired;
            if (active <= NEON_ISP_SESSION_SLOTS && active > e->pipeline_peak)
                e->pipeline_peak = active;
        }
    }
    if (b->capabilities & M(TUNE_CAPS_INPUT_STREAM)) {
        b->stream_error = rd(b, R(INPUT_STREAM_ERR)); b->stream_drops = rd(b, R(INPUT_STREAM_DROP_COUNT));
        b->stream_error_seen |= b->stream_error;
        e->valid |= NEON_ISP_DIAG_STREAM;
    } else {
        b->stream_error = b->stream_drops = 0; e->valid &= ~NEON_ISP_DIAG_STREAM;
    }
    b->lsc_error = rd(b, R(LSC_ERROR)); b->ee_status = rd(b, R(EE_STATUS));
    e->lsc_error = b->lsc_error; e->ee_status = b->ee_status;
    e->stream_error = b->stream_error; e->stream_error_seen = b->stream_error_seen; e->stream_drops = b->stream_drops;
    /* Read only in the modes that can count (CH0-only streams pay no extra CSR read). */
    e->ch2_drops = b->ch2_rgb || b->ch2_stream.enabled ? rd(b, FX1_ISP_CH2_DROP_COUNT_OFFSET) : 0u;
    e->ch1_no_buf_drops = b->ch1_only ? rd(b, FX1_ISP_CH1_NO_BUF_DROP_COUNT_OFFSET) : 0u;
    e->valid |= NEON_ISP_DIAG_AUX;
}
static neon_camera_result_t poll(void *device, neon_isp_session_observation_t *o)
{
    fx1_isp_backend_t *b = device;
    if (!b->owner) return NEON_CAMERA_INVALID;
    *o = (neon_isp_session_observation_t){0};
    fx1_isp_irq_bits_t irq = fx1_isp_irq_read(&b->port.io), served = irq;
    snapshot(b, irq);
    bool recovered = recovery_snapshot(b);
    bool stats_drained = discard_stats(b);
    if (!stats_drained) served.common &= ~M(COMMON_IRQ_STATUS_STATS_READY_IRQ);
    /* Classify separately: flow-control and stream/drop are diagnostics only;
     * AXI terminal recovery is automatic, tune rejection never issues reset. */
    bool expected_stop_abort = b->stopping && b->reset_requested && b->recovery_valid &&
        b->recovery_sequence == b->stop_sequence + 1u &&
        (b->evidence.recovery_status & M(COMMON_RECOVERY_STATUS_SCOPE)) == (1u << FX1_ISP_COMMON_RECOVERY_STATUS_SCOPE_SHIFT);
    for (unsigned i=0; i<b->evidence.recovery_count && expected_stop_abort; ++i)
        expected_stop_abort = (b->evidence.recovery_records[i].outcome & M(COMMON_ABORT0_OUTCOME_CAUSE)) ==
            (3u << FX1_ISP_COMMON_ABORT0_OUTCOME_CAUSE_SHIFT);
    bool unexpected_recovery = b->recovery_valid && !b->stopping &&
        (b->phase == FX1_PROFILE_IDLE || b->phase >= FX1_PROFILE_LOAD) &&
        b->recovery_sequence != b->setup_sequence + 1u;
    /* Even a zero-abort recovery resets stream counters/rotation. A full reload
     * is not implemented: quarantine rather than silently continuing stale state. */
    bool fatal = unexpected_recovery || (b->evidence.dma_error & (1u | 8u | 16u)) ||
        (b->evidence.tune_error && !(b->evidence.tune_status & M(TUNE_STATUS_CHECK_BUSY))) ||
        b->lsc_error || (b->ee_status & M(EE_STATUS_ERROR)) ||
        (b->recovery_valid && b->evidence.recovery_count != 0 && !expected_stop_abort);
    if (b->phase == FX1_SETUP_RECOVERY) fatal = false; /* prior generation, copied before clear */
    if (fatal && !b->faulted) { b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT; }
    if (!b->stopping && !b->faulted) {
        neon_camera_result_t r = b->phase >= FX1_SETUP_RECOVERY && b->phase <= FX1_SETUP_REST ?
            progress_setup(b) : fx1_isp_profile_progress(b, o);
        if (r != NEON_CAMERA_OK && r != NEON_CAMERA_PENDING && r != NEON_CAMERA_NO_DATA && r != NEON_CAMERA_BUSY) {
            b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT;
            snapshot(b, irq); /* Keep rejection produced during this turn. */
        }
    }
    if (!b->stopping && !b->faulted && !b->outputs_armed &&
        (b->phase == FX1_PROFILE_WAIT || b->phase == FX1_PROFILE_IDLE)) {
        if (!b->ch2_only) {
            uint32_t g=rd(b,GEOMETRY),width,height;
            if(g&M(CH0_GEOMETRY_STATUS_ERROR)) {
                b->faulted=true;o->flags|=NEON_ISP_OBS_FAULT;return NEON_CAMERA_OK;
            }
            if((g&(M(CH0_GEOMETRY_STATUS_VALID)|M(CH0_GEOMETRY_STATUS_BUSY)))!=M(CH0_GEOMETRY_STATUS_VALID) ||
               (rd(b,O(RESIZER_STATUS))&M(RESIZER_STATUS_BUSY)))return NEON_CAMERA_PENDING;
            neon_camera_result_t active=neon_isp_active_geometry(&b->config,&width,&height);
            if(!b->ch1_only && b->ch0_crop_height) height=b->ch0_crop_height; /* CH0 FullRes crop */
            if(b->ch0_scale) {width=b->ch0_out_width;height=b->ch0_out_height;}
            if(active!=NEON_CAMERA_OK ||
               rd(b,O(RESIZER_OUT_W))!=width || rd(b,O(RESIZER_OUT_H))!=height) {
                b->faulted=true;o->flags|=NEON_ISP_OBS_FAULT;return NEON_CAMERA_OK;
            }
        }
        if(b->ch2_rgb || b->ch2_stream.enabled) {
            uint32_t rgb=rd(b,R(CH2_GEOMETRY_STATUS));
            if(rgb&M(CH2_GEOMETRY_STATUS_ERROR)) {
                b->faulted=true;o->flags|=NEON_ISP_OBS_FAULT;return NEON_CAMERA_OK;
            }
            if((rgb&(M(CH2_GEOMETRY_STATUS_VALID)|M(CH2_GEOMETRY_STATUS_BUSY)))!=M(CH2_GEOMETRY_STATUS_VALID) ||
               (rd(b,R(CH2_RESIZER_STATUS))&M(CH2_RESIZER_STATUS_BUSY)))return NEON_CAMERA_PENDING;
            if(rd(b,R(CH2_RESIZER_OUT_W))!=(b->ch2_stream.enabled ? b->ch2_stream.out_width : 640u) ||
               rd(b,R(CH2_RESIZER_OUT_H))!=(b->ch2_stream.enabled ? b->ch2_stream.out_height : 640u)) {
                b->faulted=true;o->flags|=NEON_ISP_OBS_FAULT;return NEON_CAMERA_OK;
            }
            for(unsigned i=0;i<FX1_ISP_CH2_RGB_SLOT_COUNT;++i) {
                if(b->ch2_stream.enabled)
                    b->port.prepare(b->port.io.user,b->ch2_stream.address[i],
                                    b->ch2_stream.out_height*FX1_ISP_CH2_RGB_STRIDE,true);
                else b->port.prepare(b->port.io.user,rgb_slot_address(b,i),FX1_ISP_CH2_RGB_SLOT_BYTES,true);
            }
        }
        if (!b->ch2_only) {
            for(unsigned i=0;i<4;++i) {
                const neon_isp_session_buffer_t *v=&b->config.outputs[i];
                b->port.prepare(b->port.io.user,v->y.address,v->y.bytes,true);
                b->port.prepare(b->port.io.user,v->uv.address,v->uv.bytes,true);
            }
        }
        barrier(b);
        if (!b->ch2_only) wr(b,O(ODMA_BUF_FREE),15u);
        if(b->ch2_rgb || b->ch2_stream.enabled)wr(b,R(CH2_ODMA_BUF_FREE),15u);
        barrier(b);b->outputs_armed=true;
        if(b->config.source==NEON_ISP_SOURCE_STREAM) {
            wr(b,R(DMA_CTRL),(63u<<8)|(b->vp_direct_ingress ? 0u : M(DMA_CTRL_IDMA_EN))|M(DMA_CTRL_ODMA_EN));barrier(b);
        }
    }
    /* DONE is durable while consumer holds it. IRQ acknowledgement never clears
     * DONE or grants FREE. Metadata read only under successful retirement. */
    uint32_t channel_done = b->ch2_only ? 0u : (rd(b, O(ODMA_BUF_DONE)) & 15u);
    uint32_t rgb_done = b->ch2_rgb ? (rd(b, R(CH2_ODMA_BUF_DONE)) & 15u) : 0u;
    uint32_t done = b->ch2_only ? rgb_done : channel_done;
    uint32_t unseen = done & ~b->published;
    uint8_t output_start = b->output_head;
    for (unsigned n = 0; n < 4; ++n) {
        uint8_t i = (uint8_t)((output_start + n) % NEON_ISP_SESSION_SLOTS);
        if (!(unseen & (1u << i))) continue;
        unsigned input = 4;
        for (unsigned j = 0; j < 4; ++j) if ((b->submitted & (1u << j)) &&
            (input == 4 || b->requests[j].serial < b->requests[input].serial)) input = j;
        bool stream = b->config.source == NEON_ISP_SOURCE_STREAM;
        if (!stream && input == 4) { b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT; break; }
        uint32_t frame_regs = b->ch2_only ? R(TUNE_CH2_BUF0_FRAME) :
            (b->ch1_only ? R(TUNE_CH1_BUF0_FRAME) : R(TUNE_CH0_BUF0_FRAME));
        uint32_t profile_regs = b->ch2_only ? R(TUNE_CH2_BUF0_PROFILE) :
            (b->ch1_only ? R(TUNE_CH1_BUF0_PROFILE) : R(TUNE_CH0_BUF0_PROFILE));
        uint32_t tag_regs = b->ch2_only ? R(CH2_ODMA_BUF_TAG0) : O(ODMA_BUF_TAG0);
        uint32_t ts_regs = b->ch2_only ? R(CH2_ODMA_BUF_TS0) : O(ODMA_BUF_TS0);
        uint32_t sof_regs = b->ch2_only ? R(CH2_ODMA_BUF_SOF_TS0) : O(ODMA_BUF_SOF_TS0);
        uint32_t eof_regs = b->ch2_only ? R(CH2_ODMA_BUF_EOF_TS0) : O(ODMA_BUF_EOF_TS0);
        neon_isp_frame_identity_t f = {.valid = NEON_ISP_ID_FRAME | NEON_ISP_ID_PROFILE | NEON_ISP_ID_OUTPUT_TIME,
            .ingress_frame = rd(b, frame_regs + 4u * i),
            .profile_id = rd(b, profile_regs + 4u * i),
            .tag = rd(b, tag_regs + 4u * i),
            .output_sof = rd(b, sof_regs + 4u * i),
            .output_eof = rd(b, eof_regs + 4u * i)};
        uint8_t rgb_idx = i;
        if (b->ch2_rgb && !b->ch2_only) {
            uint32_t rgb_unseen = rgb_done & ~b->rgb_published;
            rgb_idx = NEON_ISP_SESSION_SLOTS;
            for (unsigned m = 0; m < NEON_ISP_SESSION_SLOTS; ++m) {
                uint8_t cand = (uint8_t)((i + m) % NEON_ISP_SESSION_SLOTS);
                if (!(rgb_unseen & (1u << cand))) continue;
                if (rd(b, R(TUNE_CH2_BUF0_FRAME) + 4u * cand) == f.ingress_frame &&
                    rd(b, R(TUNE_CH2_BUF0_PROFILE) + 4u * cand) == f.profile_id) {
                    rgb_idx = cand;
                    break;
                }
            }
            if (rgb_idx == NEON_ISP_SESSION_SLOTS) continue;
        }
        const neon_isp_session_request_t *request = stream ? NULL : &b->requests[input];
        if (stream) {
            f.valid |= NEON_ISP_ID_STREAM_SEQUENCE | NEON_ISP_ID_ADMISSION_TIME;
            f.admission_timestamp = rd(b, ts_regs + 4u * i);
            f.admission_timebase = NEON_ISP_TIMEBASE_ISP_FRAME_COUNTER;
            f.stream_errors = b->stream_error_seen & ~M(INPUT_STREAM_ERR_DROP);
        }
        if (!stream && f.tag != request->input.tag) { b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT; break; }
        if (!stream && request->input.capture_time_valid) {
            f.capture_timestamp = rd(b, ts_regs + 4u * i);
            f.timebase = request->input.timebase;
            if (f.capture_timestamp != request->input.capture_timestamp) { b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT; break; }
            f.valid |= NEON_ISP_ID_CAPTURE_TIME;
        }
        bool aborted = false;
        for (unsigned j = 0; j < 4; ++j)
            if ((b->published & (1u << j)) && rd(b, frame_regs + 4u * j) == f.ingress_frame) aborted = true;
        if (b->recovery_valid) for (unsigned j = 0; j < b->evidence.recovery_count; ++j)
            aborted |= b->evidence.recovery_records[j].ingress_frame == f.ingress_frame;
        if (aborted) { b->faulted = true; o->flags |= NEON_ISP_OBS_FAULT; break; }
        if (!b->ch2_only) {
            const neon_isp_session_buffer_t *v = &b->config.outputs[i];
            b->port.complete(b->port.io.user, v->y.address, v->y.bytes);
            b->port.complete(b->port.io.user, v->uv.address, v->uv.bytes); barrier(b);
        }
        unsigned k = o->output_count++;
        o->outputs[k].slot = i; o->outputs[k].input_slot = stream ? NEON_ISP_NO_INPUT_SLOT : (uint8_t)input;
        o->outputs[k].request_serial = stream ? 0 : request->serial; o->outputs[k].identity = f;
        if (b->ch2_rgb) {
            uint32_t address = rgb_slot_address(b,rgb_idx);
            b->port.complete(b->port.io.user,address,FX1_ISP_CH2_RGB_SLOT_BYTES); barrier(b);
            o->outputs[k].rgb = (neon_isp_rgb_output_t){.valid=true,.address=address,
                .bytes=FX1_ISP_CH2_RGB_SLOT_BYTES,.width=FX1_ISP_CH2_RGB_WIDTH,
                .height=FX1_ISP_CH2_RGB_HEIGHT,.stride=FX1_ISP_CH2_RGB_STRIDE,
                .format=NEON_ISP_RGB_FORMAT_RGB888};
            b->rgb_slot[i] = rgb_idx;
            b->rgb_published |= 1u << rgb_idx;
        }
        o->flags |= NEON_ISP_OBS_OUTPUT;
        b->published |= 1u << i;
        if (!stream) b->submitted &= ~(1u << input);
        b->output_head = (uint8_t)((i + 1u) % NEON_ISP_SESSION_SLOTS);
    }
    bool more_done = b->ch2_only ? ((rgb_done & ~b->published) != 0u) :
        (((channel_done & ~b->published) != 0u) || (b->ch2_rgb && ((rgb_done & ~b->rgb_published) != 0u)));
    if (more_done) {
        served.output &= ~1u; served.dma &= ~(uint32_t)FX1_IRQ_OUTPUT_DONE;
        served.common &= ~M(COMMON_IRQ_STATUS_FRAME_DONE_IRQ);
    }
    /* Do not ACK recovery-related causes while its evidence is unstable. */
    if (!recovered) {
        served.common &= ~M(COMMON_IRQ_STATUS_ERROR_IRQ);
        served.dma &= ~(uint32_t)FX1_IRQ_AXI;
        served.output &= ~M(OUTPUT_IRQ_STATUS_ERROR);
    }
    if (!(rd(b, R(IDMA_BUF_VALID)) & (1u << b->head)))
        served.dma &= ~(uint32_t)FX1_IRQ_UNDERRUN;
    if (b->stopping && recovered && stats_drained) {
        if (!b->reset_requested) {
            b->stop_sequence = rd(b, R(COMMON_RECOVERY_SEQUENCE));
            /* CANCEL/admission race: record applied identity above; no new
             * admission from here. Recovery safely cancels remaining pending. */
            wr(b, R(TUNE_CMD), M(TUNE_CMD_CANCEL));
            wr(b, R(DMA_CTRL), M(DMA_CTRL_SOFT_RESET)); barrier(b);
            b->reset_requested = true;
        } else if (b->reset_requested && b->recovery_valid &&
                   b->recovery_sequence == b->stop_sequence + 1u && idle(b) && stats_empty(b) &&
                   (b->ch2_only
                        ? !(rd(b, R(CH2_ODMA_BUF_DONE)) & ~b->published & 15u)
                        : (!(rd(b, O(ODMA_BUF_DONE)) & ~b->published & 15u) &&
                           (!b->ch2_rgb || !(rd(b, R(CH2_ODMA_BUF_DONE)) & ~b->rgb_published & 15u))))) {
            wr(b, R(DMA_CTRL), 0); wr(b, R(COMMON_CTRL), 0); barrier(b);
            b->submitted = 0; b->phase = FX1_PROFILE_IDLE;
            o->flags |= NEON_ISP_OBS_DRAINED;
        }
    }
    /* Preserve raw and cumulative evidence before servicing underlying W1C
     * stream causes. DROP is flow control; framing errors quarantine compute. */
    if (b->stream_error && b->phase != FX1_SETUP_RECOVERY) {
        wr(b, R(INPUT_STREAM_ERR), b->stream_error & FX1_ISP_INPUT_STREAM_ERR_W1C_MASK);
        if (b->evidence.dma_error & 0x20u) wr(b, R(DMA_ERR), 0x20u);
        barrier(b);
    }
    o->hardware = b->evidence;
    fx1_isp_irq_ack(&b->port.io, irq, served);
    /* Always return the snapshot, including fault/recovery progress without IRQ.
     * The service bounds batches; zero flags is a diagnostic observation. */
    return o->flags || irq.common || (irq.dma & ~(uint32_t)FX1_IRQ_UNDERRUN) || irq.output ?
        NEON_CAMERA_OK : NEON_CAMERA_NO_DATA;
}
static neon_camera_result_t submit(void *device, const neon_isp_session_request_t *requests, size_t count)
{
    fx1_isp_backend_t *b = device;
    if (b->config.source == NEON_ISP_SOURCE_STREAM) return NEON_CAMERA_UNSUPPORTED;
    if (!b->owner || !requests || !count || count > 4) return NEON_CAMERA_INVALID;
    if (b->stopping || b->faulted || !b->outputs_armed) return NEON_CAMERA_BUSY;
    if (rd(b, R(COMMON_RECOVERY_STATUS)) & M(COMMON_RECOVERY_STATUS_BUSY)) return NEON_CAMERA_BUSY;
    if (!b->ch2_only) {
        if ((rd(b, GEOMETRY) & (M(CH0_GEOMETRY_STATUS_VALID) | M(CH0_GEOMETRY_STATUS_BUSY))) !=
            M(CH0_GEOMETRY_STATUS_VALID)) return NEON_CAMERA_BUSY;
        uint32_t width, height;
        if (neon_isp_active_geometry(&b->config, &width, &height) != NEON_CAMERA_OK ||
            rd(b, O(RESIZER_OUT_W)) != width || rd(b, O(RESIZER_OUT_H)) != height)
            return NEON_CAMERA_BUSY;
    } else if ((rd(b, R(CH2_GEOMETRY_STATUS)) & (M(CH2_GEOMETRY_STATUS_VALID) | M(CH2_GEOMETRY_STATUS_BUSY))) !=
               M(CH2_GEOMETRY_STATUS_VALID) ||
               rd(b, R(CH2_RESIZER_OUT_W)) != FX1_ISP_CH2_RGB_WIDTH ||
               rd(b, R(CH2_RESIZER_OUT_H)) != FX1_ISP_CH2_RGB_HEIGHT) {
        return NEON_CAMERA_BUSY;
    }
    uint32_t mask = 0, valid = rd(b, R(IDMA_BUF_VALID));
    for (size_t n = 0; n < count; ++n) {
        const neon_isp_session_request_t *request = &requests[n];
        uint8_t slot = request->input.slot;
        if (!request->serial || slot >= 4) return NEON_CAMERA_INVALID;
        if (request->input.capture_time_valid && request->input.timebase != NEON_ISP_TIMEBASE_CORE_COUNTER) return NEON_CAMERA_UNSUPPORTED;
        if (slot != (b->head + n) % 4u || ((b->submitted | valid | mask) & (1u << slot))) return NEON_CAMERA_BUSY;
        mask |= 1u << slot;
    }
    for (size_t n = 0; n < count; ++n) {
        const neon_isp_session_request_t *request = &requests[n]; uint8_t slot = request->input.slot;
        const neon_isp_session_span_t *v = &b->config.inputs[slot];
        b->port.prepare(b->port.io.user, v->address, v->bytes, false);
        wr(b, R(IDMA_BUF_TAG0) + 4u * slot, request->input.tag);
        wr(b, R(IDMA_BUF_TS0) + 4u * slot, request->input.capture_time_valid ? request->input.capture_timestamp : 0);
        b->requests[slot] = *request;
    }
    b->submitted |= mask;
    barrier(b); wr(b, R(IDMA_BUF_VALID), mask); barrier(b);
    wr(b, R(COMMON_CTRL), M(COMMON_CTRL_ISP_EN));
    wr(b, R(DMA_CTRL), (63u << 8) | M(DMA_CTRL_IDMA_EN) | M(DMA_CTRL_ODMA_EN)); barrier(b);
    b->head = (uint8_t)((b->head + count) % 4u);
    return NEON_CAMERA_OK;
}
static neon_camera_result_t release_outputs(void *device, uint32_t slots)
{
    fx1_isp_backend_t *b = device;
    if (!b->owner || !slots || (slots & ~15u) || (b->published & slots) != slots) return NEON_CAMERA_STALE;
    uint32_t rgb_slots = 0;
    if (b->ch2_rgb) {
        for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i) if (slots & (1u << i)) {
            if (b->rgb_slot[i] >= NEON_ISP_SESSION_SLOTS) return NEON_CAMERA_STALE;
            rgb_slots |= 1u << b->rgb_slot[i];
        }
        if ((b->rgb_published & rgb_slots) != rgb_slots) return NEON_CAMERA_STALE;
    }
    if (!b->ch2_only) { wr(b, O(ODMA_BUF_DONE), slots); barrier(b); }
    if (b->ch2_rgb) { wr(b, R(CH2_ODMA_BUF_DONE), rgb_slots); barrier(b); }
    if ((!b->ch2_only && (rd(b, O(ODMA_BUF_DONE)) & slots)) ||
        (b->ch2_rgb && (rd(b, R(CH2_ODMA_BUF_DONE)) & rgb_slots))) return NEON_CAMERA_BUSY;
    b->published &= ~slots;
    if (b->ch2_rgb) {
        b->rgb_published &= ~rgb_slots;
        for (unsigned i = 0; i < NEON_ISP_SESSION_SLOTS; ++i)
            if (slots & (1u << i)) b->rgb_slot[i] = NEON_ISP_SESSION_SLOTS;
    }
    if (!b->stopping && !b->faulted) {
        if (!b->ch2_only) {
            for (unsigned i = 0; i < 4; ++i) if (slots & (1u << i)) {
                const neon_isp_session_buffer_t *v = &b->config.outputs[i];
                b->port.prepare(b->port.io.user, v->y.address, v->y.bytes, true);
                b->port.prepare(b->port.io.user, v->uv.address, v->uv.bytes, true);
            }
        }
        if (b->ch2_rgb) {
            for (unsigned i = 0; i < 4; ++i) if (rgb_slots & (1u << i))
                b->port.prepare(b->port.io.user, rgb_slot_address(b,i), FX1_ISP_CH2_RGB_SLOT_BYTES, true);
        }
        barrier(b);
        if (!b->ch2_only) wr(b, O(ODMA_BUF_FREE), slots);
        if (b->ch2_rgb) wr(b, R(CH2_ODMA_BUF_FREE), rgb_slots);
        barrier(b);
    }
    return NEON_CAMERA_OK;
}
static neon_camera_result_t apply(void *device, const neon_isp_session_transaction_t *t)
{
    fx1_isp_backend_t *b = device;
    return b->owner ? fx1_isp_profile_queue(b, t) : NEON_CAMERA_INVALID;
}
static neon_camera_result_t stop(void *device)
{
    fx1_isp_backend_t *b = device;
    if (!b->owner) return NEON_CAMERA_INVALID;
    b->stopping = true;
    return NEON_CAMERA_PENDING;
}
neon_camera_result_t fx1_isp_backend_init(fx1_isp_backend_t *b, const fx1_isp_backend_port_t *p)
{
    if (!b || !p || !p->io.read || !p->io.write || !p->io.barrier ||
        !p->prepare || !p->complete || !p->attach || !p->detach) return NEON_CAMERA_INVALID;
    *b = (fx1_isp_backend_t){.port = *p,
        .ch2_rgb_base = FX1_ISP_CH2_RGB_BASE,
        .ch2_rgb_slot_stride = FX1_ISP_CH2_RGB_SLOT_STRIDE};
    return NEON_CAMERA_OK;
}
uint32_t fx1_isp_ch2_done(fx1_isp_backend_t *b)
{ return b->ch2_stream.enabled && b->outputs_armed ? rd(b, R(CH2_ODMA_BUF_DONE)) & 15u : 0u; }
uint32_t fx1_isp_ch2_frame(fx1_isp_backend_t *b, unsigned slot)
{ return rd(b, R(TUNE_CH2_BUF0_FRAME) + 4u * slot); }
void fx1_isp_ch2_free(fx1_isp_backend_t *b, uint32_t slots)
{
    if (!(slots &= 15u) || b->stopping || b->faulted || !b->outputs_armed) return;
    wr(b, R(CH2_ODMA_BUF_DONE), slots); barrier(b);
    wr(b, R(CH2_ODMA_BUF_FREE), slots); barrier(b);
}
neon_camera_result_t fx1_isp_backend_read_stats_selected(fx1_isp_backend_t *b,unsigned engine,
    neon_isp_stats_sample_t *sample,fx1_isp_stats_select_fn select,void *user)
{
    if (!b || !b->owner || !sample || engine > 2u) return NEON_CAMERA_INVALID;
    if (!(b->config.stats_capture_mask & (1u << engine)) || b->stopping) return NEON_CAMERA_NO_DATA;
    sample->engine = (neon_isp_stats_engine_t)engine;
    neon_camera_result_t r = engine == 0 ? fx1_isp_stats_aec_selected(&b->port.io, &sample->data.aec,select,user) :
        engine == 1 ? fx1_isp_stats_awb_selected(&b->port.io, &sample->data.awb,select,user) : fx1_isp_stats_af_selected(&b->port.io, &sample->data.af,select,user);
    if(r==NEON_CAMERA_CANCELLED) ++b->stats_discarded[engine];
    if (r == NEON_CAMERA_OK || r == NEON_CAMERA_INVALID || r==NEON_CAMERA_CANCELLED) {
        uint32_t event = rd(b, stat_event[engine]);
        const uint32_t masks[] = {FX1_ISP_AEC_STATUS_W1C_MASK, FX1_ISP_AWB_STATUS_W1C_MASK, FX1_ISP_AF_STATUS_W1C_MASK};
        if (event & masks[engine]) wr(b, stat_event[engine], event & masks[engine]);
        barrier(b);
    }
    return r;
}
static neon_camera_result_t read_stats(void *device,unsigned engine,neon_isp_stats_sample_t *sample)
{ return fx1_isp_backend_read_stats_selected(device,engine,sample,NULL,NULL); }
const neon_isp_session_backend_t *fx1_isp_backend_ops(void)
{
    static const neon_isp_session_backend_t ops = {
        NEON_ISP_SESSION_ABI, NEON_ISP_SESSION_REQUIRED_CAPS,
        claim, release, begin, poll, submit, release_outputs, apply, stop, read_stats};
    return &ops;
}
