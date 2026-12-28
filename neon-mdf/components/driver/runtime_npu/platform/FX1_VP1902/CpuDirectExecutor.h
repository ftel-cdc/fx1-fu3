// CpuDirectExecutor.h -- Firmware interpreter for CpuDirect CD_PROGRAM (0x0B)
// Synced with Q7 protocol v8 (whole-graph CDP_BASES/CDP_TRACE, CDP_DFC_LOAD/START/WAIT,
// CD_KIND_LUT_DIRECT, CD_HOST_LUT8, CD_HOST_PP_YOLOV8, mandatory upsampleStream default,
// gvuLongReadSelfTest 32 KiB cap + dfcLoad -10 guard) + FX1_VP1902 extensions.
#pragma once
#include <cstdint>
#include "core/CpuDirectProgram.h"
#include "hal/CpuDirectMmio.h"

class CpuDirectCoherence;

#ifdef NEON_FX1_FPGA
// Optional trace hook for CDP_TRACE (default weak no-op provided in CpuDirectExecutor.cpp).
extern "C" void cd_graph_trace(uint32_t slot, uint32_t addr, uint32_t len);
#endif

class CpuDirectExecutor {
public:
  struct Bases {
    uint32_t sp[7];
  };

  // Optional whole-graph callback invoked at every CDP_BASES step boundary (after applying the
  // stream's base mask and kind, before executing the step's records). Enables zero-mutation
  // dynamic input/output-ring redirection, ISP keep-alive pumping, and per-kind cycle profiling.
  struct GraphHooks {
    void (*on_step)(void *user, uint32_t step_idx, uint8_t kind, uint8_t base_mask, Bases *b);
    void *user;
    void (*on_dfc_busy)(void *user, uint32_t step_idx) = nullptr;
    void (*on_poll)(void *user) = nullptr;
  };

  void boot();
#ifdef NEON_FX1_FPGA
  // Validates platform_id, GEMM_FUSED enable structure, and DFC record ordering once (e.g. at
  // model verify) so repeated inferences on an immutable CRC-verified package can skip rescanning.
  int validateProgram(const NeonCdProgramInstr &ins, const uint32_t *prog) const;
#endif
  int run(const NeonCdProgramInstr &ins, const uint32_t *prog, const Bases &b,
          CpuDirectCoherence *coh, bool skip_structure_check = false,
          const GraphHooks *hooks = nullptr);

