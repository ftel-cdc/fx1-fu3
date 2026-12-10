#include "app/FirmwareEval.h"
#include "app/FirmwarePort.h"

#include "analyse/PerfReport.h"
#include "analyse/MeasuredProfiler.h"
#include "analyse/DMAProfiler.h"
#include "analyse/StaticAnalyzer.h"
#include "runtime/graph/GraphRunner.h"   // GraphObserver for FirmwareObserver
#include "runtime/capi/NeonCAPIExt.h"
#include "runtime/capi/NeonPlatform.h"
#include <neon/c_runtime_api.h>
#include "core/NPUUnsupportedOpFallback.h"

#include "soc/soc_memory_map.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

uint8_t* tensorArena() { return fw_tensor_arena(); }
size_t tensorArenaBytes() { return fw_tensor_arena_bytes(); }
uintptr_t heapMark() { return fw_heap_mark(); }
void heapRelease(uintptr_t mark) { fw_heap_release(mark); }

#ifdef NPU_DUMP_OUTPUT
static void dump_output_b64(const uint8_t *data, size_t len) {
  static const char kB64[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  fw_puts("[OUTDUMP BEGIN] size=");
  fw_put_u32("", static_cast<uint32_t>(len), "\r\n");

  char line[65];
  size_t col = 0;
  size_t i = 0;
  while (i < len) {
    uint32_t v = 0;
    int have = 0;
    for (int k = 0; k < 3; ++k) {
      v <<= 8;
      if (i < len) { v |= data[i++]; ++have; }
    }
    char quad[4];
    quad[0] = kB64[(v >> 18) & 0x3F];
    quad[1] = kB64[(v >> 12) & 0x3F];
    quad[2] = (have > 1) ? kB64[(v >> 6) & 0x3F] : '=';
    quad[3] = (have > 2) ? kB64[v & 0x3F] : '=';
    for (int k = 0; k < 4; ++k) {
      line[col++] = quad[k];
      if (col == 64) { line[col] = '\0'; fw_puts(line); fw_puts("\r\n"); col = 0; }
    }
  }
  if (col > 0) { line[col] = '\0'; fw_puts(line); fw_puts("\r\n"); }
  fw_puts("[OUTDUMP END]\r\n");
}
#endif

[[maybe_unused]] static uint32_t fnv1a32(const uint8_t* p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 16777619u; }
  return h;
}

static void printPerfCounters(NPUV4Runtime& runtime) {
  fw_put_u32("  -> Total NPU cycles: ",
             static_cast<uint32_t>(runtime.readPerfTotalCycles()), "\r\n");
  fw_put_u32("  -> DDR read bytes  : ",
             static_cast<uint32_t>(runtime.readPerfDDRReadBytes()), "\r\n");
  fw_put_u32("  -> DDR write bytes : ",
             static_cast<uint32_t>(runtime.readPerfDDRWriteBytes()), "\r\n");
  fw_put_u32("  -> MAC engine cyc  : ",
             static_cast<uint32_t>(runtime.readPerfMACEngineCycles()), "\r\n");
  fw_put_u32("  -> DMA engine cyc  : ",
             static_cast<uint32_t>(runtime.readPerfDMAEngineCycles()), "\r\n");
  fw_put_u32("  -> SA active cyc   : ",
             static_cast<uint32_t>(runtime.readPerfSAActiveCycles()), "\r\n");
  fw_put_u32("  -> OBP active cyc  : ",
             static_cast<uint32_t>(runtime.readPerfOBPActiveCycles()), "\r\n");
  fw_put_u32("  -> Execution cyc   : ",
             static_cast<uint32_t>(runtime.readPerfExecutionCycles()), "\r\n");
  fw_put_u32("  -> Stall cyc       : ",
             static_cast<uint32_t>(runtime.readPerfStallCycles()), "\r\n");
  fw_put_u32("  -> Rich M (last)   : ",
             static_cast<uint32_t>(runtime.readPerfRichM()), "\r\n");
  fw_put_u32("  -> Rich K (last)   : ",
             static_cast<uint32_t>(runtime.readPerfRichK()), "\r\n");
  fw_put_u32("  -> Rich N (last)   : ",
             static_cast<uint32_t>(runtime.readPerfRichN()), "\r\n");
  fw_put_u32("  -> Processing cyc  : ",
             static_cast<uint32_t>(runtime.readPerfProcessingCycles()), "\r\n");
  fw_put_u32("  -> Transfer cyc    : ",
             static_cast<uint32_t>(runtime.readPerfTransferCycles()), "\r\n");
  fw_put_u32("  -> Act engine cyc  : ",
             static_cast<uint32_t>(runtime.readPerfActivationEngineCycles()), "\r\n");
  fw_put_u32("  -> Pool engine cyc : ",
             static_cast<uint32_t>(runtime.readPerfPoolingEngineCycles()), "\r\n");
  fw_put_u32("  -> Reduce engine cyc: ",
             static_cast<uint32_t>(runtime.readPerfReductionEngineCycles()), "\r\n");
  fw_put_u32("  -> Raw DMA rd cyc  : ",
             static_cast<uint32_t>(runtime.readPerfDMAReadCycles()), "\r\n");
  fw_put_u32("  -> Raw DMA wr cyc  : ",
             static_cast<uint32_t>(runtime.readPerfDMAWriteCycles()), "\r\n");

  // ── Measured DRAM bandwidth ──────────────────────────────────────────
  // BW = (read + write bytes) / (transfer cycles / clock_hz)
  // Transfer cycles (0x1284) count only cycles the DMA path was moving
  // data, so this is the achieved bandwidth, not the wall-clock average.
  {
    const uint64_t ddr_bytes = runtime.readPerfDDRReadBytes()
                             + runtime.readPerfDDRWriteBytes();
    const uint64_t xfer_cyc  = runtime.readPerfTransferCycles();
    if (xfer_cyc > 0) {
      // GB/s x 1000, integer math: no FPU on the firmware hot path.
      // bytes/cycle x 800 MHz = bytes/s;  /1e6 => MB/s.
      const uint64_t mb_per_s = (ddr_bytes * 800ull) / xfer_cyc;
      fw_put_u32("  -> Measured DRAM MB/s: ",
                 static_cast<uint32_t>(mb_per_s), "\r\n");
    } else {
      fw_puts("  -> Measured DRAM MB/s: n/a (transfer cycles = 0)\r\n");
    }
  }
}

