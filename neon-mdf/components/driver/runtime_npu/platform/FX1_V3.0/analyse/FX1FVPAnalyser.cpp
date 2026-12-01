#include "FX1FVPAnalyser.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <iostream>

FX1LayerRecord FX1FVPAnalyser::analyseOp(const OpShape& shape) const {
    MacroTileConfig default_l2;
    uint32_t out_h = shape.input_h;
    if (shape.stride_h > 0 && shape.kernel_h > 0) {
        out_h = (shape.input_h + 2 * shape.pad_h - shape.kernel_h) / shape.stride_h + 1;
    }
    if (out_h == 0) out_h = 1;
    int tile_r = mem_model_.optimalTileRows(shape);
    default_l2.h_tiles = (int)std::ceil((double)out_h / tile_r);
    if (default_l2.h_tiles < 1) default_l2.h_tiles = 1;
    default_l2.n_tiles = default_l2.h_tiles;
    default_l2.tile_h = tile_r;
    default_l2.tile_w = shape.input_w;

    L1TileConfig default_l1;
    default_l1.h_tiles = 5;
    default_l1.w_tiles = 5;
    default_l1.d_tiles = 1;
    default_l1.total_l1_tiles = 25;

    return analyseOp(shape, default_l2, default_l1);
}

FX1LayerRecord FX1FVPAnalyser::analyseOp(const OpShape& shape,
                                          const MacroTileConfig& l2_config,
                                          const L1TileConfig& l1_config) const {
    FX1LayerRecord rec{};
    rec.op_name  = shape.op_name;
    rec.opcode   = shape.opcode;
    rec.op_index = shape.op_index;
    rec.chosenL2 = l2_config;
    rec.chosenL1 = l1_config;

    rec.runs_on_npu = FX1FVP::supportsOp(shape.opcode);
    int64_t macs = perf_model_.computeTotalMacs(shape);
    rec.flops = macs * 2;

    double active_pes = (double)(FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::NUM_CORES);
    const FX1OpThroughput* tp = perf_model_.lookupThroughput(shape.opcode);
    int64_t raw_compute_cycles = 0;
    if (tp && macs > 0) {
        raw_compute_cycles = (int64_t)std::ceil((macs / active_pes) * tp->cycles_per_mac * (1.0f + tp->pipeline_penalty));
        if (raw_compute_cycles < 1) raw_compute_cycles = 1;
    }
    rec.compute_ms = (float)((raw_compute_cycles / (FX1FVP::CLOCK_MHZ * 1e6)) * 1000.0);

    rec.sram_usage_bytes = mem_model_.sramUtilizationBytes(shape);
    rec.dram_read_bytes  = mem_model_.dramReadBytes(shape);
    rec.dram_write_bytes = mem_model_.dramWriteBytes(shape);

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

    if (shape.opcode == NeonOpcode::CONV2D) {
        rec.weight_reuse_factor = (float)(out_h * out_w * batch);
    } else {
        rec.weight_reuse_factor = (float)batch;
    }

    rec.tile_rows = l2_config.tile_h > 0 ? l2_config.tile_h : mem_model_.optimalTileRows(shape);
    int n_tiles = l2_config.h_tiles > 0 ? l2_config.h_tiles : (int)std::ceil((double)out_h / rec.tile_rows);
    if (n_tiles < 1) n_tiles = 1;
    rec.num_dma_transfers = n_tiles * 2;
    rec.double_buffered   = (n_tiles > 1) && mem_model_.supportsDoubleBuffer(shape);

    size_t base_mem = rec.dram_read_bytes + rec.dram_write_bytes;
    size_t halo_mem = mem_model_.haloOverheadBytes(l2_config, shape);
    size_t total_mem_bytes = base_mem + halo_mem;

    FX1DMATransfer dma_xfer{ total_mem_bytes, true };
    rec.dma_ms = dma_xfer.latencyMs();

    int total_l1 = l1_config.total_l1_tiles > 0 ? l1_config.total_l1_tiles : 25;
    int64_t pipeline_cycles = perf_model_.pipelineReloadCycles(total_l1);
    rec.pipeline_overhead_ms = (float)((pipeline_cycles / (FX1FVP::CLOCK_MHZ * 1e6)) * 1000.0);

    int64_t banking_cycles = (int64_t)std::ceil((total_mem_bytes / (double)(FX1FVP::SRAM_BANK_WIDTH_BYTES * FX1FVP::SRAM_BANKS)) * mem_model_.bankingConflictPct(shape));
    rec.banking_conflict_ms = (float)((banking_cycles / (FX1FVP::CLOCK_MHZ * 1e6)) * 1000.0);

    rec.estimated_ms = perf_model_.estimateLatencyMs(shape);
    float total_io = (float)total_mem_bytes;
    rec.arithmetic_intensity = (total_io > 0.0f) ? (float)rec.flops / total_io : 0.0f;

    float peak_gops = FX1FVP::PEAK_TOPS * 1000.0f;
    float actual_gops = perf_model_.estimateThroughputGops(shape);
    rec.compute_efficiency_pct = std::min(100.0f, (actual_gops / peak_gops) * 100.0f);

    float peak_dram_bw = FX1FVP::DRAM_BW_GBPS;
    float actual_dram_bw = (rec.estimated_ms > 0.0f) ? ((total_io / (1024.0f * 1024.0f * 1024.0f)) / (rec.estimated_ms / 1000.0f)) : 0.0f;
    rec.dram_util_pct = std::min(100.0f, (actual_dram_bw / peak_dram_bw) * 100.0f);

    rec.bound = (rec.compute_ms > rec.dma_ms) ? BoundType::COMPUTE : BoundType::MEMORY;
    rec.weight_fits_sram = perf_model_.fitsInSRAM(shape);
    rec.is_sequential_access = true;

    // Compute exact Alpha/Beta Cost fields
    rec.l2_cycles = perf_model_.msToCycles(rec.estimated_ms);
    rec.l2_bytes  = (int64_t)total_mem_bytes;

    int64_t base_l1_cyc = perf_model_.msToCycles(rec.compute_ms);
    rec.l1_cycles = base_l1_cyc + pipeline_cycles;
    rec.l1_bytes  = (int64_t)(rec.sram_usage_bytes * total_l1);

    return rec;
}

