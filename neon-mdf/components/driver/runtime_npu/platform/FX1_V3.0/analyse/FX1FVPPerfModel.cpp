#include "FX1FVPPerfModel.h"
#include "FX1FVPMemModel.h"
#include <algorithm>
#include <cmath>

const FX1OpThroughput* FX1FVPPerfModel::lookupThroughput(NeonOpcode op) const {
    size_t table_size = sizeof(kFX1ThroughputTable) / sizeof(kFX1ThroughputTable[0]);
    for (size_t i = 0; i < table_size; ++i) {
        if (kFX1ThroughputTable[i].opcode == op) {
            return &kFX1ThroughputTable[i];
        }
    }
    return nullptr;
}

int64_t FX1FVPPerfModel::convMacs(const OpShape& shape) const {
    uint32_t batch = std::max<uint32_t>(1, shape.input_n);
    uint32_t out_h = shape.input_h;
    uint32_t out_w = shape.input_w;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (shape.stride_w > 0 && shape.kernel_w > 0) {
        out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    }
    return (int64_t)batch * out_h * out_w * shape.channels_out * shape.kernel_h * shape.kernel_w * shape.input_c;
}

int64_t FX1FVPPerfModel::fcMacs(const OpShape& shape) const {
    uint32_t batch = std::max<uint32_t>(1, shape.input_n);
    return (int64_t)batch * shape.input_size * shape.output_size;
}

int64_t FX1FVPPerfModel::computeTotalMacs(const OpShape& shape) const {
    switch (shape.opcode) {
    case NeonOpcode::CONV2D:
        return convMacs(shape);
    case NeonOpcode::FC:
        return fcMacs(shape);
    case NeonOpcode::MAXPOOL: {
        uint32_t batch = std::max<uint32_t>(1, shape.input_n);
        uint32_t out_h = shape.stride_h > 0 ? (shape.input_h / shape.stride_h) : shape.input_h;
        uint32_t out_w = shape.stride_w > 0 ? (shape.input_w / shape.stride_w) : shape.input_w;
        return (int64_t)batch * out_h * out_w * shape.input_c * shape.kernel_h * shape.kernel_w;
    }
    case NeonOpcode::ADD:
    case NeonOpcode::MUL:
        return (int64_t)shape.element_count > 0 ? shape.element_count : ((int64_t)std::max<uint32_t>(1, shape.input_n) * shape.input_h * shape.input_w * shape.input_c);
    default:
        // Ops not supported on NPU hardware (e.g. DEPTHWISE_CONV, RELU, RELU6,
        // SOFTMAX, BATCHNORM, AVGPOOL) execute via CPU/RISC-V fallback.
        return 0;
    }
}

int64_t FX1FVPPerfModel::estimateCycles(const OpShape& shape) const {
    if (!FX1FVP::supportsOp(shape.opcode)) {
        return 0; // Not supported on NPU hardware
    }
    int64_t total_macs = computeTotalMacs(shape);
    const FX1OpThroughput* tp = lookupThroughput(shape.opcode);
    if (!tp) return 0;

    double active_pes = (double)(FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::NUM_CORES);
    int64_t cycles_compute_total = (int64_t)std::ceil((total_macs / active_pes) * tp->cycles_per_mac * (1.0f + tp->pipeline_penalty));
    if (cycles_compute_total < 1 && total_macs > 0) cycles_compute_total = 1;

    FX1FVPMemModel mem_model;
    uint32_t out_h = shape.input_h;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (out_h == 0) out_h = 1;

    int tile_rows = mem_model.optimalTileRows(shape);
    int n_tiles = (int)std::ceil((double)out_h / tile_rows);
    if (n_tiles < 1) n_tiles = 1;

    int64_t cycles_pipeline_total = (int64_t)FX1FVP::PIPELINE_DEPTH * n_tiles;

    size_t access_bytes = mem_model.dramReadBytes(shape) + mem_model.dramWriteBytes(shape);
    int64_t cycles_banking = (int64_t)std::ceil((access_bytes / (double)(FX1FVP::SRAM_BANK_WIDTH_BYTES * FX1FVP::SRAM_BANKS)) * mem_model.bankingConflictPct(shape));

    size_t bytes_per_tile = access_bytes / n_tiles;
    FX1DMATransfer tile_dma{ bytes_per_tile, true };
    int64_t cycles_dma_tile = msToCycles(tile_dma.latencyMs());

    int64_t compute_tile = (int64_t)std::ceil((double)cycles_compute_total / n_tiles);
    int64_t total_cycles = 0;

    if (n_tiles == 1) {
        total_cycles = cycles_compute_total + cycles_dma_tile + cycles_pipeline_total + cycles_banking;
    } else if (mem_model.supportsDoubleBuffer(shape)) {
        int64_t overlapped_middle = 0;
        for (int i = 1; i < n_tiles; ++i) {
            overlapped_middle += std::max(compute_tile, cycles_dma_tile);
        }
        total_cycles = cycles_dma_tile + overlapped_middle + compute_tile + cycles_pipeline_total + cycles_banking;
    } else {
        total_cycles = n_tiles * (compute_tile + cycles_dma_tile) + cycles_pipeline_total + cycles_banking;
    }

    return total_cycles;
}

float FX1FVPPerfModel::estimateLatencyMs(const OpShape& shape) const {
    int64_t cycles = estimateCycles(shape);
    if (cycles <= 0) return 0.0f;
    float seconds = (float)cycles / (FX1FVP::CLOCK_MHZ * 1e6f);
    return seconds * 1000.0f;
}

float FX1FVPPerfModel::estimateThroughputGops(const OpShape& shape) const {
    float lat_ms = estimateLatencyMs(shape);
    if (lat_ms <= 0.0f) return 0.0f;
    int64_t macs = computeTotalMacs(shape);
    int64_t flops = macs * 2;
    return (flops / 1e9f) / (lat_ms / 1000.0f);
}

bool FX1FVPPerfModel::fitsInSRAM(const OpShape& shape) const {
    FX1FVPMemModel mem_model;
    return mem_model.sramUtilizationBytes(shape) <= (size_t)(FX1FVP::SRAM_SIZE_BYTES * 0.9f);
}

int FX1FVPPerfModel::numDMATransfers(const OpShape& shape) const {
    FX1FVPMemModel mem_model;
    uint32_t out_h = shape.input_h;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (out_h == 0) out_h = 1;

    int tile_rows = mem_model.optimalTileRows(shape);
    int n_tiles = (int)std::ceil((double)out_h / tile_rows);
    return n_tiles * 2;
}

float FX1FVPPerfModel::dmaTimeMs(const OpShape& shape) const {
    FX1FVPMemModel mem_model;
    FX1DMATransfer r{ mem_model.dramReadBytes(shape), true };
    FX1DMATransfer w{ mem_model.dramWriteBytes(shape), false };
    return r.latencyMs() + w.latencyMs();
}
