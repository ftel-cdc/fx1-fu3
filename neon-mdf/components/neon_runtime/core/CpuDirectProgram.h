// neon_studio/core/CpuDirectProgram.h
#pragma once
#include <cstdint>

enum class NeonOpcode : uint8_t;

// Magic on the first record of every CpuDirect program stream (little endian).
static constexpr uint32_t NEON_CDP_MAGIC = 0x31504443u; // "CDP1"

// Logical address spaces referenced by DMA / opgen records.
enum NeonCdpSpace : uint8_t {
  CDP_SPACE_LOCAL   = 0, // NPU internal address: 0x00000 A, 0x40000 B, 0x80000 C,
                         // 0x100000..0x140000 vbank0..2, 0x180000 sbank
  CDP_SPACE_CONST   = 1, // program constant area (weight_offset + const_offset + off)
  CDP_SPACE_STAGE   = 2, // runtime 256 KiB staging scratch (stage_base + off)
  CDP_SPACE_IN0     = 3, // primary input tensor  (in0_base  + off)
  CDP_SPACE_IN1     = 4, // secondary input tensor (in1_base + off; ADD/SUB/CONCAT)
  CDP_SPACE_OUT     = 5, // output tensor          (out_base + off)
  CDP_SPACE_ROWSTK  = 6, // ROWSTACK X' scratch buffer (rowstk_base + off)
};

// Opcodes of the compact CpuDirect program stream (32-bit word aligned).
enum NeonCdpOp : uint8_t {
  CDP_HEADER      = 0x00, // [op, ver=1, flags, rsv] [magic] [total_words] [rsv]
  CDP_SAURIA_CFG  = 0x01, // [op, keep_mask, rsv16] [29 x uint32 core words]
                          // Writes the 29 words to SAURIA+0x200/0x400/0x600/0x800,
                          // polls READY, issues soft reset if not the first start since
                          // NPU reset, writes START|keep_mask. Does NOT wait for DONE.
  CDP_SAURIA_WAIT = 0x02, // [op, 0, 0, 0] Polls SAURIA+0x00C bit0==1, writes 1 to clear.
  CDP_SAURIA_CLOSE= 0x03, // [op, 0, 0, 0] Writes the fixed 29 closing words (Z), soft
                          // resets, writes START|KEEP_A|KEEP_B|KEEP_C, waits SAURIA DONE.
  CDP_DMA_1D      = 0x10, // [op, src_space, dst_space, flags(bit0=write_zero)]
                          // [src_off] [dst_off] [btt]
                          // Runtime splits at 65536 B and runs polling 1-D DMA commands.
  CDP_PAD2D       = 0x11, // [op, src_space, dst_space, fill_u8]
                          // [src_off] [dst_off]
                          // [cnt01: n0|(n1<<16)] [cnt2_rowb: n2|(row_bytes<<16)]
                          // [rs1] [ws1] [rs2] [ws2]
                          // [pads: pad_l|(pad_r<<8)|(pad_t<<16)|(pad_b<<24)] [full_row]
                          // If opgen is present at runtime, emits one PAD2D descriptor;
                          // otherwise runtime expands to 1-D fill + row copies.
  CDP_COPY3       = 0x12, // [op, src_space, dst_space, 0]
                          // [src_off] [dst_off]
                          // [cnt01: n0|(n1<<16)] [cnt2] [row_bytes]
                          // [rs0] [ws0] [rs1] [ws1] [rs2] [ws2]
                          // If opgen is present, emits one 3-D COPY descriptor;
                          // otherwise runtime expands the 3-level loop into 1-D DMAs.
  CDP_UPSAMPLE    = 0x13, // [op, src_space, dst_space, scale_u8]
                          // [src_off] [dst_off] [C] [H] [W]
  CDP_GVU_LUT_RST = 0x20, // [op, 0, 0, 0] [lut_hash_lo] [lut_hash_hi]
                          // If runtime loaded_lut_hash != hash (and loaded_lut_hash != 0),
                          // writes GVU+0x008 = 1; updates loaded_lut_hash = hash.
  CDP_GVU_GEMM_GO = 0x21, // [op, bypass_act_u8, zp_i8_as_u8, 0]
                          // Writes GVU+0x00C = (zp<<8)|bypass, GVU+0x004 = 2, GVU+0x000 = 1.
  CDP_GVU_WAIT    = 0x22, // [op, 0, 0, 0] Polls GVU+0x000 bit1==1, writes 0xC to clear.
  CDP_GVU_REGS    = 0x23, // [op, n_pairs, wait_after_u8, 0] [n_pairs x (uint16 off, uint16 0, uint32 val)]
                          // Writes GVU+off = val for each pair (off < 0x38 enforced);
                          // if wait_after, polls GVU+0x000 bit1==1 and writes 0xC.
  CDP_HOST_FALLBACK = 0x30, // [op, kind, 0, 0] ... CPU reference kernel (e.g. 2-stage ADD when
                            // scales overflow 32-bit RESIDUAL, or NearestUpsample without opgen).
  CDP_DFC_LOAD    = 0x41, // [op, n_relocs, n, mode] VP1902 only: writes DFC shadow words
  CDP_DFC_START   = 0x42, // [op, 0, 0, 0] VP1902 only: starts loaded shadow image
  CDP_DFC_WAIT    = 0x43, // [op, 0, 0, 0] VP1902 only: polls DFC DONE and clears stale flags
  CDP_BASES       = 0x44, // [op, mask, kind, 0] [popcount(mask) x base] VP1902 whole-graph streams
  CDP_TRACE       = 0x45, // [op, space, 0, 0] [off] [len] [slot] VP1902 whole-graph streams
  CDP_END         = 0xFF, // [op, 0, 0, 0]
};