static inline uint64_t readCsrPair(bool instret) {
  return instret ? fw_instret() : fw_cycles();
}

// " key=value" with a 64-bit decimal value, appended to a line buffer.
static void kvU64(char*& p, const char* end, const char* key, uint64_t v) {
  char digits[21]; int n = 0;
  do { digits[n++] = static_cast<char>('0' + v % 10u); v /= 10u; } while (v);
  if (p < end) *p++ = ' ';
  while (*key && p < end) *p++ = *key++;
  if (p < end) *p++ = '=';
  while (n && p < end) *p++ = digits[--n];
}

// Order == NPUV4Runtime::PerfIdx; these are the CSV column names graph_e2e.py writes.
static const char* const kPerfKeys[NPUV4Runtime::kPerfCount] = {
  "exec", "stall", "mac_ops", "active_pe", "total_pe", "npu_total", "rich_m", "rich_k", "rich_n",
  "sa", "obp", "proc", "xfer", "mac_eng", "dma_eng", "act_eng", "pool_eng", "red_eng",
  "ddr_rd", "ddr_wr", "dma_rd_cyc", "dma_wr_cyc",
};

struct DiffStats {
  size_t n;
  size_t d0;
  size_t d1;
  size_t d2;
  size_t d3;
  size_t gt3;
  int max_diff;
  uint64_t sum;
};

inline DiffStats diffStats(const uint8_t* out, const uint8_t* golden, size_t n) {
  const int8_t* hw = reinterpret_cast<const int8_t*>(out);
  const int8_t* tf = reinterpret_cast<const int8_t*>(golden);
  DiffStats s{n, 0, 0, 0, 0, 0, 0, 0};
  size_t i = 0;
  if ((((uintptr_t)hw | (uintptr_t)tf) & 7) == 0) {
    while (i + 8 <= n) {
      if (*reinterpret_cast<const uint64_t*>(hw + i) == *reinterpret_cast<const uint64_t*>(tf + i)) {
        s.d0 += 8;
        i += 8;
        continue;
      }
      for (size_t k = 0; k < 8; ++k, ++i) {
        const int d = std::abs(static_cast<int>(hw[i]) - static_cast<int>(tf[i]));
        if (d == 0) ++s.d0;
        else if (d == 1) ++s.d1;
        else if (d == 2) ++s.d2;
        else if (d == 3) ++s.d3;
        else ++s.gt3;
        s.max_diff = std::max(s.max_diff, d);
        s.sum += static_cast<uint64_t>(d);
      }
    }
  }
  for (; i < n; ++i) {
    const int d = std::abs(static_cast<int>(hw[i]) - static_cast<int>(tf[i]));
    if (d == 0) ++s.d0;
    else if (d == 1) ++s.d1;
    else if (d == 2) ++s.d2;
    else if (d == 3) ++s.d3;
    else ++s.gt3;
    s.max_diff = std::max(s.max_diff, d);
    s.sum += static_cast<uint64_t>(d);
  }
  return s;
}

// Same rule as the [Hardware Test] verdict in verifyOutput().
inline const char* classifyDiff(const DiffStats& s) {
  if (s.n <= 64) {
    if (s.max_diff == 0) return "PERFECT_MATCH";
    if (s.max_diff <= 2 && s.gt3 == 0) return "ACCEPTABLE_MATCH";
    return "FAILED";
  }
  if (s.gt3 == 0 && s.max_diff <= 2) return "PERFECT_MATCH";
  return s.gt3 <= 8 ? "ACCEPTABLE_MATCH" : "FAILED";
}

#ifdef NEON_GRAPH_VERIFY
struct FragGoldenEntry {
  uint32_t src;
  uint32_t offset;
  uint32_t bytes;
};
using FragGolden = FragGoldenEntry;

struct FragGoldenHeader {
  char magic[4]; // 'F', 'G', 'L', 'D'
  uint32_t count;
  FragGoldenEntry entries[1];
};

static const FragGolden* findFragGolden(const uint8_t* base, size_t total_size, uint32_t src) {
  if (total_size < 8 || !base) return nullptr;
  const auto* hdr = reinterpret_cast<const FragGoldenHeader*>(base);
  if (hdr->magic[0] != 'F' || hdr->magic[1] != 'G' || hdr->magic[2] != 'L' || hdr->magic[3] != 'D') return nullptr;
  for (uint32_t i = 0; i < hdr->count; ++i) {
    if (hdr->entries[i].src == src) {
      if (static_cast<size_t>(hdr->entries[i].offset) + hdr->entries[i].bytes <= total_size) {
        return &hdr->entries[i];
      }
      return nullptr;
    }
  }
  return nullptr;
}

static inline const uint8_t* fragGoldenData(const uint8_t* base, const FragGolden* g) {
  return base + g->offset;
}
#endif

// Per-fragment UART report; for single-program models also the per-op
// SA/OBP/STALL table that op_verifier.py parses.
class FirmwareObserver final : public GraphObserver {
 public:
  FirmwareObserver(NPUV4Runtime& rt, uint32_t num_fragments, bool per_op_allowed, const FirmwareImage* img = nullptr)
      : rt_(rt), n_(num_fragments), per_op_allowed_(per_op_allowed), img_(img), dma_profiler_(&rt) {
    if (per_op_allowed_) { profiler_.enable(); dma_profiler_.enable(); }
  }
  MeasuredProfiler& profiler() { return profiler_; }
  DMAProfiler& dmaProfiler() { return dma_profiler_; }

