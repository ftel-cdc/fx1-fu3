#pragma once

// ============================================================
// NEON STUDIO TOOLKIT — VP_FX1_V2.0 Memory Model (historical FX1FVP* names)
// ============================================================

#include "FX1FVPPerfModel.h"
#include "analyse/MemBWAnalyzer.h"

struct MacroTileConfig {
    int n_tiles = 1;
    int h_tiles = 1;
    int w_tiles = 1;
    int tile_h = 0;
    int tile_w = 0;
    size_t sram_bytes = 0;
};

struct L1TileConfig {
    int h_tiles = 1;
    int w_tiles = 1;
    int d_tiles = 1;
    int total_l1_tiles = 1;
    size_t l1_sram_bytes = 0;
};

struct FX1SRAMAccessPattern {
    int     stride_bytes;
    int     num_parallel_reads;
    float   conflict_rate;
};

static inline float fx1_sram_conflict_rate(int stride_bytes) {
    if (stride_bytes % FX1FVP::SRAM_BANKS == 0) return 0.8f;
    if (stride_bytes % 2 == 1) return 0.02f;
    return 0.15f;
}

struct FX1DMATransfer {
    size_t  num_bytes;
    bool    is_read;

    float latencyMs() const {
        int num_bursts = (int)((num_bytes + FX1FVP::DMA_BURST_BYTES - 1) / FX1FVP::DMA_BURST_BYTES);
        float transfer_ns = (num_bytes / (FX1FVP::DRAM_BW_GBPS * 1e9f / 8.0f)) * 1e9f;
        float overhead_ns = FX1FVP::DMA_OVERHEAD_CYCLES * FX1FVP::CLOCK_PERIOD_NS + num_bursts * 0.5f;
        return (transfer_ns + overhead_ns) / 1e6f;
    }
};

struct FX1WeightReuseModel {
    static float conv2dReuseFactor(int output_h, int output_w) {
        return (float)(output_h * output_w);
    }
    static float depthwiseReuseFactory(int output_h, int output_w) {
        return (float)(output_h * output_w) * 0.25f;
    }
    static float fcReuseFactory() { return 1.0f; }
};

class FX1FVPMemModel {
public:
    float effectiveDRAMBandwidthGbps(const OpShape& shape) const;
    size_t sramUtilizationBytes(const OpShape& shape) const;
    int optimalTileRows(const OpShape& shape) const;
    size_t dramReadBytes(const OpShape& shape) const;
    size_t dramWriteBytes(const OpShape& shape) const;
    float bankingConflictPct(const OpShape& shape) const;
    bool supportsDoubleBuffer(const OpShape& shape) const;

    size_t haloOverheadBytes(const MacroTileConfig& macro, const OpShape& shape) const {
        if (macro.h_tiles <= 1 || shape.kernel_h <= 1) return 0;
        uint32_t halo_rows = shape.kernel_h - 1;
        size_t bytes_per_in_row = (size_t)shape.input_w * shape.input_c;
        return (size_t)(macro.h_tiles - 1) * halo_rows * bytes_per_in_row;
    }

    float doubleBufferedLatencyMs(float compute_ms, float dma_ms) const {
        return supportsDoubleBuffer(OpShape{}) ? std::max(compute_ms, dma_ms) : compute_ms + dma_ms;
    }

private:
    static constexpr size_t SRAM_TOTAL_BYTES  = FX1FVP::SRAM_SIZE_BYTES; // 560 KiB (SAURIA V4.5)
    static constexpr size_t SRAM_USABLE_BYTES = (size_t)(SRAM_TOTAL_BYTES * 0.9f);
};
