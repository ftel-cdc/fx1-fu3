#ifndef VP1902_GRAPH_RUNNER_H
#define VP1902_GRAPH_RUNNER_H

#include <stdbool.h>
#include <stdint.h>
#include "Vp1902ModelPkg.h"
#include "Vp1902Preprocess.h"

#ifdef FX1_VP1902
#include "CpuDirectExecutor.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t model_base;     /* BLOB mirror:     0xDC000000 (48 MiB) */
    uint32_t model_size;
    uint32_t arena_base;     /* ARENA mirror:    0xDF000000 (16 MiB) */
    uint32_t arena_size;
    uint32_t npu_work_base;  /* NPU_WORK mirror: 0xD8000000 (64 MiB: STAGE + ROWSTK + PP/scratch) */
    uint32_t npu_work_size;
    uint32_t out_base;       /* OUT_REGION:      0xD2000000 (32 MiB: 4 x 8 MiB FIFO ring) */
    uint32_t out_size;
} Vp1902MemoryRegions;

void vp1902_default_memory_regions(Vp1902MemoryRegions *regions);

typedef struct {
    uint32_t pkg_base;
    uint32_t pkg_bytes;
    uint32_t prog_offset;
    uint32_t prog_bytes;
    uint32_t const_offset;
    uint32_t const_bytes;
    uint32_t arena_base;
    uint32_t arena_bytes;
    uint32_t stage_base;
    uint32_t stage_bytes;
    uint32_t rowstk_base;
    uint32_t rowstk_bytes;
    uint32_t pp_out_base;
    uint32_t pp_out_bytes;
    uint32_t gvu_lut_scratch_base; /* 64-B aligned 256-B scratch in NPU_WORK for GVU LUT_DIRECT XOR */
    uint32_t num_outputs;
    uint32_t output_bases[VP1902_PKG_MAX_OUTPUTS];
    uint32_t output_bytes[VP1902_PKG_MAX_OUTPUTS];
    uint32_t reg_output_idx; /* output index matching [1, 64, 8400] = 537,600 B */
    uint32_t cls_output_idx; /* output index matching [1,  2, 8400] =  16,800 B */
    uint32_t bbox_ring_base;
    uint32_t workspace_end;
    uint32_t input_bytes;
    uint32_t input_encoding;
    uint32_t dfc_words;
    uint32_t num_steps;
    uint32_t num_frags;
    uint32_t num_overrides;
    uint32_t flags;
    uint32_t packed_model_base;
    uint32_t packed_arena_base;
    uint32_t packed_stage_base;
    uint32_t packed_rowstk_base;
    uint32_t payload_crc32;
    uint32_t source_model_crc32;
    bool     programs_validated;
    bool     valid;
} Vp1902WorkspacePlan;

#define VP1902_MAX_STEP_LOG 128u

typedef struct {
    uint32_t total_cycles;
    uint32_t conv_cycles;
    uint32_t add_cycles;
    uint32_t pool_cycles;
    uint32_t copy_cycles;
    uint32_t upsample_cycles;
    uint32_t lut_direct_cycles;
    uint32_t fnv_cycles;
    uint32_t slowest_step_idx;
    uint32_t slowest_step_cycles;
    uint32_t steps_run;
    uint32_t npu_starts;
    uint32_t dma_cmds;
    uint32_t opgen_cmds;
    uint32_t bram_sramc_hits;
    uint32_t bram_prog_refills;
    int      last_rc;
    uint32_t output_fnv1a[VP1902_PKG_MAX_OUTPUTS];
    uint32_t step_cycles[VP1902_MAX_STEP_LOG]; /* cycles per CDP_BASES step (100 MHz) */
    uint8_t  step_kind[VP1902_MAX_STEP_LOG];
} Vp1902RunStats;

/* Host-only simulation callback invoked once per CDP_BASES step with post-override spaces[7]. */
typedef int (*vp1902_step_mock_fn)(void *user,
                                   uint32_t step_idx,
                                   uint8_t kind,
                                   const uint32_t spaces[7]);

uint32_t vp1902_fnv1a32(const void *data, uint32_t bytes);
uint32_t vp1902_crc32(uint32_t init_crc, const void *data, uint32_t bytes);

#ifdef __cplusplus
}

class Vp1902GraphRunner {
public:
    void reset();