LayerPerfRecord FX1FVPAnalyser::toBaseRecord(const FX1LayerRecord& r) const {
    LayerPerfRecord base{};
    base.op_name              = r.op_name;
    base.opcode               = r.opcode;
    base.op_index             = r.op_index;
    base.flops                = r.flops;
    base.dram_read_bytes      = r.dram_read_bytes;
    base.dram_write_bytes     = r.dram_write_bytes;
    base.sram_read_bytes      = r.sram_usage_bytes;
    base.sram_write_bytes     = r.sram_usage_bytes;
    base.arithmetic_intensity = r.arithmetic_intensity;
    base.estimated_ms         = r.estimated_ms;
    base.bound                = r.bound;
    base.weight_reuse_factor  = (int64_t)r.weight_reuse_factor;
    base.weight_fits_sram     = r.weight_fits_sram;
    base.is_sequential_access = r.is_sequential_access;
    return base;
}

ModelPerfReport FX1FVPAnalyser::analyse(const std::vector<OpShape>& shapes,
                                         const std::string&           model_name) const {
    ModelPerfReport report{};
    report.model_name      = model_name.empty() ? "fx1_model" : model_name;
    report.target_device   = "FX1_FVP_NPU";
    report.dtype           = shapes.empty() ? NeonDtype::INT8 : shapes[0].dtype;
    report.batch_size      = shapes.empty() ? 1 : std::max<uint32_t>(1, shapes[0].input_n);
    report.has_static_data = true;

    float total_ms = 0.0f;
    size_t total_dram_read = 0;
    size_t total_dram_write = 0;

    for (const auto& shape : shapes) {
        FX1LayerRecord fx1_rec = analyseOp(shape);
        report.layers.push_back(toBaseRecord(fx1_rec));
        total_ms += fx1_rec.estimated_ms;
        total_dram_read += fx1_rec.dram_read_bytes;
        total_dram_write += fx1_rec.dram_write_bytes;
    }

    report.total_estimated_ms = total_ms;
    report.memory.total_dram_read_bytes  = total_dram_read;
    report.memory.total_dram_write_bytes = total_dram_write;

    return report;
}

