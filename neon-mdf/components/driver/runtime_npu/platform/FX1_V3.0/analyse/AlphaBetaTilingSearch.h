#pragma once

// ============================================================
// NEON STUDIO TOOLKIT — Alpha / Beta Tiling Search (FX1)
// Optimizes L2 Macro Tiling (Alpha) and L1 Tiling (Beta)
// ============================================================

#include "FX1FVPAnalyser.h"
#include "FX1FVPMemModel.h"
#include "FX1FVPPerfModel.h"
#include "analyse/StaticAnalyzer.h"
#include <utility>
#include <vector>

struct TileCostSample {
    float cyc_raw;
    float bw_raw;
    MacroTileConfig l2_config;
    L1TileConfig    l1_config;
};

struct AlphaBetaResult {
    std::pair<int64_t, int64_t> cyc_bw_alpha; // (CYC_alpha, BW_alpha)
    std::pair<int64_t, int64_t> cyc_bw_beta;  // (CYC_beta, BW_beta)
    MacroTileConfig chosenL2;
    L1TileConfig    chosenL1;
};

class AlphaBetaTilingSearch {
public:
    AlphaBetaResult search(const OpShape& shape,
                           float alpha,
                           float beta,
                           const StaticAnalyzer& roofline,
                           FX1FVPMemModel& memModel,
                           FX1FVPAnalyser& analyser) const;

private:
    TileCostSample searchL2(const OpShape& shape,
                            float alpha,
                            const StaticAnalyzer& roofline,
                            FX1FVPMemModel& memModel) const;

    TileCostSample searchL1(const OpShape& shape,
                            const MacroTileConfig& macro,
                            float beta,
                            const StaticAnalyzer& roofline,
                            FX1FVPMemModel& memModel) const;

    static float normalize(float val, float minVal, float maxVal) {
        if (std::abs(maxVal - minVal) < 1e-6f) return 0.0f;
        return (val - minVal) / (maxVal - minVal);
    }
};
