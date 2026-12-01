#include "FX1FVPMemModel.h"
#include <algorithm>
#include <cmath>

static constexpr size_t kSramUsableBytes = (size_t)(FX1FVP::SRAM_SIZE_BYTES * 0.9f); // 560 KiB * 0.9

int FX1FVPMemModel::optimalTileRows(const OpShape& shape) const {
    uint32_t out_h = shape.input_h;
    uint32_t out_w = shape.input_w;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (shape.stride_w > 0 && shape.kernel_w > 0) {
        out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    }
    if (out_h == 0) out_h = 1;
    if (out_w == 0) out_w = 1;

    size_t total_sram = sramUtilizationBytes(shape);
    if (total_sram <= kSramUsableBytes) {
        return (int)out_h;
    }

    size_t weight_bytes = 0;
    if (shape.opcode == NeonOpcode::CONV2D) {
        weight_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.channels_out;
    } else if (shape.opcode == NeonOpcode::DEPTHWISE_CONV) {
        weight_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.depth_multiplier;
    } else if (shape.opcode == NeonOpcode::FC) {
        weight_bytes = (size_t)shape.input_size * shape.output_size;
    }

    if (weight_bytes >= kSramUsableBytes) {
        return 1;
    }

    size_t remaining_sram = kSramUsableBytes - weight_bytes;
    size_t bytes_per_out_row = (size_t)out_w * (shape.channels_out > 0 ? shape.channels_out : shape.input_c);
    size_t bytes_per_in_row = (size_t)shape.input_w * shape.input_c;
    uint32_t stride_h = shape.stride_h > 0 ? shape.stride_h : 1;

    size_t rows_per_tile = remaining_sram / (bytes_per_out_row + bytes_per_in_row * stride_h);
    if (rows_per_tile < 1) rows_per_tile = 1;
    if (rows_per_tile > out_h) rows_per_tile = out_h;

    return (int)rows_per_tile;
}

size_t FX1FVPMemModel::sramUtilizationBytes(const OpShape& shape) const {
    size_t batch = std::max<uint32_t>(1, shape.input_n);
    size_t in_bytes = batch * shape.input_h * shape.input_w * shape.input_c;
    size_t wt_bytes = 0;
    uint32_t out_h = shape.input_h;
    uint32_t out_w = shape.input_w;
    uint32_t out_c = shape.input_c;

    if (shape.opcode == NeonOpcode::CONV2D) {
        wt_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.channels_out;
        out_c = shape.channels_out;
        if (shape.stride_h > 0 && shape.kernel_h > 0) out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
        if (shape.stride_w > 0 && shape.kernel_w > 0) out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    } else if (shape.opcode == NeonOpcode::DEPTHWISE_CONV) {
        wt_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.depth_multiplier;
        out_c = shape.input_c * shape.depth_multiplier;
        if (shape.stride_h > 0 && shape.kernel_h > 0) out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
        if (shape.stride_w > 0 && shape.kernel_w > 0) out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    } else if (shape.opcode == NeonOpcode::FC) {
        in_bytes = batch * shape.input_size;
        wt_bytes = (size_t)shape.input_size * shape.output_size;
        out_c = shape.output_size;
        out_h = 1;
        out_w = 1;
    }

    size_t out_bytes = batch * out_h * out_w * out_c;
    return in_bytes + wt_bytes + out_bytes;
}

bool FX1FVPMemModel::supportsDoubleBuffer(const OpShape& shape) const {
    int tile_r = optimalTileRows(shape);
    uint32_t out_h = shape.input_h;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (out_h == 0) out_h = 1;

    size_t wt_bytes = 0;
    uint32_t out_c = shape.channels_out > 0 ? shape.channels_out : shape.input_c;

    if (shape.opcode == NeonOpcode::CONV2D) {
        wt_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.channels_out;
    } else if (shape.opcode == NeonOpcode::DEPTHWISE_CONV) {
        wt_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.depth_multiplier;
        out_c = shape.input_c * shape.depth_multiplier;
    } else if (shape.opcode == NeonOpcode::FC) {
        wt_bytes = (size_t)shape.input_size * shape.output_size;
    }

    uint32_t stride_h = shape.stride_h > 0 ? shape.stride_h : 1;
    uint32_t in_tile_h = tile_r * stride_h + (shape.kernel_h > 1 ? shape.kernel_h - 1 : 0);
    size_t in_tile_bytes = (size_t)std::max<uint32_t>(1, shape.input_n) * in_tile_h * shape.input_w * shape.input_c;
    size_t out_tile_bytes = (size_t)std::max<uint32_t>(1, shape.input_n) * tile_r * shape.input_w * out_c;

    size_t db_required = 2 * (in_tile_bytes + out_tile_bytes) + wt_bytes;
    return db_required <= kSramUsableBytes;
}