  void onFragmentBegin(uint32_t idx, const GraphFragment& f, const NPUModel& m) override {
    fw_put_u32("[Graph] Fragment ", idx + 1, "");
    fw_put_u32("/", n_, "");
    fw_put_u32(" src=", f.source_index, "");
    fw_put_u32(" ops=", m.num_ops(), "\r\n");
    report_ = per_op_allowed_ && m.ops.size() <= 128;   // same heap guard as before
    if (report_) buildStaticReport(m);
    rt_.snapPerf(acc0_);
    cyc0_ = readCsrPair(false);
    ret0_ = readCsrPair(true);
    for (uint32_t& c : mix_) c = 0;
    for (const auto& op : m.ops) {           // static instruction mix of this fragment's NSM
      switch (op.opcode) {
        case NeonOpcode::CONV2D:        ++mix_[kConv2d]; break;
        case NeonOpcode::FC:            ++mix_[kFc]; break;
        case NeonOpcode::DMA_READ:      ++mix_[kDmaRd]; break;
        case NeonOpcode::DMA_WRITE:     ++mix_[kDmaWr]; break;
        case NeonOpcode::NATIVE_CONFIG: ++mix_[kNativeCfg]; break;
        case NeonOpcode::OBP_CONFIG:    ++mix_[kObpCfg]; break;
        case NeonOpcode::GEMM_FUSED:    ++mix_[kGemm]; break;
        case NeonOpcode::ELEM_WISE:     ++mix_[kElem]; break;
        case NeonOpcode::LAYERNORM:     ++mix_[kLn]; break;
        case NeonOpcode::FUSED_ATTN:    ++mix_[kAttn]; break;
        case NeonOpcode::ADD: case NeonOpcode::MUL:
        case NeonOpcode::SUB: case NeonOpcode::SUM: ++mix_[kSwElt]; break;
        case NeonOpcode::LOOP_BEGIN:    ++mix_[kLoop]; break;
        case NeonOpcode::HAS_CONV2D:    ++mix_[kHasConv]; break;
        case NeonOpcode::HAS_ELEMWISE:  ++mix_[kHasElem]; break;
        case NeonOpcode::HAS_LAYERNORM: ++mix_[kHasLn]; break;
        case NeonOpcode::HAS_ATTN:      ++mix_[kHasAttn]; break;
        case NeonOpcode::HAS_DMA:       ++mix_[kHasDma]; break;
        case NeonOpcode::CD_PROGRAM:    ++mix_[kCdProg]; break;
        case NeonOpcode::CPU_FALLBACK: {
          ++mix_[kFb];
          const auto* fb = static_cast<const NeonCPUFallbackInstr*>(op.instr_ptr);
          switch (fb ? fb->fallback_id : 0u) {
            case NEON_CPU_FALLBACK_IM2COL:    ++mix_[kFbIm2col]; break;
            case NEON_CPU_FALLBACK_DW_IM2COL: ++mix_[kFbDwIm2col]; break;
            case NEON_CPU_FALLBACK_TRANSPOSE: ++mix_[kFbTranspose]; break;
            case NEON_CPU_FALLBACK_SLICE:     ++mix_[kFbSlice]; break;
            case NEON_CPU_FALLBACK_STRIDED_SLICE: ++mix_[kFbSlice]; break;
            case NEON_CPU_FALLBACK_CONCAT:    ++mix_[kFbConcat]; break;
            case NEON_CPU_FALLBACK_PAD:       ++mix_[kFbPad]; break;
            case NEON_CPU_FALLBACK_RESIZE_NN: ++mix_[kFbResize]; break;
            case NEON_CPU_FALLBACK_MAXPOOL:   ++mix_[kFbMaxpool]; break;
            case NEON_CPU_FALLBACK_LUT:       ++mix_[kFbLut]; break;
            case NEON_CPU_FALLBACK_SOFTMAX:   ++mix_[kFbSoftmax]; break;
            default:                          ++mix_[kFbOther]; break;
          }
          break;
        }
        default: break;
      }
    }
  }

