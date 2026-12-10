#include "device/VP_FX1_V2.0/VPFX1V2NPUTarget.h"
#include "analyse/PerfReport.h"
#include "analyse/StaticAnalyzer.h"
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

static std::vector<std::string> splitCSVLine(std::string line) {
  while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
    line.pop_back();
  }
  std::vector<std::string> fields;
  std::string current;
  bool in_quotes = false;
  for (size_t i = 0; i < line.size(); ++i) {
    char c = line[i];
    if (c == '"') {
      in_quotes = !in_quotes;
    } else if (c == ',' && !in_quotes) {
      fields.push_back(current);
      current.clear();
    } else {
      current += c;
    }
  }
  fields.push_back(current);
  return fields;
}

static NeonOpcode mapOpcode(const std::string &op_name,
                            const std::string &pattern_name) {
  auto normalize = [](const std::string &in) {
    std::string s;
    for (char c : in) {
      if (c != '_' && c != '-' && c != ' ') {
        s += (char)std::toupper((unsigned char)c);
      }
    }
    return s;
  };

  auto matchTag = [&](const std::string &raw) -> NeonOpcode {
    std::string s = normalize(raw);
    if (s.empty())
      return NeonOpcode::NOP;

    if (s == "CONV2D" || s == "CONV")
      return NeonOpcode::CONV2D;
    if (s == "DEPTHWISECONV2D" || s == "DEPTHWISECONV" || s == "DWCONV")
      return NeonOpcode::DEPTHWISE_CONV;
    if (s == "FULLYCONNECTED" || s == "FC" || s == "MATMUL")
      return NeonOpcode::FC;
    if (s == "MAXPOOL2D" || s == "MAXPOOL")
      return NeonOpcode::MAXPOOL;
    if (s == "AVERAGEPOOL2D" || s == "AVGPOOL")
      return NeonOpcode::AVGPOOL;
    if (s == "ADD")
      return NeonOpcode::ADD;
    if (s == "MUL" || s == "MULTIPLY")
      return NeonOpcode::MUL;
    if (s == "RELU")
      return NeonOpcode::RELU;
    if (s == "RELU6")
      return NeonOpcode::RELU6;
    if (s == "LOGISTIC" || s == "SIGMOID")
      return NeonOpcode::SIGMOID;
    if (s == "TANH")
      return NeonOpcode::TANH;
    if (s == "SOFTMAX")
      return NeonOpcode::SOFTMAX;
    if (s == "BATCHNORMALIZATION" || s == "BATCHNORM")
      return NeonOpcode::BATCHNORM;
    if (s == "SUB" || s == "SUBTRACT")
      return NeonOpcode::SUB;
    if (s == "PAD" || s == "RESHAPE")
      return NeonOpcode::CPU_FALLBACK;
    return NeonOpcode::NOP;
  };

  // 1. Direct match on op_name (which contains TFLite op name e.g. CONV_2D,
  // FULLY_CONNECTED)
  NeonOpcode op = matchTag(op_name);
  if (op != NeonOpcode::NOP)
    return op;

  // 2. Direct match on pattern_name
  op = matchTag(pattern_name);
  if (op != NeonOpcode::NOP)
    return op;

  // 3. Fallback to token/substring check on op_name
  std::string s = normalize(op_name);
  if (s.find("DEPTHWISE") != std::string::npos ||
      s.find("DWCONV") != std::string::npos)
    return NeonOpcode::DEPTHWISE_CONV;
  if (s.find("FULLYCONNECTED") != std::string::npos || s == "FC")
    return NeonOpcode::FC;
  if (s.find("CONV") != std::string::npos)
    return NeonOpcode::CONV2D;
  if (s.find("MAXPOOL") != std::string::npos)
    return NeonOpcode::MAXPOOL;
  if (s.find("AVGPOOL") != std::string::npos)
    return NeonOpcode::AVGPOOL;
  if (s == "ADD" || s.find("ADD") != std::string::npos)
    return NeonOpcode::ADD;
  if (s == "MUL" || s.find("MUL") != std::string::npos)
    return NeonOpcode::MUL;

  return NeonOpcode::CONV2D;
}