    /* Hardware NPU probe + bitstream detection (509ede1/21666f4 = 113 DFC shadow words). */
    bool initNpu();
    void resetLutCache();
    void resetHwShadow();
    void setBramBuffers(uint32_t *prog_win, uint32_t prog_win_words,
                        uint8_t *work_buf, uint32_t work_buf_bytes);
    void setTdmaShadowEnabled(bool enable);
#ifdef FX1_VP1902
    void setUpsampleMode(CpuDirectExecutor::UpsampleMode mode);
    CpuDirectExecutor::UpsampleMode upsampleMode() const;
    int runUpsampleTest(uint32_t src_addr, uint32_t dst_addr,
                        uint32_t C, uint32_t H, uint32_t W, uint32_t scale,
                        CpuDirectExecutor::UpsampleMode mode, uint32_t *out_cycles);
    /* Q7 boot self-test: verifies 16 KiB + 4,112 B single-DMA VBANK2 reads -> BRAM & DDR,
     * raising g_cd_gvu_read_max to VP1902_GVU_BANK_HALF (32768) only on 16/16 bit-exact PASS. */
    uint32_t runGvuLongReadSelfTest(uint32_t bram_scratch, uint32_t ddr_scratch);
#endif
    uint32_t gvuReadCap() const;
    bool gvuLongReadVerified() const { return gvuReadCap() > 64u; }
    bool bramAccelEnabled() const;
    bool tdmaShadowEnabled() const;
    bool npuReady() const { return npu_ready_; }
    bool opgenReady() const { return opgen_ready_; }
    uint32_t bitstreamId() const { return bitstream_id_; }
    uint32_t dfcWords() const { return dfc_words_; }

    void setComputeFnv(bool enable) { compute_fnv_ = enable; }
    bool computeFnv() const { return compute_fnv_; }

#ifndef FX1_VP1902
    /* Host-only simulation hook: map a virtual PL DDR4 bus window to host memory + step mock. */
    void setHostMemory(uint8_t *mem_base, uint32_t bus_base, uint32_t bus_size,
                       vp1902_step_mock_fn mock_step, void *mock_user,
                       uint32_t simulated_dfc_words = 113u);
#endif

    /* Validates MDP2 header + IEEE CRC32 at regions.model_base, runs one-time hardware
     * stream validation (cdCheckStructure + cdCheckDfc), and plans VP_MIRROR workspaces. */
    int validateAndPlan(const Vp1902MemoryRegions &regions);
    /* The same, and copies the program stream to program_copy (CPU memory) if it fits: the interpreter then reads it
     * there instead of uncached DDR. The copy belongs to the runner until the next reset()/validateAndPlan(). */
    int validateAndPlan(const Vp1902MemoryRegions &regions, uint32_t *program_copy, uint32_t program_copy_words);

    const Vp1902WorkspacePlan &plan() const { return plan_; }

    /* Executes the validated MDP2 whole-graph stream in a single CpuDirectExecutor::run() call,
     * redirecting step 0 input to input_nchw_bus_addr and final reg/cls outputs directly to
     * output_bases_override[] (4-slot FIFO ring NPU_WRITING slot) without mutating MODEL DDR. */
    int runToOutputs(uint32_t input_nchw_bus_addr,
                     const uint32_t *output_bases_override,
                     vp1902_service_fn service_cb,
                     void *service_user,
                     Vp1902RunStats *stats);

    int run(uint32_t input_nchw_bus_addr,
            vp1902_service_fn service_cb,
            void *service_user,
            Vp1902RunStats *stats) {
        return runToOutputs(input_nchw_bus_addr, nullptr, service_cb, service_user, stats);
    }

private:
    uint8_t *busToPtr(uint32_t bus_addr) const;
    const uint8_t *busToConstPtr(uint32_t bus_addr) const;

#ifdef FX1_VP1902
    CpuDirectExecutor npu_;
#else
    uint8_t *host_mem_ = nullptr;
    uint32_t host_bus_base_ = 0u;
    uint32_t host_bus_size_ = 0u;
    vp1902_step_mock_fn mock_step_ = nullptr;
    void *mock_user_ = nullptr;
#endif
    Vp1902WorkspacePlan plan_{};
    const uint32_t *program_copy_ = nullptr;
    uint32_t bitstream_id_ = 0u;
    uint32_t dfc_words_ = 0u;
    bool npu_ready_ = false;
    bool opgen_ready_ = false;
    bool compute_fnv_ = false;
};
#endif

#endif /* VP1902_GRAPH_RUNNER_H */