  void onFragmentEnd(uint32_t idx, const GraphFragment& f, const NPUModel& m,
                     NPUDriverStatus st, const uint8_t* out, size_t bytes) override {
    NPUV4Runtime::PerfAccum a1;
    rt_.snapPerf(a1);
    const uint64_t c0 = acc0_.v[NPUV4Runtime::kPerfTotal];
    const uint64_t c1 = a1.v[NPUV4Runtime::kPerfTotal];
    fw_put_u32("[Graph] Fragment ", idx + 1, " done");
    fw_put_u32(" status=", static_cast<uint32_t>(st), "");
    fw_put_u32(" npu_cycles=", static_cast<uint32_t>(c1 - c0), "\r\n");   // totals are monotonic
    {
      static const char* const kMixKeys[kMixCount] = {
        "n_conv2d", "n_fc", "n_dma_rd", "n_dma_wr", "n_native_cfg", "n_obp_cfg", "n_gemm", "n_elem", "n_ln",
        "n_attn", "n_sw_eltwise", "n_loop", "n_fb", "fb_im2col", "fb_dw_im2col", "fb_transpose", "fb_slice",
        "fb_concat", "fb_pad", "fb_resize", "fb_maxpool", "fb_lut", "fb_softmax", "fb_other",
        "n_has_conv", "n_has_elem", "n_has_ln", "n_has_attn", "n_has_dma", "n_cd_prog"};
      char line[1024];
      char* p = line;
      const char* end = line + sizeof(line) - 3;
      const char* tag = "[GraphMetrics]";
      while (*tag) *p++ = *tag++;
      kvU64(p, end, "frag", idx);
      kvU64(p, end, "src", f.source_index);
      kvU64(p, end, "status", static_cast<uint32_t>(st));
      kvU64(p, end, "ops", m.num_ops());
      kvU64(p, end, "out_bytes", bytes);
      kvU64(p, end, "cpu_cycles", readCsrPair(false) - cyc0_);
      kvU64(p, end, "cpu_instret", readCsrPair(true) - ret0_);
      kvU64(p, end, "native_jobs", a1.native_jobs - acc0_.native_jobs);
      kvU64(p, end, "rich_jobs", a1.rich_jobs - acc0_.rich_jobs);
      kvU64(p, end, "hw_jobs", a1.hw_jobs - acc0_.hw_jobs);
      kvU64(p, end, "stage_jobs", a1.stage_jobs - acc0_.stage_jobs);
      const bool rich_ran = a1.rich_jobs != acc0_.rich_jobs;
      for (uint32_t i = 0; i < NPUV4Runtime::kPerfCount; ++i) {
        // Fragment totals = difference of two monotonic snapshots. RICH_M/K/N are the last
        // rich job's shape, so they are reported only for fragments that ran one.
        const bool shape = i == NPUV4Runtime::kPerfRichM || i == NPUV4Runtime::kPerfRichK ||
                           i == NPUV4Runtime::kPerfRichN;
        kvU64(p, end, kPerfKeys[i], shape ? (rich_ran ? a1.v[i] : 0) : a1.v[i] - acc0_.v[i]);
      }
      for (uint32_t i = 0; i < kMixCount; ++i) kvU64(p, end, kMixKeys[i], mix_[i]);
      *p++ = '\r'; *p++ = '\n'; *p = '\0';
      fw_puts(line);
    }
#if defined(NEON_GRAPH_TRACE) || defined(NEON_GRAPH_VERIFY) || defined(NEON_GRAPH_DUMP)
    if (st == NPUDriverStatus::OK && out) {
      rt_.syncOutputToSystemRam(out, bytes);
    }
#endif
#ifdef NEON_GRAPH_TRACE
    if (st == NPUDriverStatus::OK && out) {
      fw_put_u32("[GraphTrace] frag=", idx, "");
      fw_put_u32(" src=", f.source_index, "");
      fw_put_u32(" bytes=", static_cast<uint32_t>(bytes), "");
      fw_put_u32(" fnv1a=", fnv1a32(out, bytes), "\r\n");
    }
#endif
#ifdef NEON_GRAPH_VERIFY
    if (st == NPUDriverStatus::OK && out && img_ && img_->frag_golden) {
      if (const FragGolden* g = findFragGolden(img_->frag_golden, img_->frag_golden_size, f.source_index); g && g->bytes == bytes) {
        const DiffStats s = diffStats(out, fragGoldenData(img_->frag_golden, g), bytes);
        fw_put_u32("[GraphVerify] frag=", idx, "");
        fw_put_u32(" src=", f.source_index, "");
        fw_put_u32(" n=", static_cast<uint32_t>(s.n), "");
        fw_put_u32(" d0=", static_cast<uint32_t>(s.d0), "");
        fw_put_u32(" d1=", static_cast<uint32_t>(s.d1), "");
        fw_put_u32(" d2=", static_cast<uint32_t>(s.d2), "");
        fw_put_u32(" d3=", static_cast<uint32_t>(s.d3), "");
        fw_put_u32(" gt3=", static_cast<uint32_t>(s.gt3), "");
        fw_put_u32(" max=", static_cast<uint32_t>(s.max_diff), "");
        fw_put_u32(" sum=", static_cast<uint32_t>(s.sum), "");
        fw_puts(" verdict="); fw_puts(classifyDiff(s)); fw_puts("\r\n");
      }
    }
#endif
#ifdef NEON_GRAPH_DUMP
    if (st == NPUDriverStatus::OK && out) {         // host: SCRATCH/v47enc/zpfix/parse_dump.py
      static const char kHex[] = "0123456789abcdef";
      char hex[2 * 64 + 3];
      for (size_t o = 0; o < bytes; o += 64) {
        const size_t n = bytes - o < 64 ? bytes - o : 64;
        for (size_t i = 0; i < n; ++i) {
          hex[2 * i] = kHex[out[o + i] >> 4];
          hex[2 * i + 1] = kHex[out[o + i] & 15u];
        }
        hex[2 * n] = '\r'; hex[2 * n + 1] = '\n'; hex[2 * n + 2] = '\0';
        fw_put_u32("[GraphDump] frag=", idx, "");
        fw_put_u32(" off=", static_cast<uint32_t>(o), " ");
        fw_puts(hex);
      }
    }
#endif
#if !defined(NEON_GRAPH_TRACE) && !defined(NEON_GRAPH_VERIFY) && !defined(NEON_GRAPH_DUMP)
    (void)f; (void)out; (void)bytes;
#endif
    if (report_ && st == NPUDriverStatus::OK) printPerOpReport();
  }

 private:
  NPUV4Runtime::PerfAccum acc0_{};
  uint64_t cyc0_ = 0, ret0_ = 0;
  enum Mix { kConv2d, kFc, kDmaRd, kDmaWr, kNativeCfg, kObpCfg, kGemm, kElem, kLn, kAttn, kSwElt, kLoop,
             kFb, kFbIm2col, kFbDwIm2col, kFbTranspose, kFbSlice, kFbConcat, kFbPad, kFbResize, kFbMaxpool,
             kFbLut, kFbSoftmax, kFbOther, kHasConv, kHasElem, kHasLn, kHasAttn, kHasDma, kCdProg, kMixCount };
  uint32_t mix_[kMixCount] = {};

  void buildStaticReport(const NPUModel& m) {
    op_shapes_.clear();
    for (const auto& op : m.ops) {
      OpShape s{};
      s.op_index = op.index;
      s.opcode   = op.opcode;
      s.op_name  = op.name.empty() ? ("op_" + std::to_string(op.index)) : op.name;
      if (op.input_tensor_idx < m.tensors.size()) {
        const auto& td = m.tensors[op.input_tensor_idx];
        s.input_n = td.dims[0] > 0 ? td.dims[0] : 1;
        s.input_h = td.dims[1] > 0 ? td.dims[1] : 1;
        s.input_w = td.dims[2] > 0 ? td.dims[2] : 1;
        s.input_c = td.dims[3] > 0 ? td.dims[3] : 1;
        s.element_count = s.input_n * s.input_h * s.input_w * s.input_c;
        s.dtype = td.dtype;
      } else {
        s.input_n = s.input_h = s.input_w = s.input_c = 1;
        s.element_count = 1;
        s.dtype = NeonDtype::INT8;
      }
      if (op.output_tensor_idx < m.tensors.size()) {
        const auto& td = m.tensors[op.output_tensor_idx];
        s.channels_out = td.dims[3] > 0 ? td.dims[3] : 1;
        s.output_size  = td.dims[3] > 0 ? td.dims[3] : 1;
      }
      op_shapes_.push_back(s);
    }
    StaticAnalyzer static_analyser(&rt_, &rt_);
    static_r_ = static_analyser.analyse(op_shapes_, "vp_fx1_v2.0");
  }

