#ifndef VP1902_MODEL_PKG_H
#define VP1902_MODEL_PKG_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MDP2: Whole-Graph Relocated CDG1 Package for Huins VP1902 PL DDR4 (VP_MIRROR memory map).
 * Loaded at MODEL_DDR_BASE (0xDC000000..0xDEFFFFFF, 48 MiB). Remains 100% read-only immutable
 * during inference; dynamic input & 4-slot FIFO output ring redirection is applied via
 * Vp1902StepOverride entries in CpuDirectExecutor::GraphHooks::on_step(). */
#define VP1902_PKG_MAGIC             0x3250444Du  /* "MDP2" little-endian */
#define VP1902_PKG_VERSION           2u
#define VP1902_PKG_MAX_OUTPUTS       4u
#define VP1902_PKG_MAX_OVERRIDES     32u

#define VP1902_PKG_FLAG_HAS_POSTPROC  (1u << 0)
#define VP1902_PKG_FLAG_HAS_TRACE     (1u << 1)
#define VP1902_PKG_FLAG_GVU_LONG_READ (1u << 3) /* Matches CDG1 FLAG_GVU_LONG_READ (8): needs runtime gvu_read_max > 64 */

#define VP1902_INPUT_ENC_UINT8       1u
#define VP1902_INPUT_ENC_INT8_M128   2u

/* Dynamic per-step address override roles (zero-mutation of MODEL PL DDR4). */
#define VP1902_OVR_INPUT             1u  /* b->sp[space_idx] = input_nchw_bus_addr + addend */
#define VP1902_OVR_OUTPUT_0          2u  /* b->sp[space_idx] = out_bus_addr[0] + addend (cls) */
#define VP1902_OVR_OUTPUT_1          3u  /* b->sp[space_idx] = out_bus_addr[1] + addend (reg) */
#define VP1902_OVR_OUTPUT_2          4u  /* b->sp[space_idx] = out_bus_addr[2] + addend */
#define VP1902_OVR_OUTPUT_3          5u  /* b->sp[space_idx] = out_bus_addr[3] + addend */
#define VP1902_OVR_PP_OUT            6u  /* b->sp[space_idx] = pp_out_bus_addr + addend */

typedef struct {
    uint16_t step_idx;   /* 0-based CDP_BASES step index */
    uint8_t  space_idx;  /* 1..6 (CDP_SPACE_*) */
    uint8_t  role;       /* VP1902_OVR_* */
    uint32_t addend;     /* byte offset added to dynamic base */
} Vp1902StepOverride;

typedef struct {
    uint32_t magic;                                /* 0x00: VP1902_PKG_MAGIC ("MDP2") */
    uint32_t version;                              /* 0x04: VP1902_PKG_VERSION (2) */
    uint32_t total_bytes;                          /* 0x08: total package file bytes */
    uint32_t payload_crc32;                        /* 0x0C: IEEE CRC32 of bytes [16 .. total_bytes) */
    uint32_t flags;                                /* 0x10: VP1902_PKG_FLAG_* */
    uint32_t num_steps;                            /* 0x14: executed CDP_BASES steps (108 or 109) */
    uint32_t num_frags;                            /* 0x18: executed graph fragments (86 or 87) */
    uint32_t num_outputs;                          /* 0x1C: 2 (cls + reg) */
    uint32_t output_bytes[VP1902_PKG_MAX_OUTPUTS]; /* 0x20..0x2C: [0]=16800 (cls), [1]=537600 (reg) */
    uint32_t prog_offset;                          /* 0x30: 64-B aligned offset of whole-graph CDP1 stream */
    uint32_t prog_bytes;                           /* 0x34: byte length of whole-graph CDP1 stream */
    uint32_t const_offset;                         /* 0x38: 64-B aligned offset of merged CONST payload */
    uint32_t const_bytes;                          /* 0x3C: byte length of merged CONST payload */
    uint32_t ppb_offset;                           /* 0x40: 64-B aligned offset of PPB (0 if stripped) */
    uint32_t ppb_bytes;                            /* 0x44: PPB size (640 or 0) */
    uint32_t arena_bytes;                          /* 0x48: 64-B aligned tensor arena size (3,276,800 B) */
    uint32_t stage_bytes;                          /* 0x4C: staging scratch size (262,144 B) */
    uint32_t rowstk_bytes;                         /* 0x50: 64-B aligned ROWSTK scratch size (1,540,864 B) */
    uint32_t pp_out_bytes;                         /* 0x54: PPD1 output scratch size (6,032 or 0) */
    uint32_t input_bytes;                          /* 0x58: 1,228,800 for [1,3,640,640] */
    uint32_t input_encoding;                       /* 0x5C: VP1902_INPUT_ENC_INT8_M128 */
    uint32_t dfc_words;                            /* 0x60: required DFC shadow words (113 for 509ede1) */
    uint32_t source_model_crc32;                   /* 0x64: IEEE CRC32 of source .cdg file */
    uint32_t packed_model_base;                    /* 0x68: reference MODEL base baked into CDP_BASES */
    uint32_t packed_arena_base;                    /* 0x6C: reference ARENA base baked into CDP_BASES */
    uint32_t packed_stage_base;                    /* 0x70: reference STAGE base baked into CDP_BASES */
    uint32_t packed_rowstk_base;                   /* 0x74: reference ROWSTK base baked into CDP_BASES */
    uint32_t overrides_offset;                     /* 0x78: offset to Vp1902StepOverride[num_overrides] */
    uint32_t num_overrides;                        /* 0x7C: count of dynamic step overrides */
} Vp1902PkgHeader;

#ifdef __cplusplus
static_assert(sizeof(Vp1902StepOverride) == 8u, "Vp1902StepOverride ABI");
static_assert(sizeof(Vp1902PkgHeader) == 128u, "Vp1902PkgHeader ABI");
#else
_Static_assert(sizeof(Vp1902StepOverride) == 8u, "Vp1902StepOverride ABI");
_Static_assert(sizeof(Vp1902PkgHeader) == 128u, "Vp1902PkgHeader ABI");
#endif

#ifdef __cplusplus
}
#endif

#endif /* VP1902_MODEL_PKG_H */