  bool opgen() const { return opgen_; }
  bool bootOk() const { return boot_ok_; }
  void resetLutCache() { lut_hash_ = 0; lut_pending_ = false; }
#ifdef NEON_FX1_FPGA
  enum UpsampleMode : uint8_t {
    UPSAMPLE_STREAM = 0u, // Q6 default: INT8 streaming TDMA_OP[27:26] = 01 (W<=128) / 11 (W>128)
    UPSAMPLE_BRAM   = 1u, // Tier-1 DATA BRAM 2x expand + vertical COPY (falls back to SRAM/SPLIT)
    UPSAMPLE_SRAM   = 2u, // Tier-2 on-chip SRAM_A -> SRAM_B + vertical COPY (falls back to SPLIT)
    UPSAMPLE_SPLIT  = 3u, // Q5/Q6 opt-out: split-row TDMA_OP[27:26] = 00
  };
  void setUpsampleMode(UpsampleMode mode) { upsample_mode_ = mode; }
  UpsampleMode upsampleMode() const { return upsample_mode_; }
  void resetHwShadow() {
    sauria_shadow_valid_ = false;
    tdma_shadow_valid_ = false;
    gvu_shadow_mask_ = 0u;
    sramc_cache_[0].valid = false;
    sramc_cache_[1].valid = false;
    sramc_mru_ = 0u;
    for (auto &bank : sbank_cache_) for (auto &slot : bank) slot.valid = false;
  }
  void setBramBuffers(uint32_t *prog_win, uint32_t prog_win_words,
                      uint8_t *work_buf, uint32_t work_buf_bytes) {
    bram_prog_win_ = prog_win;
    bram_prog_words_ = prog_win ? prog_win_words : 0u;
    bram_work_ = work_buf;
    bram_work_bytes_ = work_buf ? work_buf_bytes : 0u;
    sramc_cache_[0].valid = false;
    sramc_cache_[1].valid = false;
    sramc_mru_ = 0u;
  }
  void setTdmaShadowEnabled(bool en) {
    tdma_shadow_enabled_ = en;
    tdma_shadow_valid_ = false;
  }
  bool bramEnabled() const {
    return (bram_prog_win_ != nullptr && bram_prog_words_ >= 256u) ||
           (bram_work_ != nullptr && bram_work_bytes_ >= 81920u);
  }
  bool tdmaShadowEnabled() const { return tdma_shadow_enabled_; }
  uint32_t bramSramcHits() const { return bram_sramc_hits_; }
  uint32_t bramProgRefills() const { return bram_prog_refills_; }
  void setDfcWords(uint32_t n) { dfc_words_ = n; }
  // Q7 long GVU-bank read self-test: returns VP1902_GVU_BANK_HALF (32768) when 16 rounds of single DMAs
  // from VBANK2 to BRAM (and to DDR when ddr != 0) are bit-exact, else CD_GVU_BANK_READ_MAX (64).
  // Needs an idle GVU and 32 KiB of free BRAM at scratch (and 16 KiB of free DDR at ddr if ddr != 0).
  uint32_t gvuLongReadSelfTest(uint32_t scratch, uint32_t ddr);
#endif
  uint32_t starts() const { return static_cast<uint32_t>(stats_.starts); }
  const CdMmioStats &stats() const { return stats_; }
  CdMmioStats *statsPtr() { return &stats_; }

private:
  uint32_t res(uint8_t space, uint32_t off, const Bases &b) const {
    return (space == CDP_SPACE_LOCAL) ? off : (b.sp[space] + off);
  }
  int sauriaStart(const uint32_t *words, uint32_t keep_mask);
  int sauriaWait();
  int pad2d(uint8_t src_sp, uint8_t dst_sp, uint8_t fill, const uint32_t *a,
            const Bases &b, const uint32_t *next_rec, bool *consumed_next,
            CpuDirectCoherence *coh);
  int copy3(uint8_t src_sp, uint8_t dst_sp, const uint32_t *a, const Bases &b, CpuDirectCoherence *coh);
  int upsample(uint8_t src_sp, uint8_t dst_sp, uint8_t scale, const uint32_t *a,
               const Bases &b, CpuDirectCoherence *coh);
  int opgenDesc(uint32_t op, uint32_t raddr, uint32_t waddr,
                uint32_t n0, uint32_t n1, uint32_t n2, uint32_t row,
                int32_t rs0, int32_t ws0, int32_t rs1, int32_t ws1,
                int32_t rs2, int32_t ws2, uint32_t padl, uint32_t padr,
                uint32_t full, uint32_t pt, uint32_t pb, uint8_t fill,
                uint32_t grp = 0u, uint32_t rep0 = 0u, uint32_t rep1 = 0u);
  int cdHostKernel(uint8_t kind, const uint32_t *a, const Bases &b, CpuDirectCoherence *coh);
#ifdef NEON_FX1_FPGA
  void gvuWr32(uint32_t off, uint32_t val);
  int gvuBankRead(uint32_t src, uint32_t dst, uint32_t n);
  int upsampleStream(uint32_t src, uint32_t dst, uint32_t C, uint32_t H, uint32_t W, uint32_t rx, uint32_t ry);
  int dfcLoad(uint32_t n_relocs, uint32_t n, uint32_t mode, const uint32_t *a, const Bases &b);
  int dfcStart();
  int dfcWait(const GraphHooks *hooks = nullptr);
#endif

  bool opgen_ = false;
  bool boot_ok_ = true;
  bool lut_pending_ = false;
  bool gvu_active_ = false;
  uint32_t final_in_enable_ = 0;
  uint64_t lut_hash_ = 0;
#ifdef NEON_FX1_FPGA
  uint8_t sbank_sel_ = 0u;
  uint32_t dfc_words_ = 0u;
  uint32_t dfc_rd_[4]{};    // DFC words that set a GVU-bank read length: opcode, V2_BTT, GVU 0x0C, OPGEN ROW_BYTES
  bool dfc_running_ = false;
  bool sauria_shadow_valid_ = false;
  uint32_t sauria_shadow_[29]{};
  bool tdma_shadow_enabled_ = false;
  bool tdma_shadow_valid_ = false;
  uint32_t tdma_shadow_[16]{};
  uint32_t gvu_shadow_mask_ = 0u;
  uint32_t gvu_shadow_[17]{};
  uint32_t *bram_prog_win_ = nullptr;
  uint32_t bram_prog_words_ = 0u;
  uint8_t *bram_work_ = nullptr;
  uint32_t bram_work_bytes_ = 0u;
  struct SbankSlot { uint32_t src, dst, len; bool valid; };
  SbankSlot sbank_cache_[2][2]{};
  struct SramcSlot { uint32_t src, len; bool valid; };
  SramcSlot sramc_cache_[2]{};
  uint8_t sramc_mru_ = 0u;
  uint32_t bram_sramc_hits_ = 0u;
  uint32_t bram_prog_refills_ = 0u;
#if !defined(NEON_FPGA_NO_UPSAMPLE_STREAM)
  UpsampleMode upsample_mode_ = UPSAMPLE_STREAM;
#else
  UpsampleMode upsample_mode_ = UPSAMPLE_BRAM;
#endif
#endif
  CdMmioStats stats_{};
};