  void printPerOpReport() {
    ModelPerfReport rt_report = profiler_.buildReport(
        &rt_,                        // DeviceTarget
        &rt_,                        // NPUComponent
        "vp_fx1_v2.0",               // model_name label
        /*lane=*/255, /*lane_rows=*/0,
        /*shapes=*/&op_shapes_,
        /*static_r=*/&static_r_);

    fw_puts("\r\n  -- Per-op counter percentages (x10 = tenths of a %%) --\r\n");
    for (const auto &L : rt_report.layers) {
      fw_puts("  op: ");
      fw_puts(L.op_name.c_str());
      fw_put_u32("  cycles=", static_cast<uint32_t>(L.actual_cycles), "");
      fw_put_u32("  SA%x10=", static_cast<uint32_t>(L.sa_cycles_pct * 10.f), "");
      fw_put_u32("  OBP%x10=", static_cast<uint32_t>(L.obp_cycles_pct * 10.f), "");
      fw_put_u32("  STALL%x10=", static_cast<uint32_t>(L.stall_ratio_pct * 10.f), "");
      fw_put_u32("  MACeff%x10=", L.mac_efficiency_pct > 0.f ? static_cast<uint32_t>(L.mac_efficiency_pct * 10.f) : 0u, "");
      fw_put_u32("  est_ms_x1000=", L.estimated_ms > 0.f ? static_cast<uint32_t>(L.estimated_ms * 1000.f) : 0u, "");
      fw_put_u32("  act_ms_x1000=", L.actual_ms > 0.f ? static_cast<uint32_t>(L.actual_ms * 1000.f) : 0u, "\r\n");
      fw_put_u32("  MACengine%x10=", L.mac_engine_cycles_pct > 0.f ? static_cast<uint32_t>(L.mac_engine_cycles_pct * 10.f) : 0u, "");
      fw_put_u32("  DMAengine%x10=", L.dma_engine_cycles_pct > 0.f ? static_cast<uint32_t>(L.dma_engine_cycles_pct * 10.f) : 0u, "");
      fw_put_u32("  ACTengine%x10=", L.act_engine_cycles_pct > 0.f ? static_cast<uint32_t>(L.act_engine_cycles_pct * 10.f) : 0u, "");
      fw_put_u32("  POOLengine%x10=", L.pool_engine_cycles_pct > 0.f ? static_cast<uint32_t>(L.pool_engine_cycles_pct * 10.f) : 0u, "");
      fw_put_u32("  REDengine%x10=", L.red_engine_cycles_pct > 0.f ? static_cast<uint32_t>(L.red_engine_cycles_pct * 10.f) : 0u, "\r\n");
    }

    fw_put_u32("\r\n  -- est_ms_measured_subset_x1000=",
                 rt_report.estimated_ms_measured_subset > 0.f ? static_cast<uint32_t>(rt_report.estimated_ms_measured_subset * 1000.f) : 0u, "");
    fw_put_u32("  total_actual_ms_x1000=",
                 rt_report.total_actual_ms > 0.f ? static_cast<uint32_t>(rt_report.total_actual_ms * 1000.f) : 0u, "\r\n");
  }

  NPUV4Runtime& rt_;
  uint32_t n_;
  bool per_op_allowed_;
  const FirmwareImage* img_ = nullptr;
  bool report_ = false;
  uint64_t c0_ = 0;
  MeasuredProfiler profiler_;
  DMAProfiler dma_profiler_;
  std::vector<OpShape> op_shapes_;
  ModelPerfReport static_r_;
};

// Verdict logic and log strings are a parsed interface (op_verifier.py,
// graph_e2e.py): keep them byte-identical to the old non-segment branch.
static bool verifyOutput(const uint8_t* out, size_t out_size, const uint8_t* golden, size_t golden_size, bool final_line = true) {
  const int8_t* hw = reinterpret_cast<const int8_t*>(out);
  const int8_t* tf = reinterpret_cast<const int8_t*>(golden);
  const size_t verify_size = (out_size > 0 && out_size < golden_size) ? out_size : golden_size;

  fw_puts("[Firmware] Verifying full image output against TFLite reference...\r\n");
  fw_put_u32("  -> Verify size: ", static_cast<uint32_t>(verify_size), " bytes\r\n");
  if (verify_size == 0 || !golden) {
    fw_puts("[Hardware Test] NO_GOLDEN (golden_size=0)\r\n");
    if (final_line) {
      fw_puts("[Firmware] Execution Complete — Firmware FAIL\r\n");
    }
    return false;
  }

  fw_puts("  -> Sample outputs HW vs TF:\r\n");
  for (size_t i = 0; i < std::min<size_t>(64, verify_size); ++i) {
    fw_put_i32("    i=", static_cast<int32_t>(i), "");
    fw_put_i32(" HW=", static_cast<int32_t>(hw[i]), "");
    fw_put_i32(" TF=", static_cast<int32_t>(tf[i]), "\r\n");
  }

  const DiffStats s = diffStats(out, golden, verify_size);
  if (s.gt3 > 0) {
    size_t mismatch = 0;
    for (size_t i = 0; i < verify_size && mismatch < 30; ++i) {
      const int diff = std::abs(static_cast<int>(hw[i]) - static_cast<int>(tf[i]));
      if (diff > 3) {
        fw_put_i32("  [MISMATCH] i=", (int32_t)i, "");
        fw_put_i32(" hw=", (int32_t)hw[i], "");
        fw_put_i32(" tf=", (int32_t)tf[i], "\r\n");
        ++mismatch;
      }
    }
  }

  fw_put_u32("  -> Diff == 0 count (Bit-exact): ", static_cast<uint32_t>(s.d0), "\r\n");
  fw_put_u32("  -> Diff == 1 count            : ", static_cast<uint32_t>(s.d1), "\r\n");
  fw_put_u32("  -> Diff == 2 count            : ", static_cast<uint32_t>(s.d2), "\r\n");
  fw_put_u32("  -> Diff == 3 count            : ", static_cast<uint32_t>(s.d3), "\r\n");
  fw_put_u32("  -> Diff >  3 count (Mismatch) : ", static_cast<uint32_t>(s.gt3), "\r\n");
  fw_put_u32("  -> Max Abs Diff               : ", static_cast<uint32_t>(s.max_diff), "\r\n");
  fw_put_u32("  -> Mean Abs Diff              : ", static_cast<uint32_t>(s.sum / verify_size), "\r\n");
  fw_put_u32("  -> Mean Abs Diff x1000        : ", static_cast<uint32_t>((s.sum * 1000) / verify_size), "\r\n");
  fw_put_u32("  -> Mismatch Count             : ", static_cast<uint32_t>(s.gt3), "\r\n");

  const char* verdict = classifyDiff(s);
  bool ok = (std::strcmp(verdict, "FAILED") != 0);
  if (verify_size <= 64) {
    fw_puts(std::strcmp(verdict, "PERFECT_MATCH") == 0
               ? "[Hardware Test] PERFECT MATCH (Bit-exact)\r\n"
               : (ok ? "[Hardware Test] ACCEPTABLE MATCH\r\n"
                     : "[Hardware Test] FAILED (Small tensor strict check failed)\r\n"));
  } else if (std::strcmp(verdict, "PERFECT_MATCH") == 0) {
    fw_puts("[Hardware Test] PERFECT MATCH\r\n");
  } else if (std::strcmp(verdict, "ACCEPTABLE_MATCH") == 0) {
    fw_puts("[Hardware Test] ACCEPTABLE MATCH\r\n");
  } else {
    fw_puts("[Hardware Test] FAILED\r\n");
  }
  if (final_line) {
    fw_puts(ok ? "[Firmware] Execution Complete — Firmware PASS\r\n"
               : "[Firmware] Execution Complete — Firmware FAIL\r\n");
  }
  return ok;
}

