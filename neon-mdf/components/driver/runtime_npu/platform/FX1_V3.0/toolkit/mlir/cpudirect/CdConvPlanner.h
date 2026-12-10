// neon_studio/device/VP_FX1_V2.0/toolkit/mlir/cpudirect/CdConvPlanner.h
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include "CdSauria.h"
#include "CdTarget.h"
#include "core/CpuDirectProgram.h"

namespace npu_mlir::cpudirect {

struct CdConvSpec {
  std::string name;
  uint32_t cin = 0, H = 0, W = 0;
  uint32_t cout = 0, oh = 0, ow = 0;
  uint32_t kh = 1, kw = 1, s = 1, dil = 1;
  uint32_t pt = 0, pl = 0, pb = 0, pr = 0;
  uint32_t cout_t = 32, cin_t = 32, h_t = 1, w_t = 32, y_used = 0;
  bool pad_tail = false;
  bool flat = false;
  int8_t zp_in = 0, zp_out = 0;
  bool has_act_lut = false;
  std::array<uint8_t, 256> act_lut{};
  // ROWSTACK / ROWPACK metadata (0 when not row-stacked):
  uint32_t rp = 0, Wq = 0, OH = 0, OW = 0;
  uint32_t orig_c = 0, orig_h = 0, orig_w = 0, orig_pt = 0, orig_pl = 0, orig_J = 0, orig_Hq = 0, orig_Wp = 0;
  int32_t  orig_izp = 0;
  // Already packed in SAURIA order by HasConvEmitter's weight packer:
  std::vector<int8_t> weights_sauria;
  std::vector<int32_t> bias;    // [cout], input ZP already folded
  std::vector<uint32_t> scale;  // [cout], signed int32 bit pattern
  std::vector<uint32_t> shift;  // [cout], right shift 0..63
};

struct CdPacket {
  uint16_t sramc_word; // row in SRAM-C (0..319)
  uint32_t lane_mask;  // active lanes (bit l = lane l valid)
  uint16_t ch_in_tile; // 0 .. xu-1
};

struct CdCallPlan {
  uint32_t c0, c1, xu, yu;
  uint32_t oy0, oy1, ox0, ox1, ht, wt, npos;
  int32_t  iy0, iy1, ix0, ix1;
  uint32_t part, cin_t;
  bool     cin_last, layer_last;
  uint32_t keep_mask; // kSauriaKeepA | kSauriaKeepB | kSauriaKeepC
  bool     load_A, load_B, load_C;
  CoreWords words;    // 29 words with oc_tile_last=false (closing call carries oc_tile_last)
  std::vector<CdPacket> packets; // non-empty iff cin_last
};

struct CdEnablePlan {
  std::vector<uint32_t> call_indices;
  std::vector<uint32_t> sbank_scales; // len = total_packets + 1 (last = 0)
  std::vector<uint8_t>  sbank_shifts; // len = total_packets + 1 (last = 0)
};

struct CdConvPlanResult {
  std::vector<CdCallPlan>   calls;
  std::vector<CdEnablePlan> enables;
  std::vector<uint32_t>     cdp_words;   // serialized CDP record stream
  std::vector<uint8_t>      const_area;  // weights + C preloads + sbank + LUT
  uint32_t total_calls   = 0;            // real + closing calls
  uint32_t total_enables = 0;
  bool     uses_stage    = false;
  bool     uses_opgen    = false;
};

// Plans the full convolution into a position-independent CDP stream and constant area.
bool planCdConv(const CdConvSpec &spec, bool use_opgen, bool prefetch,
                CdConvPlanResult &out, std::string &err);

} // namespace npu_mlir::cpudirect
