#include "Vp1902GraphRunner.h"

#include <string.h>

#ifdef FX1_VP1902
#include "fx1_vp1902_memory_map.h"
#include "hal/NpuMmio.h"
#include "uart.h"
#endif

namespace {

inline uint32_t alignUp(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

inline void graphMemFence()
{
#if defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

inline uint32_t readCycles()
{
#ifdef FX1_VP1902
    return fx1_cycles();
#else
    return 0u;
#endif
}

struct StepHookCtx {
    const Vp1902WorkspacePlan *plan;
    const Vp1902StepOverride *overrides;
    uint32_t num_overrides;
    uint32_t input_bus_addr;
    uint32_t out_bases[VP1902_PKG_MAX_OUTPUTS];
    uint32_t delta_model;
    uint32_t delta_arena;
    uint32_t delta_stage;
    uint32_t delta_rowstk;
    vp1902_service_fn service_cb;
    void *service_user;
    void (*dfc_busy_fn)(void *, uint32_t);
    void *dfc_busy_user;
    Vp1902RunStats *stats;
    uint32_t prev_step_idx;
    uint8_t  prev_kind;
    uint32_t prev_t;
    bool     has_prev;
};

#ifdef FX1_VP1902
void onDfcBusyTrampoline(void *user, uint32_t step_idx)
{
    StepHookCtx *ctx = static_cast<StepHookCtx *>(user);
    if (ctx && ctx->dfc_busy_fn) {
        ctx->dfc_busy_fn(ctx->dfc_busy_user, step_idx);
    }
}

void onPollTrampoline(void *user)
{
    StepHookCtx *ctx = static_cast<StepHookCtx *>(user);
    if (ctx && ctx->service_cb) {
        ctx->service_cb(ctx->service_user);
    }
}
#endif

void recordStepCycles(StepHookCtx *ctx, uint32_t now)
{
    if (!ctx->has_prev || !ctx->stats) return;
    const uint32_t dt = now - ctx->prev_t;
    if (ctx->prev_kind == 0u) ctx->stats->conv_cycles += dt;
    else if (ctx->prev_kind == 1u) ctx->stats->add_cycles += dt;
    else if (ctx->prev_kind == 2u) ctx->stats->pool_cycles += dt;
    else if (ctx->prev_kind == 3u) ctx->stats->copy_cycles += dt;
    else if (ctx->prev_kind == 4u) ctx->stats->upsample_cycles += dt;
    else if (ctx->prev_kind == 7u) ctx->stats->lut_direct_cycles += dt;
    if (ctx->prev_step_idx < VP1902_MAX_STEP_LOG) {
        ctx->stats->step_cycles[ctx->prev_step_idx] = dt;
        ctx->stats->step_kind[ctx->prev_step_idx] = ctx->prev_kind;
    }
    if (dt > ctx->stats->slowest_step_cycles) {
        ctx->stats->slowest_step_cycles = dt;
        ctx->stats->slowest_step_idx = ctx->prev_step_idx;
    }
}

void applyStepBases(StepHookCtx *ctx, uint32_t step_idx, uint8_t kind, uint8_t base_mask, uint32_t sp[7])
{
    const uint32_t now = readCycles();
    recordStepCycles(ctx, now);
    ctx->prev_step_idx = step_idx;
    ctx->prev_kind = kind;
    ctx->prev_t = now;
    ctx->has_prev = true;
    if (ctx->stats) ++ctx->stats->steps_run;

    /* Keep ISP CH2 ODMA buffers drained across all 108 NPU steps. */
    if (ctx->service_cb) {
        ctx->service_cb(ctx->service_user);
    }

    /* Position-independent region delta adjustment (0 when running at default VP_MIRROR map). */
    const Vp1902WorkspacePlan &pl = *ctx->plan;
    if (ctx->delta_model != 0u && ((base_mask >> 1) & 1u) && sp[1] >= pl.packed_model_base &&
        sp[1] < pl.packed_model_base + pl.pkg_bytes) {
        sp[1] += ctx->delta_model;
    }
    if (ctx->delta_stage != 0u && ((base_mask >> 2) & 1u) && sp[2] >= pl.packed_stage_base &&
        sp[2] < pl.packed_stage_base + pl.stage_bytes) {
        sp[2] += ctx->delta_stage;
    }
    if (ctx->delta_arena != 0u) {
        for (uint32_t s = 3u; s <= 5u; ++s) {
            if (((base_mask >> s) & 1u) && sp[s] >= pl.packed_arena_base &&
                sp[s] < pl.packed_arena_base + pl.arena_bytes) {
                sp[s] += ctx->delta_arena;
            }
        }
    }
    if (ctx->delta_rowstk != 0u && ((base_mask >> 6) & 1u) && sp[6] >= pl.packed_rowstk_base &&
        sp[6] < pl.packed_rowstk_base + pl.rowstk_bytes) {
        sp[6] += ctx->delta_rowstk;
    }

    /* Zero-mutation dynamic IO overrides (input NCHW + 4-slot FIFO ring reg/cls + optional PP_OUT). */
    for (uint32_t i = 0u; i < ctx->num_overrides; ++i) {
        const Vp1902StepOverride &ov = ctx->overrides[i];
        if (ov.step_idx != step_idx || ov.space_idx < 1u || ov.space_idx > 6u) continue;
        if (ov.role == VP1902_OVR_INPUT) {
            sp[ov.space_idx] = ctx->input_bus_addr + ov.addend;
        } else if (ov.role >= VP1902_OVR_OUTPUT_0 && ov.role <= VP1902_OVR_OUTPUT_3) {
            const uint32_t oid = static_cast<uint32_t>(ov.role - VP1902_OVR_OUTPUT_0);
            if (oid < pl.num_outputs) {
                sp[ov.space_idx] = ctx->out_bases[oid] + ov.addend;
            }
        } else if (ov.role == VP1902_OVR_PP_OUT) {
            sp[ov.space_idx] = pl.pp_out_base + ov.addend;
        }
    }
}

#ifdef FX1_VP1902
void onStepTrampoline(void *user, uint32_t step_idx, uint8_t kind, uint8_t base_mask,
                      CpuDirectExecutor::Bases *b)
{
    applyStepBases(static_cast<StepHookCtx *>(user), step_idx, kind, base_mask, b->sp);
}
#else
uint32_t hostCdpRecLen(uint32_t w0)
{
    const uint8_t op = static_cast<uint8_t>(w0 & 0xFFu);
    const uint8_t b1 = static_cast<uint8_t>((w0 >> 8) & 0xFFu);
    switch (op) {
    case 0x00u: return 4u;
    case 0x01u: return 30u;
    case 0x02u:
    case 0x03u:
    case 0x21u:
    case 0x22u:
    case 0x42u:
    case 0x43u:
    case 0xFFu: return 1u;
    case 0x10u: return 4u;
    case 0x11u: return 11u;
    case 0x12u: return 12u;
    case 0x13u: return 6u;
    case 0x20u: return 3u;
    case 0x23u: return 1u + 2u * static_cast<uint32_t>(b1);
    case 0x41u:
        return (w0 >> 24) == 0u ? (1u + b1 + ((w0 >> 16) & 0xFFu))
                                : (((w0 >> 24) == 1u && b1 == 0u) ? (1u + 2u * ((w0 >> 16) & 0xFFu)) : 0u);
    case 0x44u: {
        if (b1 & 0x81u) return 0u;
        uint32_t cnt = 0u;
        for (uint32_t s = 1u; s < 7u; ++s) cnt += (b1 >> s) & 1u;
        return 1u + cnt;
    }
    case 0x45u: return 4u;
    case 0x30u:
        if (b1 == 1u) return 14u;
        if (b1 == 2u) return 6u;
        if (b1 == 3u) return 13u;
        if (b1 == 4u) return 5u;
        if (b1 == 5u) return 6u;
        return 0u;
    default: return 0u;
    }
}
#endif

} // namespace

extern "C" void vp1902_default_memory_regions(Vp1902MemoryRegions *regions)
{
    if (!regions) return;
#ifdef FX1_VP1902
    regions->model_base    = FX1_VP1902_MODEL_DDR_BASE;
    regions->model_size    = FX1_VP1902_MODEL_DDR_SIZE;
    regions->arena_base    = FX1_VP1902_ARENA_BASE;
    regions->arena_size    = FX1_VP1902_ARENA_SIZE;
    regions->npu_work_base = FX1_VP1902_NPU_WORK_BASE;
    regions->npu_work_size = FX1_VP1902_NPU_WORK_SIZE;
    regions->out_base      = FX1_VP1902_OUT_BASE;
    regions->out_size      = FX1_VP1902_OUT_SIZE;
#else
    regions->model_base    = 0xDC000000u;
    regions->model_size    = 0x03000000u;
    regions->arena_base    = 0xDF000000u;
    regions->arena_size    = 0x01000000u;
    regions->npu_work_base = 0xD8000000u;
    regions->npu_work_size = 0x04000000u;
    regions->out_base      = 0xD2000000u;
    regions->out_size      = 0x02000000u;
#endif
}

extern "C" uint32_t vp1902_crc32(uint32_t init_crc, const void *data, uint32_t bytes)
{
#ifdef FX1_VP1902
    return fx1_vp1902_crc32_update(init_crc, data, bytes);
#else
    static const uint32_t lut[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
    };
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t c = ~init_crc;
    for (uint32_t i = 0u; i < bytes; ++i) {
        c ^= p[i];
        c = (c >> 4) ^ lut[c & 0xFu];
        c = (c >> 4) ^ lut[c & 0xFu];
    }
    return ~c;
#endif
}

extern "C" uint32_t vp1902_fnv1a32(const void *data, uint32_t bytes)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t h = 2166136261u;
    while (bytes && ((reinterpret_cast<uintptr_t>(p) & 3u) != 0u)) {
        h ^= *p++;
        h *= 16777619u;
        --bytes;
    }
    const uint32_t *wp = reinterpret_cast<const uint32_t *>(p);
    while (bytes >= 4u) {
        const uint32_t w = *wp++;
        h ^= (w & 0xFFu);         h *= 16777619u;
        h ^= ((w >> 8) & 0xFFu);  h *= 16777619u;
        h ^= ((w >> 16) & 0xFFu); h *= 16777619u;
        h ^= (w >> 24);           h *= 16777619u;
        bytes -= 4u;
    }
    p = reinterpret_cast<const uint8_t *>(wp);
    while (bytes--) {
        h ^= *p++;
        h *= 16777619u;
    }
    return h;
}

void Vp1902GraphRunner::reset()
{
    memset(&plan_, 0, sizeof(plan_));
    bitstream_id_ = 0u;
    dfc_words_ = 0u;
    npu_ready_ = false;
    opgen_ready_ = false;
    compute_fnv_ = false;
}

void Vp1902GraphRunner::resetLutCache()
{
#ifdef FX1_VP1902
    npu_.resetLutCache();
#endif
}

void Vp1902GraphRunner::resetHwShadow()
{
#ifdef FX1_VP1902
    npu_.resetHwShadow();
#endif
}

void Vp1902GraphRunner::setBramBuffers(uint32_t *prog_win, uint32_t prog_win_words,
                                       uint8_t *work_buf, uint32_t work_buf_bytes)
{
#ifdef FX1_VP1902
    npu_.setBramBuffers(prog_win, prog_win_words, work_buf, work_buf_bytes);
#else
    (void)prog_win; (void)prog_win_words; (void)work_buf; (void)work_buf_bytes;
#endif
}

void Vp1902GraphRunner::setTdmaShadowEnabled(bool enable)
{
#ifdef FX1_VP1902
    npu_.setTdmaShadowEnabled(enable);
#else
    (void)enable;
#endif
}

#ifdef FX1_VP1902
void Vp1902GraphRunner::setUpsampleMode(CpuDirectExecutor::UpsampleMode mode)
{
    npu_.setUpsampleMode(mode);
}

CpuDirectExecutor::UpsampleMode Vp1902GraphRunner::upsampleMode() const
{
    return npu_.upsampleMode();
}

int Vp1902GraphRunner::runUpsampleTest(uint32_t src_addr, uint32_t dst_addr,
                                       uint32_t C, uint32_t H, uint32_t W, uint32_t scale,
                                       CpuDirectExecutor::UpsampleMode mode, uint32_t *out_cycles)
{
    if (!opgen_ready_) return -1;
    const CpuDirectExecutor::UpsampleMode prev = npu_.upsampleMode();
    npu_.setUpsampleMode(mode);
    const uint32_t prog[11] = {
        CDP_HEADER, NEON_CDP_MAGIC, 11u, VP1902_CDP_PLATFORM_ID,
        static_cast<uint32_t>(CDP_UPSAMPLE) | (3u << 8) | (5u << 16) | ((scale & 0xFFu) << 24),
        0u, 0u, C, H, W,
        CDP_END
    };
    NeonCdProgramInstr ins{};
    ins.opcode = static_cast<NeonOpcode>(0x0Bu);
    ins.kind = 4u;
    ins.prog_bytes = sizeof(prog);
    CpuDirectExecutor::Bases b{};
    b.sp[3] = src_addr;
    b.sp[5] = dst_addr;
    graphMemFence();
    const uint32_t t0 = readCycles();
    const int rc = npu_.run(ins, prog, b, nullptr, true);
    graphMemFence();
    const uint32_t dt = readCycles() - t0;
    npu_.setUpsampleMode(prev);
    if (out_cycles) *out_cycles = dt;
    return rc;
}

uint32_t Vp1902GraphRunner::runGvuLongReadSelfTest(uint32_t bram_scratch, uint32_t ddr_scratch)
{
    g_cd_gvu_read_max = VP1902_GVU_BANK_READ_MAX;
#ifdef NEON_FPGA_GVU_LONG_READ
    if (npu_ready_ && (bitstream_id_ == FX1_VP1902_BS_27E9A41 || bitstream_id_ == FX1_VP1902_BS_509EDE1)) {
        g_cd_gvu_read_max = npu_.gvuLongReadSelfTest(bram_scratch, ddr_scratch);
    }
#else
    (void)bram_scratch;
    (void)ddr_scratch;
#endif
    return g_cd_gvu_read_max;
}
#endif

uint32_t Vp1902GraphRunner::gvuReadCap() const
{
#ifdef FX1_VP1902
    return CD_GVU_READ_CAP();
#else
    return 32768u;
#endif
}

bool Vp1902GraphRunner::bramAccelEnabled() const
{
#ifdef FX1_VP1902
    return npu_.bramEnabled();
#else
    return false;
#endif
}

bool Vp1902GraphRunner::tdmaShadowEnabled() const
{
#ifdef FX1_VP1902
    return npu_.tdmaShadowEnabled();
#else
    return false;
#endif
}

#ifndef FX1_VP1902
void Vp1902GraphRunner::setHostMemory(uint8_t *mem_base, uint32_t bus_base, uint32_t bus_size,
                                      vp1902_step_mock_fn mock_step, void *mock_user,
                                      uint32_t simulated_dfc_words)
{
    host_mem_ = mem_base;
    host_bus_base_ = bus_base;
    host_bus_size_ = bus_size;
    mock_step_ = mock_step;
    mock_user_ = mock_user;
    dfc_words_ = simulated_dfc_words;
    bitstream_id_ = (simulated_dfc_words == 113u) ? 3u : 0u;
    npu_ready_ = (mock_step_ != nullptr);
    opgen_ready_ = true;
}
#endif

uint8_t *Vp1902GraphRunner::busToPtr(uint32_t bus_addr) const
{
#ifdef FX1_VP1902
    return reinterpret_cast<uint8_t *>(static_cast<uintptr_t>(bus_addr));
#else
    if (!host_mem_ || bus_addr < host_bus_base_ || (bus_addr - host_bus_base_) >= host_bus_size_) {
        return nullptr;
    }
    return host_mem_ + (bus_addr - host_bus_base_);
#endif
}

const uint8_t *Vp1902GraphRunner::busToConstPtr(uint32_t bus_addr) const
{
    return busToPtr(bus_addr);
}

bool Vp1902GraphRunner::initNpu()
{
#ifdef FX1_VP1902
    auto mapped = [](uint32_t off) -> bool {
        return fx1_npu_mmio_read32(FX1_VP1902_NPU_DFC_OFF + off) != FX1_VP1902_DFC_UNMAPPED;
    };
    if (!mapped(FX1_VP1902_DFC_W86_OFF)) {
        bitstream_id_ = FX1_VP1902_BS_746E1BD;
        dfc_words_ = 86u;
    } else if (!mapped(FX1_VP1902_DFC_W103_OFF)) {
        bitstream_id_ = FX1_VP1902_BS_UNKNOWN;
        dfc_words_ = 0u;
    } else if (!mapped(FX1_VP1902_DFC_PAST_OFF)) {
        bitstream_id_ = FX1_VP1902_BS_27E9A41;
        dfc_words_ = 104u;
    } else if (mapped(FX1_VP1902_DFC_GEO_LAST_OFF) && !mapped(FX1_VP1902_DFC_GEO_PAST_OFF)) {
        bitstream_id_ = FX1_VP1902_BS_509EDE1;
        dfc_words_ = FX1_VP1902_DFC_WORDS;
    } else {
        bitstream_id_ = FX1_VP1902_BS_UNKNOWN;
        dfc_words_ = 0u;
    }

    npu_.boot();
    npu_.setDfcWords(dfc_words_);
    opgen_ready_ = npu_.opgen();
    npu_ready_ = npu_.bootOk() && opgen_ready_ && (dfc_words_ != 0u);
    return npu_ready_;
#else
    return npu_ready_;
#endif
}

int Vp1902GraphRunner::validateAndPlan(const Vp1902MemoryRegions &regions)
{
    memset(&plan_, 0, sizeof(plan_));
    if (regions.model_size < sizeof(Vp1902PkgHeader) ||
        regions.arena_size == 0u || regions.npu_work_size == 0u || regions.out_size == 0u) {
        return -1;
    }
    graphMemFence();
    const Vp1902PkgHeader *hdr = reinterpret_cast<const Vp1902PkgHeader *>(busToConstPtr(regions.model_base));
    if (!hdr) return -2;
    if (hdr->magic != VP1902_PKG_MAGIC || hdr->version != VP1902_PKG_VERSION) {
        return -3;
    }
    if (hdr->total_bytes < sizeof(Vp1902PkgHeader) || hdr->total_bytes > regions.model_size) {
        return -4;
    }
    if (hdr->num_steps == 0u || hdr->num_outputs == 0u || hdr->num_outputs > VP1902_PKG_MAX_OUTPUTS ||
        hdr->num_overrides > VP1902_PKG_MAX_OVERRIDES) {
        return -5;
    }
    if ((hdr->prog_offset & 3u) != 0u || (hdr->prog_bytes & 3u) != 0u || hdr->prog_bytes < 20u ||
        hdr->prog_offset + hdr->prog_bytes > hdr->total_bytes ||
        hdr->const_offset + hdr->const_bytes > hdr->total_bytes ||
        hdr->overrides_offset + hdr->num_overrides * sizeof(Vp1902StepOverride) > hdr->total_bytes) {
        return -6;
    }

    const uint8_t *pkg_bytes = reinterpret_cast<const uint8_t *>(hdr);
    uint32_t got_crc = 0u;
    const uint32_t crc_total = hdr->total_bytes - 16u;
    for (uint32_t off = 0u; off < crc_total; off += 16384u) {
        const uint32_t chunk = (crc_total - off < 16384u) ? (crc_total - off) : 16384u;
        got_crc = vp1902_crc32(got_crc, pkg_bytes + 16u + off, chunk);
#ifdef FX1_VP1902
        if (fx1_vp1902_uart_service) fx1_vp1902_uart_service();
#endif
    }
    if (got_crc != hdr->payload_crc32) {
        return -7;
    }
    if (dfc_words_ != 0u && hdr->dfc_words != dfc_words_) {
        return -8;
    }

    /* 1. MODEL (BLOB mirror: 0xDC000000..0xDEFFFFFF) */
    plan_.pkg_base = regions.model_base;
    plan_.pkg_bytes = hdr->total_bytes;
    plan_.prog_offset = hdr->prog_offset;
    plan_.prog_bytes = hdr->prog_bytes;
    plan_.const_offset = hdr->const_offset;
    plan_.const_bytes = hdr->const_bytes;

    /* 2. ARENA (ARENA mirror: 0xDF000000..0xDFFFFFFF, 16 MiB) */
    plan_.arena_base = regions.arena_base;
    plan_.arena_bytes = alignUp(hdr->arena_bytes, 64u);
    if (plan_.arena_bytes > regions.arena_size) {
        memset(&plan_, 0, sizeof(plan_));
        return -10;
    }

    /* 3. NPU_WORK (0xD8000000..0xDBFFFFFF: STAGE + ROWSTK + optional PP_OUT + 256-B GVU LUT scratch) */
    plan_.stage_base = regions.npu_work_base;
    plan_.stage_bytes = alignUp(hdr->stage_bytes ? hdr->stage_bytes : 262144u, 64u);
    plan_.rowstk_base = plan_.stage_base + plan_.stage_bytes;
    plan_.rowstk_bytes = alignUp(hdr->rowstk_bytes, 64u);
    plan_.pp_out_base = plan_.rowstk_base + plan_.rowstk_bytes;
    plan_.pp_out_bytes = alignUp(hdr->pp_out_bytes, 64u);
    plan_.gvu_lut_scratch_base = alignUp(plan_.pp_out_base + plan_.pp_out_bytes, 64u);
    const uint32_t npu_work_used = (plan_.gvu_lut_scratch_base - plan_.stage_base) + 4096u;
    if (npu_work_used > regions.npu_work_size) {
        memset(&plan_, 0, sizeof(plan_));
        return -11;
    }

    /* 4. OUT 4-slot FIFO ring (0xD2000000..0xD3FFFFFF, 4 x 8 MiB slots). */
    if (regions.out_size < 0x02000000u) {
        memset(&plan_, 0, sizeof(plan_));
        return -12;
    }
    plan_.num_outputs = hdr->num_outputs;
    plan_.reg_output_idx = (hdr->num_outputs > 1u) ? 1u : 0u;
    plan_.cls_output_idx = 0u;
    uint32_t fallback_off = 0x40u;
    for (uint32_t k = 0u; k < hdr->num_outputs; ++k) {
        plan_.output_bytes[k] = hdr->output_bytes[k];
        if (hdr->output_bytes[k] == 537600u) {
            plan_.reg_output_idx = k;
            plan_.output_bases[k] = regions.out_base + 0x00000040u;
        } else if (hdr->output_bytes[k] == 16800u) {
            plan_.cls_output_idx = k;
            plan_.output_bases[k] = regions.out_base + 0x00083440u;
        } else {
            plan_.output_bases[k] = regions.out_base + fallback_off;
            fallback_off += alignUp(hdr->output_bytes[k], 64u);
        }
    }
    plan_.bbox_ring_base = regions.out_base;
    plan_.workspace_end = regions.arena_base + plan_.arena_bytes;

    plan_.input_bytes = hdr->input_bytes;
    plan_.input_encoding = hdr->input_encoding;
    plan_.dfc_words = hdr->dfc_words;
    plan_.num_steps = hdr->num_steps;
    plan_.num_frags = hdr->num_frags;
    plan_.num_overrides = hdr->num_overrides;
    plan_.flags = hdr->flags;
    plan_.packed_model_base = hdr->packed_model_base;
    plan_.packed_arena_base = hdr->packed_arena_base;
    plan_.packed_stage_base = hdr->packed_stage_base;
    plan_.packed_rowstk_base = hdr->packed_rowstk_base;
    plan_.payload_crc32 = hdr->payload_crc32;
    plan_.source_model_crc32 = hdr->source_model_crc32;
    plan_.programs_validated = false;

#ifdef FX1_VP1902
    if (npu_ready_) {
        NeonCdProgramInstr ins{};
        ins.opcode = static_cast<NeonOpcode>(0x0Bu);
        ins.kind = CD_KIND_GRAPH;
        ins.prog_offset = hdr->prog_offset;
        ins.prog_bytes = hdr->prog_bytes;
        const uint32_t *prog_words = reinterpret_cast<const uint32_t *>(pkg_bytes + hdr->prog_offset);
        if (npu_.validateProgram(ins, prog_words) != 0) {
            memset(&plan_, 0, sizeof(plan_));
            return -13;
        }
        plan_.programs_validated = true;
    }
#endif
    plan_.valid = true;
    return 0;
}

int Vp1902GraphRunner::runToOutputs(uint32_t input_nchw_bus_addr,
                                    const uint32_t *output_bases_override,
                                    vp1902_service_fn service_cb,
                                    void *service_user,
                                    Vp1902RunStats *stats)
{
    Vp1902RunStats local_st{};
    if (!plan_.valid || !npu_ready_) {
        local_st.last_rc = -100;
        if (stats) *stats = local_st;
        return -100;
    }
    if ((plan_.flags & VP1902_PKG_FLAG_GVU_LONG_READ) != 0u && !gvuLongReadVerified()) {
#ifdef FX1_VP1902
        uart_puts("[GraphRunner] ERROR model requires GVU long-read (>64 B) but runtime cap=64 B "
                  "(needs errata-1-free bitstream + FX1_VP1902_GVU_LONG_READ=ON)\r\n");
#endif
        local_st.last_rc = -10;
        if (stats) *stats = local_st;
        return -10;
    }

    const uint8_t *pkg = busToConstPtr(plan_.pkg_base);
    const Vp1902PkgHeader *hdr = reinterpret_cast<const Vp1902PkgHeader *>(pkg);
    const Vp1902StepOverride *ddr_overrides = reinterpret_cast<const Vp1902StepOverride *>(pkg + hdr->overrides_offset);
    const uint32_t num_ovr = hdr->num_overrides <= VP1902_PKG_MAX_OVERRIDES ? hdr->num_overrides : VP1902_PKG_MAX_OVERRIDES;
    Vp1902StepOverride local_overrides[VP1902_PKG_MAX_OVERRIDES];
    if (num_ovr > 0u) {
        memcpy(local_overrides, ddr_overrides, num_ovr * sizeof(Vp1902StepOverride));
    }
    const uint32_t *prog_words = reinterpret_cast<const uint32_t *>(pkg + hdr->prog_offset);

    StepHookCtx hook_ctx{};
    hook_ctx.plan = &plan_;
    hook_ctx.overrides = local_overrides;
    hook_ctx.num_overrides = num_ovr;
    hook_ctx.input_bus_addr = input_nchw_bus_addr;
    for (uint32_t k = 0u; k < plan_.num_outputs; ++k) {
        hook_ctx.out_bases[k] = output_bases_override ? output_bases_override[k] : plan_.output_bases[k];
    }
    hook_ctx.delta_model = plan_.pkg_base - plan_.packed_model_base;
    hook_ctx.delta_arena = plan_.arena_base - plan_.packed_arena_base;
    hook_ctx.delta_stage = plan_.stage_base - plan_.packed_stage_base;
    hook_ctx.delta_rowstk = plan_.rowstk_base - plan_.packed_rowstk_base;
    hook_ctx.service_cb = service_cb;
    hook_ctx.service_user = service_user;
    hook_ctx.dfc_busy_fn = dfc_busy_fn_;
    hook_ctx.dfc_busy_user = dfc_busy_user_;
    hook_ctx.stats = &local_st;

#ifdef FX1_VP1902
    npu_.resetHwShadow();
    const CdMmioStats s0 = npu_.stats();
    const uint32_t hits0 = npu_.bramSramcHits();
    const uint32_t refills0 = npu_.bramProgRefills();
#endif
    const uint32_t t_all0 = readCycles();
    graphMemFence();

    int rc = 0;
#ifdef FX1_VP1902
    NeonCdProgramInstr ins{};
    ins.opcode = static_cast<NeonOpcode>(0x0Bu);
    ins.kind = CD_KIND_GRAPH;
    ins.prog_offset = hdr->prog_offset;
    ins.prog_bytes = hdr->prog_bytes;
    ins.const_offset = hdr->const_offset;
    ins.const_bytes = hdr->const_bytes;
    ins.in0_bytes = hdr->input_bytes;

    CpuDirectExecutor::Bases init_b{};
    CpuDirectExecutor::GraphHooks hooks{onStepTrampoline, &hook_ctx,
                                        dfc_busy_fn_ ? onDfcBusyTrampoline : nullptr,
                                        service_cb ? onPollTrampoline : nullptr};
    rc = npu_.run(ins, prog_words, init_b, nullptr, plan_.programs_validated, &hooks);
#else
    /* Host-only whole-graph stream simulator: walks every record, executes applyStepBases()
     * at every CDP_BASES, and invokes mock_step_() with the exact post-override spaces[7]. */
    const uint32_t n_words = hdr->prog_bytes / 4u;
    uint32_t sp[7] = {0u, 0u, 0u, 0u, 0u, 0u, 0u};
    uint32_t step_idx = 0u;
    uint32_t i = 0u;
    while (i < n_words && rc == 0) {
        const uint32_t w = prog_words[i];
        const uint8_t op = static_cast<uint8_t>(w & 0xFFu);
        const uint8_t b1 = static_cast<uint8_t>((w >> 8) & 0xFFu);
        const uint8_t b2 = static_cast<uint8_t>((w >> 16) & 0xFFu);
        const uint32_t wl = hostCdpRecLen(w);
        if (wl == 0u || i + wl > n_words) {
            rc = -1;
            break;
        }
        if (op == 0x44u) {
            uint32_t k = 0u;
            for (uint32_t s = 1u; s < 7u; ++s) {
                if ((b1 >> s) & 1u) sp[s] = prog_words[i + 1u + k++];
            }
            applyStepBases(&hook_ctx, step_idx, b2, b1, sp);
            rc = mock_step_(mock_user_, step_idx, b2, sp);
            ++step_idx;
        } else if (op == 0xFFu) {
            break;
        }
        i += wl;
    }
#endif

    graphMemFence();
    const uint32_t t_all1 = readCycles();
    recordStepCycles(&hook_ctx, t_all1);
    local_st.total_cycles = t_all1 - t_all0;
#ifdef FX1_VP1902
    const CdMmioStats &s1 = npu_.stats();
    local_st.npu_starts = static_cast<uint32_t>(s1.starts - s0.starts);
    local_st.dma_cmds = static_cast<uint32_t>(s1.dma_cmds - s0.dma_cmds);
    local_st.opgen_cmds = static_cast<uint32_t>(s1.opgen_cmds - s0.opgen_cmds);
    local_st.bram_sramc_hits = npu_.bramSramcHits() - hits0;
    local_st.bram_prog_refills = npu_.bramProgRefills() - refills0;
#endif
    if (rc != 0) {
        local_st.last_rc = rc;
        if (stats) *stats = local_st;
        return rc;
    }

    if (compute_fnv_) {
        const uint32_t t_fnv0 = readCycles();
        for (uint32_t k = 0u; k < plan_.num_outputs; ++k) {
            const uint8_t *optr = busToConstPtr(hook_ctx.out_bases[k]);
            local_st.output_fnv1a[k] = optr ? vp1902_fnv1a32(optr, plan_.output_bytes[k]) : 0u;
        }
        local_st.fnv_cycles = readCycles() - t_fnv0;
    } else {
        local_st.fnv_cycles = 0u;
    }

    local_st.last_rc = 0;
    if (stats) *stats = local_st;
    return 0;
}