#ifdef NEON_GRAPH_RELEASE
// Platform side of the runtime weight release (PLAN_RUNTIME_WEIGHT_RELEASE.md). The model buffer is the
// DRAM image of the model (BLOB region). Each released block is dead: with NEON_GRAPH_RELEASE_POISON it is
// overwritten with 0xA5 -- exactly what a new owner of that DRAM would do -- so a fragment that still read it
// would change its [GraphTrace] hash. Freed ranges are kept in a coalescing table (the stand-in for a DRAM
// allocator) to report the largest reusable contiguous range. Called by GraphRunner after heap_release():
// no heap allocation here. One "[GraphMem] release" line per block; payload_plan.py --check-log parses them.
class PayloadReleaseTracker {
 public:
  void begin(const uint8_t* base, uint64_t total) {
    base_ = base; total_ = total; resident_ = total; n_ranges_ = 0;
    released_ = 0; blocks_ = 0; area_ = 0; t0_ = t_last_ = fw_cycles();
  }
  static void cb(void* user, uint32_t after, uint32_t kind, const uint8_t* p, size_t n) {
    static_cast<PayloadReleaseTracker*>(user)->onRelease(after, kind, p, n);
  }
  void finish() {
    const uint64_t now = fw_cycles();
    area_ += resident_ * (now - t_last_);
    const uint64_t span = now - t0_;
    const uint64_t permille = (span && total_) ? area_ / span * 1000u / total_ : 0;
    fw_put_u32("[GraphMem] summary payload_bytes=", static_cast<uint32_t>(total_), "");
    fw_put_u32(" released_bytes=", static_cast<uint32_t>(released_), "");
    fw_put_u32(" resident_bytes=", static_cast<uint32_t>(resident_), "");
    fw_put_u32(" blocks=", blocks_, "");
    fw_put_u32(" largest_free=", static_cast<uint32_t>(largestFree()), "");
    fw_put_u32(" avg_resident_permille=", static_cast<uint32_t>(permille), "\r\n");
  }

 private:
  struct Range { uint64_t off, size; };
  static constexpr uint32_t kMaxRanges = 512;   // > blocks of yolov8m (157); adjacent blocks coalesce anyway

  void onRelease(uint32_t after, uint32_t kind, const uint8_t* p, size_t n) {
    const uint64_t now = fw_cycles();
    area_ += resident_ * (now - t_last_);        // byte x cycles at the residency that just ended
    t_last_ = now;
    resident_ -= n; released_ += n; ++blocks_;
#ifdef NEON_GRAPH_RELEASE_POISON
    std::memset(const_cast<uint8_t*>(p), 0xA5, n);
#endif
    addFree(static_cast<uint64_t>(p - base_), n);
    fw_put_i32("[GraphMem] release after=", after == 0xFFFFFFFFu ? -1 : static_cast<int32_t>(after), "");
    fw_put_u32(" kind=", kind, "");
    fw_put_u32(" off=", static_cast<uint32_t>(p - base_), "");
    fw_put_u32(" bytes=", static_cast<uint32_t>(n), "");
    fw_put_u32(" resident=", static_cast<uint32_t>(resident_), "");
    fw_put_u32(" largest_free=", static_cast<uint32_t>(largestFree()), "\r\n");
  }
  void addFree(uint64_t off, uint64_t size) {     // sorted insert, merge with both neighbours
    uint32_t i = 0;
    while (i < n_ranges_ && ranges_[i].off < off) ++i;
    const bool left  = i > 0 && ranges_[i - 1].off + ranges_[i - 1].size == off;
    const bool right = i < n_ranges_ && off + size == ranges_[i].off;
    if (left && right) {
      ranges_[i - 1].size += size + ranges_[i].size;
      for (uint32_t k = i; k + 1 < n_ranges_; ++k) ranges_[k] = ranges_[k + 1];
      --n_ranges_;
    } else if (left) {
      ranges_[i - 1].size += size;
    } else if (right) {
      ranges_[i].off = off; ranges_[i].size += size;
    } else if (n_ranges_ < kMaxRanges) {
      for (uint32_t k = n_ranges_; k > i; --k) ranges_[k] = ranges_[k - 1];
      ranges_[i] = {off, size};
      ++n_ranges_;
    }                                             // table full: the range is still released, just not tracked
  }
  uint64_t largestFree() const {
    uint64_t m = 0;
    for (uint32_t i = 0; i < n_ranges_; ++i) m = std::max(m, ranges_[i].size);
    return m;
  }

  const uint8_t* base_ = nullptr;
  uint64_t total_ = 0, resident_ = 0, released_ = 0, area_ = 0, t0_ = 0, t_last_ = 0;
  uint32_t blocks_ = 0, n_ranges_ = 0;
  Range ranges_[kMaxRanges];
};
#endif