std::vector<FX1FVPAnalyser::RooflineComparison>
FX1FVPAnalyser::compareWithRoofline(const std::vector<OpShape>& shapes) const {
    std::vector<RooflineComparison> results;
    float peak_tops = FX1FVP::PEAK_TOPS;
    float dram_bw = FX1FVP::DRAM_BW_GBPS;

    for (const auto& shape : shapes) {
        int64_t macs = perf_model_.computeTotalMacs(shape);
        int64_t flops = macs * 2;
        size_t total_mem = mem_model_.dramReadBytes(shape) + mem_model_.dramWriteBytes(shape);

        float compute_s = (float)flops / (peak_tops * 1e12f);
        float memory_s  = (dram_bw > 0.0f) ? (float)total_mem / (dram_bw * 1e9f) : 0.0f;
        float roofline_ms = std::max(compute_s, memory_s) * 1000.0f;

        float fx1_ms = perf_model_.estimateLatencyMs(shape);
        float ratio = (roofline_ms > 0.0f) ? (fx1_ms / roofline_ms) : 1.0f;

        results.push_back({ shape.op_name, roofline_ms, fx1_ms, ratio });
    }
    return results;
}

void FX1FVPAnalyser::printDetailedReport(const ModelPerfReport& report) const {
    std::cout << "\n===================================================================================\n";
    std::cout << "                 VP_FX1_V2.0 DETAILED PERFORMANCE REPORT                           \n";
    std::cout << "Model: " << report.model_name << " | Target: " << report.target_device << "\n";
    std::cout << "===================================================================================\n";
    std::cout << std::left << std::setw(20) << "Layer"
              << std::setw(12) << "FLOPs (M)"
              << std::setw(12) << "Latency (ms)"
              << std::setw(12) << "Intensity"
              << std::setw(10) << "Bound" << "\n";
    std::cout << "-----------------------------------------------------------------------------------\n";

    for (const auto& l : report.layers) {
        std::cout << std::left << std::setw(20) << l.op_name
                  << std::setw(12) << std::fixed << std::setprecision(2) << (l.flops / 1e6f)
                  << std::setw(12) << l.estimated_ms
                  << std::setw(12) << l.arithmetic_intensity
                  << std::setw(10) << (l.bound == BoundType::COMPUTE ? "COMPUTE" : "MEMORY") << "\n";
    }
    std::cout << "-----------------------------------------------------------------------------------\n";
    std::cout << "Total Latency: " << report.total_estimated_ms << " ms\n";
    std::cout << "===================================================================================\n\n";
}

void FX1FVPAnalyser::printMemoryBreakdown(const std::vector<FX1LayerRecord>& records) const {
    std::cout << "\n===================================================================================\n";
    std::cout << "                 FX1 MEMORY & TILING BREAKDOWN                                     \n";
    std::cout << "===================================================================================\n";
    std::cout << std::left << std::setw(20) << "Layer"
              << std::setw(14) << "SRAM (KB)"
              << std::setw(14) << "DRAM Read(KB)"
              << std::setw(14) << "DRAM Write(KB)"
              << std::setw(10) << "Tiles"
              << std::setw(12) << "DBuf" << "\n";
    std::cout << "-----------------------------------------------------------------------------------\n";

    for (const auto& r : records) {
        std::cout << std::left << std::setw(20) << r.op_name
                  << std::setw(14) << std::fixed << std::setprecision(1) << (r.sram_usage_bytes / 1024.0f)
                  << std::setw(14) << (r.dram_read_bytes / 1024.0f)
                  << std::setw(14) << (r.dram_write_bytes / 1024.0f)
                  << std::setw(10) << (r.num_dma_transfers / 2)
                  << std::setw(12) << (r.double_buffered ? "YES" : "NO") << "\n";
    }
    std::cout << "===================================================================================\n\n";
}

void FX1FVPAnalyser::printRooflineComparison(const std::vector<RooflineComparison>& cmp) const {
    std::cout << "\n===================================================================================\n";
    std::cout << "                 ROOFLINE VS FX1 MICRO-ARCH MODEL COMPARISON                       \n";
    std::cout << "===================================================================================\n";
    std::cout << std::left << std::setw(25) << "Layer"
              << std::setw(18) << "Roofline (ms)"
              << std::setw(18) << "FX1 Model (ms)"
              << std::setw(15) << "Overhead Ratio" << "\n";
    std::cout << "-----------------------------------------------------------------------------------\n";

    for (const auto& c : cmp) {
        std::cout << std::left << std::setw(25) << c.op_name
                  << std::setw(18) << std::fixed << std::setprecision(4) << c.roofline_ms
                  << std::setw(18) << c.fx1_estimate_ms
                  << std::setw(15) << c.overhead_ratio << "x\n";
    }
    std::cout << "===================================================================================\n\n";
}