size_t FX1FVPMemModel::dramReadBytes(const OpShape& shape) const {
    uint32_t batch = std::max<uint32_t>(1, shape.input_n);
    uint32_t out_h = shape.input_h;
    uint32_t out_w = shape.input_w;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (shape.stride_w > 0 && shape.kernel_w > 0) {
        out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    }
    if (out_h == 0) out_h = 1;
    if (out_w == 0) out_w = 1;

    float weight_reuse = 1.0f;
    size_t weight_bytes = 0;
    size_t input_bytes = (size_t)batch * shape.input_h * shape.input_w * shape.input_c;

    if (shape.opcode == NeonOpcode::CONV2D) {
        weight_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.channels_out;
        weight_reuse = (float)(out_h * out_w * batch);
    } else if (shape.opcode == NeonOpcode::DEPTHWISE_CONV) {
        weight_bytes = (size_t)shape.kernel_h * shape.kernel_w * shape.input_c * shape.depth_multiplier;
        weight_reuse = (float)(out_h * out_w * batch) * 0.25f;
    } else if (shape.opcode == NeonOpcode::FC) {
        input_bytes = (size_t)batch * shape.input_size;
        weight_bytes = (size_t)shape.input_size * shape.output_size;
        weight_reuse = (float)batch;
    }

    if (weight_reuse < 1.0f) weight_reuse = 1.0f;
    size_t effective_weight_read = (size_t)std::ceil(weight_bytes / weight_reuse);

    int tile_rows = optimalTileRows(shape);
    int n_tiles = (int)std::ceil((double)out_h / tile_rows);

    if (n_tiles > 1 && (shape.opcode == NeonOpcode::CONV2D || shape.opcode == NeonOpcode::DEPTHWISE_CONV)) {
        uint32_t stride_h = shape.stride_h > 0 ? shape.stride_h : 1;
        uint32_t halo_rows = (shape.kernel_h > 1) ? (shape.kernel_h - 1) : 0;
        size_t bytes_per_in_row = (size_t)batch * shape.input_w * shape.input_c;
        size_t tile_in_bytes = (tile_rows * stride_h + halo_rows) * bytes_per_in_row;
        input_bytes = tile_in_bytes * n_tiles;
    }

    return effective_weight_read + input_bytes;
}

size_t FX1FVPMemModel::dramWriteBytes(const OpShape& shape) const {
    uint32_t batch = std::max<uint32_t>(1, shape.input_n);
    uint32_t out_h = shape.input_h;
    uint32_t out_w = shape.input_w;
    uint32_t out_c = shape.channels_out > 0 ? shape.channels_out : shape.input_c;

    if (shape.opcode == NeonOpcode::CONV2D) {
        if (shape.stride_h > 0 && shape.kernel_h > 0) out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
        if (shape.stride_w > 0 && shape.kernel_w > 0) out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    } else if (shape.opcode == NeonOpcode::DEPTHWISE_CONV) {
        out_c = shape.input_c * shape.depth_multiplier;
        if (shape.stride_h > 0 && shape.kernel_h > 0) out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
        if (shape.stride_w > 0 && shape.kernel_w > 0) out_w = (shape.input_w + 2 * shape.pad_w - shape.kernel_w) / shape.stride_w + 1;
    } else if (shape.opcode == NeonOpcode::FC) {
        out_h = 1;
        out_w = 1;
        out_c = shape.output_size;
    }

    return (size_t)batch * out_h * out_w * out_c;
}

float FX1FVPMemModel::bankingConflictPct(const OpShape& shape) const {
    int stride_bytes = (int)shape.input_c;
    return fx1_sram_conflict_rate(stride_bytes);
}

float FX1FVPMemModel::effectiveDRAMBandwidthGbps(const OpShape& shape) const {
    size_t sram_util = sramUtilizationBytes(shape);
    if (sram_util <= kSramUsableBytes) {
        return FX1FVP::DRAM_BW_GBPS * 0.9f;
    }
    return FX1FVP::DRAM_BW_GBPS * 0.7f;
}
