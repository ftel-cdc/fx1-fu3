#include "AlphaBetaTilingSearch.h"
#include <algorithm>
#include <cmath>
#include <limits>

TileCostSample AlphaBetaTilingSearch::searchL2(const OpShape& shape,
                                                float alpha,
                                                const StaticAnalyzer& roofline,
                                                FX1FVPMemModel& memModel) const {
    FX1FVPPerfModel perfModel;
    uint32_t out_h = shape.input_h;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (out_h == 0) out_h = 1;

    std::vector<TileCostSample> candidates;
    float minCyc = std::numeric_limits<float>::max();
    float maxCyc = 0.0f;
    float minBw  = std::numeric_limits<float>::max();
    float maxBw  = 0.0f;

    std::vector<int> h_tile_options;
    for (int h_t = 1; h_t <= (int)out_h; ++h_t) {
        if (out_h % h_t == 0 || h_t == 1 || h_t == (int)out_h || h_t == 12 || h_t == 6 || h_t == 4) {
            h_tile_options.push_back(h_t);
        }
    }

    for (int h_tiles : h_tile_options) {
        MacroTileConfig macro;
        macro.h_tiles = h_tiles;
        macro.w_tiles = 1;
        macro.n_tiles = h_tiles;
        macro.tile_h = (int)std::ceil((double)out_h / h_tiles);
        macro.tile_w = (int)shape.input_w;

        OpShape cand_shape = shape;
        cand_shape.input_h = macro.tile_h * (shape.stride_h > 0 ? shape.stride_h : 1);

        float cyc_raw = (float)perfModel.estimateCycles(cand_shape) * h_tiles;
        float base_bw = (float)(memModel.dramReadBytes(shape) + memModel.dramWriteBytes(shape));
        float halo_bw = (float)memModel.haloOverheadBytes(macro, shape);
        float bw_raw  = base_bw + halo_bw;

        if (cyc_raw < minCyc) minCyc = cyc_raw;
        if (cyc_raw > maxCyc) maxCyc = cyc_raw;
        if (bw_raw < minBw)   minBw = bw_raw;
        if (bw_raw > maxBw)   maxBw = bw_raw;

        candidates.push_back({ cyc_raw, bw_raw, macro, L1TileConfig{} });
    }

    if (candidates.empty()) {
        MacroTileConfig defaultMacro{ 1, 1, 1, (int)out_h, (int)shape.input_w, 0 };
        return { 0.0f, 0.0f, defaultMacro, L1TileConfig{} };
    }

    float bestCost = std::numeric_limits<float>::max();
    TileCostSample bestSample = candidates[0];

    for (const auto& cand : candidates) {
        float cyc_norm = normalize(cand.cyc_raw, minCyc, maxCyc);
        float bw_norm  = normalize(cand.bw_raw, minBw, maxBw);

        float cost = alpha * cyc_norm + (1.0f - alpha) * bw_norm;
        if (cost < bestCost) {
            bestCost = cost;
            bestSample = cand;
        }
    }

    return bestSample;
}

TileCostSample AlphaBetaTilingSearch::searchL1(const OpShape& shape,
                                                const MacroTileConfig& macro,
                                                float beta,
                                                const StaticAnalyzer& roofline,
                                                FX1FVPMemModel& memModel) const {
    FX1FVPPerfModel perfModel;
    std::vector<TileCostSample> candidates;

    float minCyc = std::numeric_limits<float>::max();
    float maxCyc = 0.0f;
    float minBw  = std::numeric_limits<float>::max();
    float maxBw  = 0.0f;

    std::vector<std::tuple<int, int, int>> l1_options = {
        {1, 1, 1},
        {2, 1, 1},
        {5, 5, 1},
        {6, 1, 1},
        {1, 3, 2},
        {4, 4, 1}
    };

    for (const auto& opt : l1_options) {
        int ht = std::get<0>(opt);
        int wt = std::get<1>(opt);
        int dt = std::get<2>(opt);
        int total_l1 = ht * wt * dt;

        L1TileConfig l1;
        l1.h_tiles = ht;
        l1.w_tiles = wt;
        l1.d_tiles = dt;
        l1.total_l1_tiles = total_l1;

        float base_cyc = (float)perfModel.estimateCycles(shape);
        float pipeline_reload = (float)perfModel.pipelineReloadCycles(total_l1);
        float cyc_raw = base_cyc + pipeline_reload;

        size_t l2_sram = memModel.sramUtilizationBytes(shape);
        float bw_raw = (float)(l2_sram * total_l1);

        if (cyc_raw < minCyc) minCyc = cyc_raw;
        if (cyc_raw > maxCyc) maxCyc = cyc_raw;
        if (bw_raw < minBw)   minBw = bw_raw;
        if (bw_raw > maxBw)   maxBw = bw_raw;

        candidates.push_back({ cyc_raw, bw_raw, macro, l1 });
    }

    float bestCost = std::numeric_limits<float>::max();
    TileCostSample bestSample = candidates[0];

    for (const auto& cand : candidates) {
        float cyc_norm = normalize(cand.cyc_raw, minCyc, maxCyc);
        float bw_norm  = normalize(cand.bw_raw, minBw, maxBw);

        float cost = beta * cyc_norm + (1.0f - beta) * bw_norm;
        if (cost < bestCost) {
            bestCost = cost;
            bestSample = cand;
        }
    }

    return bestSample;
}

AlphaBetaResult AlphaBetaTilingSearch::search(const OpShape& shape,
                                               float alpha,
                                               float beta,
                                               const StaticAnalyzer& roofline,
                                               FX1FVPMemModel& memModel,
                                               FX1FVPAnalyser& analyser) const {
    TileCostSample l2Sample = searchL2(shape, alpha, roofline, memModel);
    TileCostSample l1Sample = searchL1(shape, l2Sample.l2_config, beta, roofline, memModel);

    FX1LayerRecord record = analyser.analyseOp(shape);

    int64_t cyc_alpha = (int64_t)l2Sample.cyc_raw;
    int64_t bw_alpha  = (int64_t)l2Sample.bw_raw;
    int64_t cyc_beta  = (int64_t)l1Sample.cyc_raw;
    int64_t bw_beta   = (int64_t)l1Sample.bw_raw;

    return {
        { cyc_alpha, bw_alpha },
        { cyc_beta,  bw_beta },
        l2Sample.l2_config,
        l1Sample.l1_config
    };
}