enum NeonCdHostKernel : uint8_t {
  CD_HOST_ADD2       = 1, // 2-stage ADD: [in0_off, in1_off, out_off, n, zpA, zpB, zpO, SA, SB, SO, sA, sB, sO]
  CD_HOST_UPSAMPLE2X = 2, // 2x nearest:  [in0_off, out_off, C, H, W]
  CD_HOST_ROWSTACK   = 3, // ROWSTACK X': [C, H, W, pt, pl, s, rp, J, Hq, Wp, len, izp]
  CD_HOST_LUT8       = 4, // i8 table:    [in0_off, out_off, n, lut_const_off]
  CD_HOST_PP_YOLOV8  = 5, // YOLOv8n post-process (VP1902 graph streams)
};

static constexpr uint8_t CD_KIND_GRAPH      = 6u;
static constexpr uint8_t CD_KIND_LUT_DIRECT = 7u;

#pragma pack(push, 1)
// 56-byte NSM instruction payload for opcode CD_PROGRAM (0x0B).
struct NeonCdProgramInstr {
  NeonOpcode opcode;       // 0x0B = CD_PROGRAM
  uint8_t  kind;           // 0=GEMM_FUSED, 1=ADD/SUB, 2=MAXPOOL, 3=COPY/CONCAT/SLICE, 4=UPSAMPLE, 5=SOFTMAX
  uint8_t  flags;          // bit0: uses_in1, bit1: uses_stage, bit2: uses_opgen, bit3: has_lut
  uint8_t  reserved0;
  uint64_t prog_offset;    // byte offset of CDP stream in weight section
  uint32_t prog_bytes;     // byte length of CDP stream
  uint64_t const_offset;   // byte offset of constant area in weight section (weights, bias preload, sbank, LUT, frames)
  uint32_t const_bytes;    // byte length of constant area (synced once to model DRAM)
  uint32_t in0_offset;     // byte offset in tensor arena
  uint32_t out_offset;     // byte offset in tensor arena
  uint32_t in1_offset;     // secondary input byte offset in tensor arena (if flags & 1)
  uint32_t in0_bytes;      // byte size of primary input tensor (for SYNC 1)
  uint32_t in1_bytes;      // byte size of secondary input tensor (for SYNC 1)
  uint32_t out_bytes;      // byte size of output tensor (for SYNC 2)
  uint32_t total_calls;    // diagnostic: SAURIA starts in this program
  uint32_t total_enables;  // diagnostic: GVU enables / runs in this program
};
#pragma pack(pop)

static_assert(sizeof(NeonCdProgramInstr) == 60, "NeonCdProgramInstr must be 60 bytes");
