#include "AlphaBetaTilingSearch.h"
#include "FX1FVPAnalyser.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

static std::vector<uint32_t> parseDims(const std::string& str) {
    std::vector<uint32_t> dims;
    std::stringstream ss(str);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (!item.empty()) {
            dims.push_back((uint32_t)std::atoi(item.c_str()));
        }
    }
    return dims;
}

int main(int argc, char** argv) {
    std::string op_name = "op_0";
    std::string op_type_str = "conv2d";
    std::string in_shape_str = "1,640,640,3";
    std::string wt_shape_str = "48,3,3,3";
    std::string stride_str = "2,2";
    std::string pad_str = "1,1";
    std::string out_csv = "";
    float alpha = 1.0f;
    float beta  = 1.0f;
    bool json_mode = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--op_name") == 0 && i + 1 < argc) {
            op_name = argv[++i];
        } else if (std::strcmp(argv[i], "--op_type") == 0 && i + 1 < argc) {
            op_type_str = argv[++i];
        } else if (std::strcmp(argv[i], "--input_shape") == 0 && i + 1 < argc) {
            in_shape_str = argv[++i];
        } else if (std::strcmp(argv[i], "--weight_shape") == 0 && i + 1 < argc) {
            wt_shape_str = argv[++i];
        } else if (std::strcmp(argv[i], "--stride") == 0 && i + 1 < argc) {
            stride_str = argv[++i];
        } else if (std::strcmp(argv[i], "--pad") == 0 && i + 1 < argc) {
            pad_str = argv[++i];
        } else if (std::strcmp(argv[i], "--alpha") == 0 && i + 1 < argc) {
            alpha = (float)std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--beta") == 0 && i + 1 < argc) {
            beta = (float)std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "--out_csv") == 0 && i + 1 < argc) {
            out_csv = argv[++i];
        } else if (std::strcmp(argv[i], "--json") == 0) {
            json_mode = true;
        }
    }

    OpShape shape{};
    shape.op_index = 0;
    shape.op_name = op_name;

    if (op_type_str == "dwconv" || op_type_str == "depthwise") {
        shape.opcode = NeonOpcode::DEPTHWISE_CONV;
    } else if (op_type_str == "fc") {
        shape.opcode = NeonOpcode::FC;
    } else {
        shape.opcode = NeonOpcode::CONV2D;
    }

    auto in_dims = parseDims(in_shape_str);
    if (in_dims.size() >= 4) {
        shape.input_n = in_dims[0];
        shape.input_h = in_dims[1];
        shape.input_w = in_dims[2];
        shape.input_c = in_dims[3];
    } else if (in_dims.size() == 2) {
        shape.input_n = in_dims[0];
        shape.input_size = in_dims[1];
    }

    auto wt_dims = parseDims(wt_shape_str);
    if (wt_dims.size() >= 4) {
        shape.channels_out = wt_dims[0];
        shape.kernel_h = wt_dims[1];
        shape.kernel_w = wt_dims[2];
    } else if (wt_dims.size() == 2) {
        shape.output_size = wt_dims[0];
    }

    auto stride_dims = parseDims(stride_str);
    if (stride_dims.size() >= 2) {
        shape.stride_h = stride_dims[0];
        shape.stride_w = stride_dims[1];
    }

    auto pad_dims = parseDims(pad_str);
    if (pad_dims.size() >= 2) {
        shape.pad_h = pad_dims[0];
        shape.pad_w = pad_dims[1];
    }

    StaticAnalyzer roofline;
    FX1FVPMemModel mem_model;
    FX1FVPAnalyser analyser;
    AlphaBetaTilingSearch abSearch;

    AlphaBetaResult abResult = abSearch.search(shape, alpha, beta, roofline, mem_model, analyser);
    FX1LayerRecord rec = analyser.analyseOp(shape, abResult.chosenL2, abResult.chosenL1);
    FX1FVPPerfModel perf_model;

    int64_t total_cycles = perf_model.estimateCycles(shape);
    int64_t total_macs = perf_model.computeTotalMacs(shape);

    float macro_overhead = 1.051562f;
    int64_t toggled_macs = (int64_t)std::round(total_macs * macro_overhead);
    int64_t processing_cycles = perf_model.msToCycles(rec.compute_ms);
    if (processing_cycles < 1) processing_cycles = 1;

    float toggled_macs_per_cycle = (float)toggled_macs / (float)processing_cycles;
    const float max_macs_per_cycle = static_cast<float>(FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::MAC_ARRAY_WIDTH * FX1FVP::NUM_CORES);
    float nmu_utilization_pct = std::min(100.0f, (toggled_macs_per_cycle / max_macs_per_cycle) * 100.0f);

    std::string alpha_beta_cost_str = rec.formatAlphaBetaCost();

    if (json_mode) {
        std::cout << "{\n"
                  << "  \"op_name\": \"" << rec.op_name << "\",\n"
                  << "  \"alpha\": " << alpha << ",\n"
                  << "  \"beta\": " << beta << ",\n"
                  << "  \"cycles\": " << total_cycles << ",\n"
                  << "  \"latency_ms\": " << rec.estimated_ms << ",\n"
                  << "  \"alpha_beta_cost\": \"" << alpha_beta_cost_str << "\",\n"
                  << "  \"cyc_alpha\": " << abResult.cyc_bw_alpha.first << ",\n"
                  << "  \"bw_alpha\": " << abResult.cyc_bw_alpha.second << ",\n"
                  << "  \"cyc_beta\": " << abResult.cyc_bw_beta.first << ",\n"
                  << "  \"bw_beta\": " << abResult.cyc_bw_beta.second << ",\n"
                  << "  \"toggled_macs\": " << toggled_macs << ",\n"
                  << "  \"processing_cycles\": " << processing_cycles << ",\n"
                  << "  \"toggled_macs_per_cycle\": " << toggled_macs_per_cycle << ",\n"
                  << "  \"nmu_utilization_pct\": " << nmu_utilization_pct << ",\n"
                  << "  \"compute_ms\": " << rec.compute_ms << ",\n"
                  << "  \"dma_ms\": " << rec.dma_ms << ",\n"
                  << "  \"pipeline_overhead_ms\": " << rec.pipeline_overhead_ms << ",\n"
                  << "  \"banking_conflict_ms\": " << rec.banking_conflict_ms << ",\n"
                  << "  \"flops\": " << rec.flops << ",\n"
                  << "  \"macs\": " << total_macs << ",\n"
                  << "  \"sram_usage_bytes\": " << rec.sram_usage_bytes << ",\n"
                  << "  \"dram_read_bytes\": " << rec.dram_read_bytes << ",\n"
                  << "  \"dram_write_bytes\": " << rec.dram_write_bytes << ",\n"
                  << "  \"tile_rows\": " << rec.tile_rows << ",\n"
                  << "  \"double_buffered\": " << (rec.double_buffered ? "true" : "false") << ",\n"
                  << "  \"compute_efficiency_pct\": " << rec.compute_efficiency_pct << ",\n"
                  << "  \"dram_util_pct\": " << rec.dram_util_pct << "\n"
                  << "}\n";
    } else {
        std::cout << "=========================================================\n"
                  << "          FX1 DEVICE ESTIMATION RESULT                    \n"
                  << "=========================================================\n"
                  << "Op Name:                  " << rec.op_name << "\n"
                  << "Alpha (L2 Config):        " << alpha << "\n"
                  << "Beta (L1 Config):         " << beta << "\n"
                  << "Alpha, Beta Cost:         " << alpha_beta_cost_str << "\n"
                  << "Total Cycles:             " << total_cycles << " cycles\n"
                  << "Total Latency:            " << rec.estimated_ms << " ms\n"
                  << "  ├─ Compute Time:         " << rec.compute_ms << " ms\n"
                  << "  ├─ DMA Transfer Time:    " << rec.dma_ms << " ms\n"
                  << "  ├─ Pipeline Overhead:    " << rec.pipeline_overhead_ms << " ms\n"
                  << "  └─ Banking Conflict Stall:" << rec.banking_conflict_ms << " ms\n"
                  << "Toggled MACs:             " << toggled_macs << "\n"
                  << "Processing Cycles:        " << processing_cycles << "\n"
                  << "Toggled MACs / Cycle:     " << toggled_macs_per_cycle << "\n"
                  << "NMU Utilization (%):      " << nmu_utilization_pct << " %\n"
                  << "SRAM Usage Footprint:     " << (rec.sram_usage_bytes / 1024.0) << " KB\n"
                  << "DRAM Read Traffic:        " << (rec.dram_read_bytes / 1024.0) << " KB\n"
                  << "DRAM Write Traffic:       " << (rec.dram_write_bytes / 1024.0) << " KB\n"
                  << "Compute Efficiency η:     " << rec.compute_efficiency_pct << " %\n"
                  << "DRAM Utilisation:         " << rec.dram_util_pct << " %\n"
                  << "Double-Buffered:          " << (rec.double_buffered ? "YES" : "NO") << "\n"
                  << "=========================================================\n";
    }

    return 0;
}
