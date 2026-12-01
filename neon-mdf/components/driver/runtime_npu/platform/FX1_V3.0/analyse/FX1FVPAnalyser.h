#pragma once

// ============================================================
// NEON STUDIO TOOLKIT — VP_FX1_V2.0 Analyser (historical FX1FVP* names)
// Architecture: SAURIA V4.5 (800 MHz / 32x32 SA / 560 KiB SRAM / 1.6384 TOPS)
// ============================================================

#include "FX1FVPPerfModel.h"
#include "FX1FVPMemModel.h"
#include "analyse/PerfReport.h"
#include "analyse/StaticAnalyzer.h"

#include <algorithm>
#include <cstdio>
#include <vector>
#include <string>

struct FX1LayerRecord : public LayerPerfRecord {
    float   compute_ms;
    float   dma_ms;
    float   pipeline_overhead_ms;
    float   banking_conflict_ms;

    size_t  sram_usage_bytes;
    size_t  dram_read_bytes;
    size_t  dram_write_bytes;
    float   weight_reuse_factor;

    int     num_dma_transfers;
    int     tile_rows;
    bool    double_buffered;

    float   compute_efficiency_pct;
    float   dram_util_pct;

    // Alpha / Beta Trade-off Cost fields
    int64_t l2_cycles = 0;
    int64_t l2_bytes  = 0;
    int64_t l1_cycles = 0;
    int64_t l1_bytes  = 0;

    MacroTileConfig chosenL2;
    L1TileConfig    chosenL1;

    std::string formatAlphaBetaCost() const {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[ (%ld, %ld), (%ld, %ld) ]",
                      (long)l2_cycles, (long)l2_bytes, (long)l1_cycles, (long)l1_bytes);
        return std::string(buf);
    }
};

class FX1FVPAnalyser {
public:
    FX1FVPAnalyser() = default;

    ModelPerfReport analyse(const std::vector<OpShape>& shapes,
                            const std::string&           model_name = "") const;

    FX1LayerRecord  analyseOp(const OpShape& shape) const;

    FX1LayerRecord  analyseOp(const OpShape& shape,
                              const MacroTileConfig& l2_config,
                              const L1TileConfig& l1_config) const;

    struct RooflineComparison {
        std::string op_name;
        float       roofline_ms;
        float       fx1_estimate_ms;
        float       overhead_ratio;
    };

    std::vector<RooflineComparison>
    compareWithRoofline(const std::vector<OpShape>& shapes) const;

    void printDetailedReport(const ModelPerfReport& report) const;
    void printMemoryBreakdown(const std::vector<FX1LayerRecord>& records) const;
    void printRooflineComparison(const std::vector<RooflineComparison>& cmp) const;

private:
    FX1FVPPerfModel perf_model_;
    FX1FVPMemModel  mem_model_;

    LayerPerfRecord toBaseRecord(const FX1LayerRecord& r) const;
};