int main(int argc, char **argv) {
  std::string measured_csv;
  std::string out_csv;

  for (int i = 1; i < argc; ++i) {
    if ((std::strcmp(argv[i], "--measured_csv") == 0 ||
         std::strcmp(argv[i], "-i") == 0) &&
        i + 1 < argc) {
      measured_csv = argv[++i];
    } else if ((std::strcmp(argv[i], "--out_csv") == 0 ||
                std::strcmp(argv[i], "-o") == 0) &&
               i + 1 < argc) {
      out_csv = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0 ||
               std::strcmp(argv[i], "-h") == 0) {
      std::cout << "Usage: fx1-estimate-vs-measured --measured_csv <path> "
                   "--out_csv <path>\n";
      return 0;
    }
  }

  if (measured_csv.empty() || out_csv.empty()) {
    std::cerr << "Error: Both --measured_csv and --out_csv are required.\n"
              << "Usage: fx1-estimate-vs-measured --measured_csv <path> "
                 "--out_csv <path>\n";
    return 1;
  }

  std::ifstream in(measured_csv);
  if (!in.is_open()) {
    std::cerr << "Error: Could not open input CSV: " << measured_csv << "\n";
    return 1;
  }

  std::ofstream out(out_csv);
  if (!out.is_open()) {
    std::cerr << "Error: Could not open output CSV: " << out_csv << "\n";
    return 1;
  }

  std::string header_line;
  if (!std::getline(in, header_line)) {
    std::cerr << "Error: Empty input CSV: " << measured_csv << "\n";
    return 1;
  }

  auto headers = splitCSVLine(header_line);
  std::map<std::string, size_t> col_map;
  for (size_t i = 0; i < headers.size(); ++i) {
    col_map[headers[i]] = i;
  }

  // Prepare hardware specs and static analyser using VPFX1V2Specs (Phase D2)
  VPFX1V2Target target;
  VPFX1V2NPUTarget component;
  StaticAnalyzer static_analyser(&target, &component);
  const NPUHWSpecs specs = component.getNPUSpecs();

  // Determine output header
  std::vector<std::string> out_headers = headers;
  auto addColIfMissing = [&](const std::string &col) {
    if (col_map.find(col) == col_map.end()) {
      out_headers.push_back(col);
    }
  };
  addColIfMissing("estimated_ms");
  addColIfMissing("flops");
  addColIfMissing("bound");
  addColIfMissing("arithmetic_intensity");
  addColIfMissing("actual_ms");
  addColIfMissing("mac_efficiency_pct");
  addColIfMissing("achieved_tops");
  addColIfMissing("runs_on_npu");

  for (size_t i = 0; i < out_headers.size(); ++i) {
    out << out_headers[i] << (i + 1 < out_headers.size() ? "," : "\n");
  }

  auto getVal = [&](const std::vector<std::string> &row, const std::string &key,
                    const std::string &def_v = "") -> std::string {
    auto it = col_map.find(key);
    if (it != col_map.end() && it->second < row.size()) {
      return row[it->second];
    }
    return def_v;
  };

  auto getInt = [&](const std::vector<std::string> &row, const std::string &key,
                    int def_v = 0) -> int {
    std::string s = getVal(row, key, "");
    if (s.empty())
      return def_v;
    return std::atoi(s.c_str());
  };

  auto getU64 = [&](const std::vector<std::string> &row, const std::string &key,
                    uint64_t def_v = 0) -> uint64_t {
    std::string s = getVal(row, key, "");
    if (s.empty())
      return def_v;
    return std::strtoull(s.c_str(), nullptr, 10);
  };

  std::string line;
  size_t rows_processed = 0;
  while (std::getline(in, line)) {
    if (line.empty())
      continue;
    auto row = splitCSVLine(line);

    std::string op_name = getVal(row, "op_name", "op");
    std::string pattern_name = getVal(row, "pattern_name", "");
    int op_index = getInt(row, "op_index", 0);
    int input_n = getInt(row, "input_n", 1);
    int input_h = getInt(row, "input_h", 1);
    int input_w = getInt(row, "input_w", 1);
    int input_c = getInt(row, "input_c", 1);
    int kernel_h = getInt(row, "kernel_h", 1);
    int kernel_w = getInt(row, "kernel_w", 1);
    int channels_out = getInt(row, "channels_out", 1);
    int stride = getInt(row, "stride", 1);
    int pad = getInt(row, "pad", 0);

    uint64_t npu_cycles = getU64(row, "npu_cycles", 0);

    OpShape shape{};
    shape.op_index = (uint32_t)op_index;
    shape.op_name = op_name;
    shape.opcode = mapOpcode(op_name, pattern_name);
    shape.input_n = (input_n > 0) ? (uint32_t)input_n : 1u;
    shape.input_h = (input_h > 0) ? (uint32_t)input_h : 1u;
    shape.input_w = (input_w > 0) ? (uint32_t)input_w : 1u;
    shape.input_c = (input_c > 0) ? (uint32_t)input_c : 1u;
    shape.element_count =
        shape.input_n * shape.input_h * shape.input_w * shape.input_c;
    shape.input_size = shape.input_c;
    shape.channels_out = (channels_out > 0) ? (uint32_t)channels_out : 1u;
    shape.output_size = shape.channels_out;
    shape.kernel_h = (kernel_h > 0) ? (uint32_t)kernel_h : 1u;
    shape.kernel_w = (kernel_w > 0) ? (uint32_t)kernel_w : 1u;
    shape.stride_h = (stride > 0) ? (uint32_t)stride : 1u;
    shape.stride_w = (stride > 0) ? (uint32_t)stride : 1u;
    shape.pad_h = (uint32_t)pad;
    shape.pad_w = (uint32_t)pad;
    shape.dtype = NeonDtype::INT8;

    LayerPerfRecord rec = static_analyser.analyseOp(shape);

    float actual_ms = 0.0f;
    if (npu_cycles > 0 && specs.clock_mhz > 0.0f) {
      actual_ms = (float)npu_cycles / (specs.clock_mhz * 1000.0f);
    }

    float peak_fpc =
        specs.matrix_block.sa.rows * specs.matrix_block.sa.cols * 2.0f;
    float mac_eff_pct = 0.0f;
    if (npu_cycles > 0 && rec.flops > 0 && peak_fpc > 0.0f) {
      float actual_fpc = (float)rec.flops / (float)npu_cycles;
      mac_eff_pct = actual_fpc / peak_fpc * 100.0f;
    }

    float achieved_tops = 0.0f;
    if (actual_ms > 0.0f && rec.flops > 0) {
      achieved_tops = (float)rec.flops / (actual_ms * 1e-3f) / 1e12f;
    }

    const char *bound_str = (!rec.runs_on_npu)                  ? "CPU_FALLBACK"
                            : (rec.bound == BoundType::COMPUTE) ? "COMPUTE"
                            : (rec.bound == BoundType::MEMORY)  ? "MEMORY"
                                                                : "UNKNOWN";

    float estimated_ms_val = rec.runs_on_npu ? rec.estimated_ms : 0.0f;
    int64_t flops_val = rec.runs_on_npu ? rec.flops : 0;

    std::ostringstream ss_est, ss_act, ss_eff, ss_tops, ss_ai;
    ss_est << std::fixed << std::setprecision(6) << estimated_ms_val;
    ss_act << std::fixed << std::setprecision(6) << actual_ms;
    ss_eff << std::fixed << std::setprecision(2) << mac_eff_pct;
    ss_tops << std::fixed << std::setprecision(4) << achieved_tops;
    ss_ai << std::fixed << std::setprecision(2) << rec.arithmetic_intensity;

    std::map<std::string, std::string> computed;
    computed["estimated_ms"] = ss_est.str();
    computed["flops"] = std::to_string(flops_val);
    computed["bound"] = bound_str;
    computed["arithmetic_intensity"] = ss_ai.str();
    computed["actual_ms"] = ss_act.str();
    computed["mac_efficiency_pct"] = ss_eff.str();
    computed["achieved_tops"] = ss_tops.str();
    computed["runs_on_npu"] = rec.runs_on_npu ? "1" : "0";

    // Synchronize integer scaled columns if present in the input CSV
    if (col_map.find("mac_eff_x10") != col_map.end()) {
      computed["mac_eff_x10"] = std::to_string((int)std::round(mac_eff_pct * 10.0f));
    }
    if (col_map.find("est_ms_x1000") != col_map.end()) {
      computed["est_ms_x1000"] = std::to_string((int)std::round(estimated_ms_val * 1000.0f));
    }
    if (col_map.find("act_ms_x1000") != col_map.end()) {
      computed["act_ms_x1000"] = std::to_string((int)std::round(actual_ms * 1000.0f));
    }

    for (size_t i = 0; i < out_headers.size(); ++i) {
      const std::string &h = out_headers[i];
      if (computed.find(h) != computed.end()) {
        out << computed[h];
      } else {
        out << getVal(row, h);
      }
      out << (i + 1 < out_headers.size() ? "," : "\n");
    }
    rows_processed++;
  }

  std::cout << "[fx1-estimate-vs-measured] Merged " << rows_processed
            << " rows from " << measured_csv << " -> " << out_csv << "\n";
  return 0;
}