// 1-D int8 view of `bytes` device-reachable bytes (Open ABI I/O descriptor).
static DLTensor byteTensor(void* data, int64_t* shape) {
  DLTensor t;
  std::memset(&t, 0, sizeof(t));
  t.data = data;
  t.device.device_type = kDLCPU;
  t.device.device_id = 0;
  t.ndim = 1;
  t.dtype.code = static_cast<uint8_t>(kDLInt);
  t.dtype.bits = 8;
  t.dtype.lanes = 1;
  t.shape = shape;
  t.strides = nullptr;
  t.byte_offset = 0;
  return t;
}

} // namespace

int neon_firmware_eval(NPUV4Runtime& runtime, const FirmwareImage& img) {
  fw_puts("=======================================================\r\n");
  if (img.banner) {
    if (std::strstr(img.banner, "Neon Studio")) {
      fw_puts(img.banner);
    } else {
      fw_puts("   Neon Studio ");
      fw_puts(img.banner);
      fw_puts(" Bare-metal Firmware Init\r\n");
    }
  } else {
    fw_puts("   Neon Studio VP_FX1_V2.0 Bare-metal Firmware Init\r\n");
  }
  fw_puts("=======================================================\r\n");

#if defined(NPU_DISPATCH_RICH)
  fw_puts("[Firmware] Dispatch mode: RICH\r\n");
#else
  fw_puts("[Firmware] Dispatch mode: NATIVE\r\n");
#endif

  const uint8_t* model_buf = img.model;
  const size_t model_size = img.model_size;
  fw_put_u32("[Firmware] Embedded model size = ", static_cast<uint32_t>(model_size), " bytes\r\n");

  static const uint32_t kInputOffsets[] = {
#ifdef NPU_INPUT_OFFSETS
      NPU_INPUT_OFFSETS
#else
      0u
#endif
  };
  static constexpr uint32_t kInputCount =
#ifdef NPU_INPUT_COUNT
      NPU_INPUT_COUNT;
#else
      1u;
#endif

  static NeonPlatform platform{&runtime, &runtime, &runtime};
  NeonGraphHandle graph = nullptr;
  if (NeonGraphLoad(model_buf, model_size, &platform, kInputCount, &graph) != 0) {
    fw_puts("[Firmware] ERROR: GraphLoader::loadFromMemory failed!\r\n");
    fw_puts("  -> "); fw_puts(NeonRuntimeGetLastError()); fw_puts("\r\n");
    fw_puts("[Firmware] Execution Complete — Firmware FAIL\r\n");
    return 1;
  }
  NeonGraphInfo info;
  std::memset(&info, 0, sizeof(info));
  info.struct_size = sizeof(info);
  NeonGraphGetInfo(graph, &info);
  fw_put_u32("[Firmware] Graph fragments : ", static_cast<uint32_t>(info.num_fragments), "\r\n");
  fw_put_u32("  -> Tensors           : ", static_cast<uint32_t>(info.num_tensors), "\r\n");
  fw_put_u32("  -> Inputs / Outputs  : ", static_cast<uint32_t>(info.num_inputs), "");
  fw_put_u32(" / ", static_cast<uint32_t>(info.num_outputs), "\r\n");
  fw_put_u32("  -> Arena bytes       : ", static_cast<uint32_t>(info.arena_bytes), "\r\n");
  fw_put_u32("  -> Max scratch bytes : ", static_cast<uint32_t>(info.scratch_bytes), "\r\n");

  // Graph inputs live in the SoC raw-input window, outputs in the ISP-output window.
  const uint32_t n_in = static_cast<uint32_t>(info.num_inputs);
  const uint32_t n_out = static_cast<uint32_t>(info.num_outputs);
  if (n_in > NEON_GRAPH_MAX_FRAG_INPUTS || n_out > NEON_GRAPH_MAX_FRAG_INPUTS) {
    fw_puts("[Firmware] ERROR: too many graph inputs/outputs\r\n");
    NeonGraphFree(graph);
    return 1;
  }
  size_t in_bytes[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  size_t out_bytes[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  for (uint32_t i = 0; i < n_in; ++i) NeonGraphGetIOBytes(graph, 0, static_cast<int32_t>(i), &in_bytes[i]);
  for (uint32_t i = 0; i < n_out; ++i) NeonGraphGetIOBytes(graph, 1, static_cast<int32_t>(i), &out_bytes[i]);

  uint8_t* in_base = reinterpret_cast<uint8_t*>(CDC_RAW_IN0_BASE);
  size_t in_copy_size = img.input_size;
  if (in_copy_size > CDC_RAW_IN0_SIZE) in_copy_size = CDC_RAW_IN0_SIZE;
  fw_puts("[Firmware] Copying test_input.bin to DRAM input buffer...\r\n");
  fw_put_u32("  -> Copy size: ", static_cast<uint32_t>(in_copy_size), " bytes\r\n");
  if (img.input && in_copy_size > 0) {
    std::memcpy(in_base, img.input, in_copy_size);
  }

  if (!info.single_program) {
    size_t need = 0;
    for (uint32_t i = 0; i < n_in; ++i) need += in_bytes[i];
    if (in_copy_size != need) {
      fw_put_u32("[Firmware] ERROR: test_input.bin is ", static_cast<uint32_t>(in_copy_size), "");
      fw_put_u32(" B, graph inputs need ", static_cast<uint32_t>(need), " B\r\n");
      fw_puts("[Firmware] Execution Complete — Firmware FAIL\r\n");
      NeonGraphFree(graph);
      return 1;
    }
  }

  void* out_ptrs[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  int64_t in_shape[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  int64_t out_shape[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  DLTensor in_t[NEON_GRAPH_MAX_FRAG_INPUTS];
  DLTensor out_t[NEON_GRAPH_MAX_FRAG_INPUTS];
  const DLTensor* in_list[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  DLTensor* out_list[NEON_GRAPH_MAX_FRAG_INPUTS] = {};
  size_t off = 0;
  for (uint32_t i = 0; i < n_in; ++i) {
    // single-program: INPUT_OFFSETS (op_verifier); graph: inputs packed back to back
    const size_t o = info.single_program ? kInputOffsets[i] : off;
    in_shape[i] = static_cast<int64_t>(in_bytes[i]);
    in_t[i] = byteTensor(in_base + o, &in_shape[i]);
    in_list[i] = &in_t[i];
    off = o + in_bytes[i];
  }
  off = 0;
  for (uint32_t i = 0; i < n_out; ++i) {
    out_ptrs[i] = reinterpret_cast<uint8_t*>(CDC_ISP_OUT0_BASE) + off;
    out_shape[i] = static_cast<int64_t>(out_bytes[i]);
    out_t[i] = byteTensor(out_ptrs[i], &out_shape[i]);
    out_list[i] = &out_t[i];
    off = (off + out_bytes[i] + 63u) & ~size_t(63);
  }

  FirmwareObserver observer(runtime, static_cast<uint32_t>(info.num_fragments),
                            /*per_op_allowed=*/info.single_program != 0, &img);
  NeonGraphSetObserver(graph, &observer);
  if (info.single_program) NeonGraphAttachProfilers(graph, &observer.profiler(), &observer.dmaProfiler());
#ifdef NEON_GRAPH_RELEASE
  static PayloadReleaseTracker release_tracker;   // static: no heap, ~8 KiB of .bss
  {
    NeonPayloadInfo pinfo;
    std::memset(&pinfo, 0, sizeof(pinfo));
    pinfo.struct_size = sizeof(pinfo);
    NeonGraphGetPayloadInfo(graph, &pinfo);
    release_tracker.begin(model_buf, pinfo.payload_bytes);
    NeonGraphSetPayloadRelease(graph, &PayloadReleaseTracker::cb, &release_tracker);
    fw_put_u32("[GraphMem] plan blocks=", pinfo.num_blocks, "");
    fw_put_u32(" payload_bytes=", static_cast<uint32_t>(pinfo.payload_bytes), "");
#ifdef NEON_GRAPH_RELEASE_POISON
    fw_puts(" poison=1\r\n");
#else
    fw_puts(" poison=0\r\n");
#endif
  }
#endif

  NeonGraphMemory mem;
  std::memset(&mem, 0, sizeof(mem));
  mem.struct_size = sizeof(mem);
  mem.arena = tensorArena();      mem.arena_bytes = tensorArenaBytes();
  mem.scratch = fw_scratch_arena();  mem.scratch_bytes = fw_scratch_arena_bytes();
  mem.heap_mark = heapMark;       mem.heap_release = heapRelease;

  int rc = NeonGraphPrepare(graph, &mem);
  if (rc == 0) rc = NeonGraphRun(graph, in_list, static_cast<int32_t>(n_in),
                                 out_list, static_cast<int32_t>(n_out));
#ifdef NEON_GRAPH_RELEASE
  release_tracker.finish();
#endif

  int result = 0;
  if (rc == 0) {
    for (uint32_t i = 0; i < n_out; ++i) {
      runtime.syncOutputToSystemRam(out_ptrs[i], out_bytes[i]);
    }
    if (runtime.cdBooted()) {
      const CdMmioStats& cs = runtime.cdExecutor().stats();
      fw_puts("[CpuDirect] tensor DMA: ");
      fw_puts(runtime.cdExecutor().opgen() ? "opgen" : "dma1d");
      fw_put_u64(", starts ", cs.starts, "");
      fw_put_u64(", soft resets ", cs.soft_resets, "");
      fw_put_u64(", reg writes ", cs.reg_writes, "");
      fw_put_u64(", polls ", cs.polls, "");
      fw_put_u64(", dma cmds ", cs.dma_cmds, "");
      fw_put_u64(", descriptors ", cs.opgen_cmds, "");
      fw_put_u64(", sync cmds ", cs.sync_cmds, "");
      fw_put_u64(", sync bytes ", cs.sync_bytes, "\r\n");
    }
    fw_puts("[Firmware] SUCCESS: Executor completed all tiles!\r\n");
    printPerfCounters(runtime);
    const uint8_t* golden = img.golden;
    const size_t golden_size = img.golden_size;
    const uint8_t* out0 = static_cast<const uint8_t*>(out_ptrs[0]);
    if (n_out == 1) {
      if (!verifyOutput(out0, out_bytes[0], golden, golden_size)) {
        result = 1;
      }
    } else {
      // Golden = all model outputs concatenated in TFLite output order (test_vector_gen),
      // which is the graph output order (graph_linker sorts by "model_output").
      size_t total = 0;
      for (uint32_t i = 0; i < n_out; ++i) total += out_bytes[i];
      bool all_ok = golden && golden_size == total;
      if (!all_ok) {
        fw_put_u32("[Firmware] ERROR: golden is ", static_cast<uint32_t>(golden_size), "");
        fw_put_u32(" B, graph outputs total ", static_cast<uint32_t>(total), " B\r\n");
        fw_puts("[Hardware Test] NO_GOLDEN (golden_size mismatch)\r\n");
        all_ok = false;
      } else {
        size_t goff = 0;
        for (uint32_t i = 0; i < n_out; ++i) {
          fw_put_u32("[Firmware] Output ", i, "");
          fw_put_u32(" bytes=", static_cast<uint32_t>(out_bytes[i]), "\r\n");
          const bool ok = verifyOutput(static_cast<const uint8_t*>(out_ptrs[i]), out_bytes[i],
                                       golden + goff, out_bytes[i], /*final_line=*/false);
          all_ok = all_ok && ok;
          goff += out_bytes[i];
        }
      }
      fw_puts(all_ok ? "[Firmware] Execution Complete — Firmware PASS\r\n"
                     : "[Firmware] Execution Complete — Firmware FAIL\r\n");
      if (!all_ok) result = 1;
    }
#ifdef NPU_DUMP_OUTPUT
    dump_output_b64(out0, out_bytes[0]);
#endif
  } else {
    fw_puts("[Firmware] ERROR: Executor run failed!\r\n");
    fw_puts("  -> "); fw_puts(NeonRuntimeGetLastError()); fw_puts("\r\n");
    fw_puts("[Firmware] Execution Complete — Firmware FAIL\r\n");
    result = 1;
  }

  NeonGraphFree(graph);
  return result;
}
