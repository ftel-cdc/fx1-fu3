#pragma once
// ============================================================
// NEON STUDIO TOOLKIT — VP_FX1_V2.0 Performance Model (historical FX1FVP* names)
// Architecture: SAURIA V4.5 (800 MHz / 32x32 SA / 560 KiB SRAM / 1.6384 TOPS)
// ============================================================

#include "core/NPU_ISA.h"
#include "analyse/StaticAnalyzer.h"
#include <cmath>

namespace FX1FVP {

static constexpr float    CLOCK_MHZ           = 800.0f;   // 800 MHz (SAURIA V4.5)
static constexpr float    CLOCK_PERIOD_NS      = 1.25f;    // 1 / 800MHz
static constexpr int      PIPELINE_DEPTH       = 8;       // cycles to fill/drain pipeline
static constexpr int      MAC_ARRAY_WIDTH      = 32;      // 32 MACs per row (SA 32×32 = 1024 MACs/cycle)
static constexpr int      NUM_CORES            = 1;       // 1 compute core
static constexpr float    PEAK_TOPS            = 1.6384f; // 1.6384 TOPS (INT8)

static constexpr int      SRAM_BANKS           = 4;       // 4 banks
static constexpr int      SRAM_BANK_WIDTH_BYTES = 32;     // 32-byte bus per bank
static constexpr float    SRAM_LATENCY_CYCLES  = 2.0f;
static constexpr float    SRAM_BW_GBPS         = 32.0f;
static constexpr size_t   SRAM_SIZE_BYTES      = 573440u; // 560 KiB (Buffer A: 158KB, B: 162KB, C: 192KB, Scratch: 48KB)

static constexpr float    DRAM_BW_GBPS         = 2.0f;    // 2.0 GB/s
static constexpr float    DRAM_LATENCY_NS       = 40.0f;

static constexpr int      DMA_CHANNELS         = 1;
static constexpr int      DMA_BURST_BYTES       = 64;
static constexpr float    DMA_OVERHEAD_CYCLES   = 4.0f;

inline bool supportsOp(NeonOpcode op) {
    switch (op) {
    case NeonOpcode::CONV2D:
    case NeonOpcode::FC:
    case NeonOpcode::MAXPOOL:
    case NeonOpcode::ADD:
    case NeonOpcode::MUL:
        return true;
    default:
        return false;
    }
}

} // namespace FX1FVP

struct FX1OpThroughput {
    NeonOpcode  opcode;
    float       cycles_per_mac;
    float       pipeline_penalty;
    bool        sram_resident;
};

// Throughput table for SAURIA V4.5 native hardware ops only.
// Non-supported ops (DEPTHWISE_CONV, RELU, RELU6, SOFTMAX, BATCHNORM, AVGPOOL)
// execute on the RISC-V core via runtime/opfallbacks/ rather than the 32x32 SA.
static const FX1OpThroughput kFX1ThroughputTable[] = {
    { NeonOpcode::CONV2D,         1.0f,   0.05f,  false },
    { NeonOpcode::FC,             1.0f,   0.08f,  false },
    { NeonOpcode::MAXPOOL,        0.5f,   0.02f,  true  },
    { NeonOpcode::ADD,            0.1f,   0.00f,  true  },
    { NeonOpcode::MUL,            0.1f,   0.00f,  true  },
};

class FX1FVPPerfModel {
public:
    int64_t msToCycles(float ms) const {
        return (int64_t)std::ceil((ms / 1000.0f) * (FX1FVP::CLOCK_MHZ * 1e6f));
    }

    int64_t estimateCycles(const OpShape& shape) const;
    float estimateLatencyMs(const OpShape& shape) const;
    float estimateThroughputGops(const OpShape& shape) const;
    bool fitsInSRAM(const OpShape& shape) const;
    int numDMATransfers(const OpShape& shape) const;
    float dmaTimeMs(const OpShape& shape) const;

    float pipelineOverheadMs() const {
        return (FX1FVP::PIPELINE_DEPTH * FX1FVP::CLOCK_PERIOD_NS) / 1e6f;
    }

    int64_t pipelineReloadCycles(int num_l1_tiles) const {
        return (int64_t)FX1FVP::PIPELINE_DEPTH * num_l1_tiles;
    }

    int64_t convMacs(const OpShape& shape) const;
    int64_t fcMacs(const OpShape& shape) const;
    int64_t computeTotalMacs(const OpShape& shape) const;

    const FX1OpThroughput* lookupThroughput(NeonOpcode op) const;
};
