#include "Vp1902YoloPostproc.h"

#include <string.h>

#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
#include "fx1_vp1902_memory_map.h"
#include "hal/NpuMmio.h"
#include "uart.h"
#endif

/* VP1902 NPU register offsets from CDC_NPU0_BASE (0x0850_0000). */
#define PP_GVU_OFF            0x20000u
#define PP_GVU_CTRL           (PP_GVU_OFF + 0x00u)
#define PP_GVU_OPCODE         (PP_GVU_OFF + 0x04u)
#define PP_GVU_POOLING        (PP_GVU_OFF + 0x30u)
#define PP_GVU_AGU_DIM0       (PP_GVU_OFF + 0x34u)
#define PP_GVU_AGU_DIM1       (PP_GVU_OFF + 0x38u)
#define PP_GVU_AGU_DIM2       (PP_GVU_OFF + 0x3Cu)
#define PP_GVU_AGU_DIM3       (PP_GVU_OFF + 0x40u)
#define PP_GVU_OP_MAXPOOL     0x00000007u

#define PP_DMA_OFF            0x30000u
#define PP_DMA_CTRL           (PP_DMA_OFF + 0x00u)
#define PP_DMA_IE             (PP_DMA_OFF + 0x04u)
#define PP_DMA_ISR            (PP_DMA_OFF + 0x0Cu)
#define PP_DMA_RADDR          (PP_DMA_OFF + 0x10u)
#define PP_DMA_WADDR          (PP_DMA_OFF + 0x20u)
#define PP_DMA_BTT            (PP_DMA_OFF + 0x30u)
#define PP_DMA1D_MAX_BTT      65536u

#define PP_TDMA_BASE          (PP_DMA_OFF + 0x80u)
#define PP_TDMA_CTRL          (PP_TDMA_BASE + 0x00u)
#define PP_TDMA_OP            (PP_TDMA_BASE + 0x04u)
#define PP_TDMA_RADDR         (PP_TDMA_BASE + 0x08u)
#define PP_TDMA_WADDR         (PP_TDMA_BASE + 0x0Cu)
#define PP_TDMA_CNT01         (PP_TDMA_BASE + 0x10u)
#define PP_TDMA_CNT2          (PP_TDMA_BASE + 0x14u)
#define PP_TDMA_GRP_BYTES     (PP_TDMA_BASE + 0x18u)
#define PP_TDMA_ROW_BYTES     (PP_TDMA_BASE + 0x1Cu)
#define PP_TDMA_RS0           (PP_TDMA_BASE + 0x20u)
#define PP_TDMA_WS0           (PP_TDMA_BASE + 0x24u)
#define PP_TDMA_RS1           (PP_TDMA_BASE + 0x28u)
#define PP_TDMA_WS1           (PP_TDMA_BASE + 0x2Cu)
#define PP_TDMA_RS2           (PP_TDMA_BASE + 0x30u)
#define PP_TDMA_WS2           (PP_TDMA_BASE + 0x34u)
#define PP_TDMA_PADL          (PP_TDMA_BASE + 0x38u)
#define PP_TDMA_PADR          (PP_TDMA_BASE + 0x3Cu)
#define PP_TDMA_FULL          (PP_TDMA_BASE + 0x40u)

#define PP_NPU_BUS_SRAMA      0x00000000u
#define PP_NPU_BUS_VBANK0     0x00100000u
#define PP_NPU_BUS_VBANK2     0x00140000u
#define PP_VBANK2_SEG_MAX     64u /* Errata 1: <= 64 B per GVU-bank read */

/* N1 view geometry (exact Q3 Mode S / yolov8_pp.py): cls [2, 8400] -> [2, 105, 80] -> pad [2, 108, 96]. */
#define PP_VIEW_W             80u
#define PP_VIEW_ROWS          105u
#define PP_VIEW_ROWS_PAD      108u
#define PP_VIEW_PITCH         96u
#define PP_WIN_ROWS           27u
#define PP_WIN_COLS           20u
#define PP_Q_NONE             128
#define PP_DEFAULT_POLL_LIMIT 50000000u
#define PP_DMA_POLL_STRIDE    16u
#define PP_TDMA_POLL_STRIDE   16u

/* DATA BRAM layout inside bram_work_bus_addr (total >= 34,368 B; 81,920 B on FX1_VP1902_UNIFIED):
 *   +0x0000 ( 5,248 B): N1 MAXPOOL summary (5,184 B used, 64-B aligned)
 *   +0x1480 (16,832 B): cls [2, 8400] INT8 (16,800 B used, 64-B aligned)
 *   +0x5640 (rest    ): C2 coalesced reg span buffer (up to 59,840 B -> 932 anchors x 64 ch)
 *                       reused during C4 as BBoxRecord[512] (12,288 B) DMA writeback staging! */
#define PP_BRAM_SUM_OFF       0u
#define PP_BRAM_CLS_OFF       5248u
#define PP_BRAM_WORK_OFF      22080u
#define PP_REG_COALESCE_GAP   320u

/* Exact 16-bit integer exp(-reg_scale * d) table for reg_scale = 0.4346156716 (Q3 PPB v1).
 * 256 entries (tail [28..255] == 0) enable 100% branchless Horner accumulation in pp_dfl_side_horner(). */
static const uint16_t kYoloV8nExp16[256] = {
    65535u, 42435u, 27477u, 17792u, 11520u,  7460u,  4830u,  3128u,
     2025u,  1311u,   849u,   550u,   356u,   231u,   149u,    97u,
       63u,    41u,    26u,    17u,    11u,     7u,     5u,     3u,
        2u,     1u,     1u,     1u,     0u
};

/* Exact IEEE-754 binary32 bits of sigmoid(0.3511441648 * (q - 119)) for q = -128..127 (0-ULP match to yolov8n_float_ref.py). */
static const uint32_t kYoloV8nSigF32Bits[256] = {
    0x00EA26AAu, 0x01265409u, 0x016C4D1Eu, 0x01A7DB0Du, 0x01EE78A1u, 0x022965A8u, 0x0270A93Eu, 0x02AAF3E2u,
    0x02F2DF01u, 0x032C85C5u, 0x037519F6u, 0x03AE1B59u, 0x03F75A29u, 0x042FB4A6u, 0x04799FA7u, 0x04B151B5u,
    0x04FBEA7Cu, 0x0532F290u, 0x057E3AB4u, 0x05B4973Eu, 0x0600482Eu, 0x06363FC9u, 0x068175C1u, 0x06B7EC3Bu,
    0x0702A619u, 0x07399C9Bu, 0x0783D93Cu, 0x07BB50F4u, 0x08050F31u, 0x083D094Fu, 0x088647FFu, 0x08BEC5B5u,
    0x090783ACu, 0x09408630u, 0x0988C240u, 0x09C24AC9u, 0x0A0A03C0u, 0x0A44138Au, 0x0A8B4834u, 0x0AC5E07Du,
    0x0B0C8FA3u, 0x0B47B1ABu, 0x0B8DDA13u, 0x0BC9871Fu, 0x0C0F278Du, 0x0C4B60E3u, 0x0C907816u, 0x0CCD3F00u,
    0x0D11CBB7u, 0x0D4F2181u, 0x0D932276u, 0x0DD10871u, 0x0E147C5Au, 0x0E52F3DAu, 0x0E95D96Cu, 0x0ED4E3C5u,
    0x0F1739B2u, 0x0F56D83Fu, 0x0F989D35u, 0x0FD8D151u, 0x101A03FBu, 0x105ACF06u, 0x109B6E0Du, 0x10DCD16Au,
    0x111CDB72u, 0x115ED886u, 0x119E4C32u, 0x11E0E468u, 0x121FC055u, 0x1262F519u, 0x12A137E2u, 0x12E50AA4u,
    0x1322B2E3u, 0x13672516u, 0x13A4315Fu, 0x13E9447Au, 0x1425B35Du, 0x146B68DBu, 0x14A738E7u, 0x14ED9246u,
    0x1528C205u, 0x156FC0C5u, 0x15AA4EBFu, 0x15F1F465u, 0x162BDF1Eu, 0x16742D33u, 0x16AD732Au, 0x16F66B39u,
    0x172F0AEBu, 0x1778AE85u, 0x17B0A66Cu, 0x17FAF723u, 0x183245B3u, 0x187D451Fu, 0x18B3E8CBu, 0x18FF9886u,
    0x19358FBDu, 0x1980F8B3u, 0x19B73A90u, 0x1A0227E4u, 0x1A38E94Fu, 0x1A8359DFu, 0x1ABA9C02u, 0x1B048EA9u,
    0x1B3C52B4u, 0x1B85C648u, 0x1BBE0D6Du, 0x1C0700C5u, 0x1C3FCC36u, 0x1C883E24u, 0x1CC18F1Au, 0x1D097E6Eu,
    0x1D435622u, 0x1D8AC1A9u, 0x1DC52157u, 0x1E0C07DBu, 0x1E46F0C4u, 0x1E8D510Du, 0x1EC8C473u, 0x1F0E9D44u,
    0x1F4A9C6Du, 0x1F8FEC88u, 0x1FCC78BDu, 0x20113EE1u, 0x204E596Cu, 0x20929454u, 0x20D03E85u, 0x2113ECEBu,
    0x21522813u, 0x219548ACu, 0x21D4161Fu, 0x2216A79Eu, 0x225608B5u, 0x229809C9u, 0x22D7FFE0u, 0x23196F35u,
    0x2359FBA9u, 0x239AD7E9u, 0x23DBFC1Bu, 0x241C43EDu, 0x245E0143u, 0x249DB348u, 0x24E00B2Au, 0x251F2604u,
    0x256219DCu, 0x25A09C27u, 0x25E42D64u, 0x262215B9u, 0x266645CEu, 0x26A392C3u, 0x26E86325u, 0x2725134Du,
    0x276A8575u, 0x27A6975Fu, 0x27ECACC8u, 0x28281F01u, 0x286ED92Cu, 0x28A9AA3Cu, 0x28F10AACu, 0x292B3917u,
    0x29734154u, 0x29ACCB9Du, 0x29F57D30u, 0x2A2E61D5u, 0x2A77BE4Cu, 0x2AAFFBC8u, 0x2AFA04B6u, 0x2B31997Eu,
    0x2B7C5078u, 0x2BB33B01u, 0x2BFEA1A0u, 0x2C34E05Au, 0x2C807C1Du, 0x2CB68991u, 0x2D01AA2Au, 0x2D3836B0u,
    0x2D82DAFDu, 0x2DB9E7C0u, 0x2E040E9Cu, 0x2E3B9CC9u, 0x2E85450Fu, 0x2EBD55D6u, 0x2F067E5Cu, 0x2F3F12F0u,
    0x2F87BA89u, 0x2FC0D421u, 0x3008F99Du, 0x30429971u, 0x308A3B9Fu, 0x30C462EBu, 0x310B8097u, 0x31463098u,
    0x318CC88Au, 0x31C80283u, 0x320E1381u, 0x3249D8B5u, 0x328F6181u, 0x32CBB338u, 0x3310B292u, 0x334D9217u,
    0x339206BCu, 0x33CF755Bu, 0x34135E05u, 0x34515D0Eu, 0x3494B874u, 0x34D3493Bu, 0x35161611u, 0x355539EAu,
    0x359776E0u, 0x35D72F22u, 0x3618DAE7u, 0x365928E9u, 0x369A4227u, 0x36DB273Du, 0x371BAC9Bu, 0x375D2A10u,
    0x379D1A32u, 0x37DF3139u, 0x381E8ABFu, 0x38613C5Au, 0x389FFDE1u, 0x38E34AABu, 0x392172CAu, 0x39655A85u,
    0x39A2E7CBu, 0x39E76881u, 0x3A245972u, 0x3A696DA7u, 0x3AA5C0B8u, 0x3AEB5BC6u, 0x3B270F4Eu, 0x3B6D1615u,
    0x3BA82849u, 0x3BEE629Du, 0x3C28D1BFu, 0x3C6ECE1Cu, 0x3CA899B7u, 0x3CED7924u, 0x3D26A7E0u, 0x3D68C832u,
    0x3DA17EA3u, 0x3DDE1144u, 0x3E16DCE9u, 0x3E49D230u, 0x3E8462D4u, 0x3EA9A0D1u, 0x3ED3827Fu, 0x3F000000u,
    0x3F163EC0u, 0x3F2B2F97u, 0x3F3DCE96u, 0x3F4D8B74u, 0x3F5A48C6u, 0x3F643DD8u, 0x3F6BD02Cu, 0x3F71737Du
};

/* Static DATA BRAM working state (~19.5 KiB total in zero-wait-state .bss). */
typedef struct {
    uint16_t a;
    uint8_t  k;
    int8_t   q;
    int16_t  x1, y1, x2, y2;
} YoloCand;

typedef struct {
    int16_t  x1, y1, x2, y2;
    uint32_t area;
} YoloNmsBox;

static YoloCand g_pp_cand[VP1902_YOLO_K_CAP_MAX];
static uint16_t g_pp_order[VP1902_YOLO_K_CAP_MAX];
static YoloNmsBox g_pp_nms_box[VP1902_YOLO_K_CAP_MAX];
static uint16_t g_pp_cnt[2][256];
static uint32_t g_pp_alive[(VP1902_YOLO_K_CAP_MAX + 31u) / 32u];
static uint32_t g_pp_keep[(VP1902_YOLO_K_CAP_MAX + 31u) / 32u];

static const uint8_t kDeBruijnCtz32[32] = {
     0u,  1u, 28u,  2u, 29u, 14u, 24u,  3u, 30u, 22u, 20u, 15u, 25u, 17u,  4u,  8u,
    31u, 27u, 13u, 23u, 21u, 19u, 16u,  7u, 26u, 12u, 18u,  6u, 11u,  5u, 10u,  9u
};

static inline void pp_mem_fence(void)
{
#if defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#endif
}

/* Inline bit utilities: avoid out-of-line libgcc __popcountsi2 / __clzsi2 / __ctzsi2 calls on uncached CVA6. */
static inline uint32_t pp_popcnt20(uint32_t x)
{
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0F0F0F0Fu;
    return (x * 0x01010101u) >> 24;
}

static inline uint32_t pp_ctz32(uint32_t x)
{
    return (uint32_t)kDeBruijnCtz32[((uint32_t)(x & (0u - x)) * 0x077CB531u) >> 27];
}

static inline uint32_t pp_clz32(uint32_t x)
{
    uint32_t n = 32u;
    uint32_t y;
    y = x >> 16; if (y != 0u) { n -= 16u; x = y; }
    y = x >> 8;  if (y != 0u) { n -= 8u;  x = y; }
    y = x >> 4;  if (y != 0u) { n -= 4u;  x = y; }
    y = x >> 2;  if (y != 0u) { n -= 2u;  x = y; }
    y = x >> 1;  if (y != 0u) { return n - 2u; }
    return n - x;
}

/* Exact 4-byte parallel SWAR test for signed int8 >= q_min (valid for all q_min in [0..127]):
 * bit (8*l + 7) is 1 iff (int8_t)(w >> (8*l)) >= q_min, zero carry bleed between lanes. */
static inline uint32_t pp_swar_ge_mask(uint32_t w, uint32_t add_q)
{
    return (~w) & ((w & 0x7F7F7F7Fu) + add_q) & 0x80808080u;
}

static inline uint8_t *pp_bus_ptr(const Vp1902YoloPostprocPort *port, uint32_t bus_addr)
{
    if (port && port->bus_to_ptr) {
        return port->bus_to_ptr(port->user, bus_addr);
    }
    return (uint8_t *)(uintptr_t)bus_addr;
}

/* Direct aligned 32-bit loads/stores: avoids out-of-line memcpy() calls under -fno-builtin!
 * All callers operate on 4-byte-aligned addresses (sum, cls, reg+q_base, bram_work, BBoxRecord). */
static inline uint32_t pp_rd32(const uint8_t *p, uint32_t off)
{
    return *(const uint32_t *)(const void *)(p + off);
}

static inline void pp_wr32(uint8_t *p, uint32_t off, uint32_t v)
{
    *(uint32_t *)(void *)(p + off) = v;
}

static inline int32_t pp_max(int32_t a, int32_t b) { return a > b ? a : b; }
static inline int32_t pp_min(int32_t a, int32_t b) { return a < b ? a : b; }
static inline bool pp_bit_get(const uint32_t *m, uint32_t i) { return ((m[i >> 5] >> (i & 31u)) & 1u) != 0u; }
static inline void pp_bit_clr(uint32_t *m, uint32_t i) { m[i >> 5] &= ~(1u << (i & 31u)); }
static inline void pp_bit_set(uint32_t *m, uint32_t i) { m[i >> 5] |= (1u << (i & 31u)); }

#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
static uint32_t hw_pp_rd(void *u, uint32_t off) { (void)u; return fx1_npu_mmio_read32(off); }
static void hw_pp_wr(void *u, uint32_t off, uint32_t val) { (void)u; fx1_npu_mmio_write32(off, val); }
static void hw_pp_fence(void *u) { (void)u; fx1_npu_mmio_fence(); }
static uint32_t hw_pp_cycles(void *u) { (void)u; return fx1_cycles(); }

void vp1902_yolo_postproc_default_port(Vp1902YoloPostprocPort *port)
{
    if (!port) return;
    memset(port, 0, sizeof(*port));
    port->npu_read32 = hw_pp_rd;
    port->npu_write32 = hw_pp_wr;
    port->npu_fence = hw_pp_fence;
    port->cycles = hw_pp_cycles;
    port->poll_limit = PP_DEFAULT_POLL_LIMIT;
}
#else
void vp1902_yolo_postproc_default_port(Vp1902YoloPostprocPort *port)
{
    if (port) memset(port, 0, sizeof(*port));
}
#endif

static inline uint32_t fast_pp_rd(const Vp1902YoloPostprocPort *port, bool direct_hw, uint32_t off)
{
#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
    if (__builtin_expect(direct_hw, 1)) return fx1_npu_mmio_read32(off);
#else
    (void)direct_hw;
#endif
    return port->npu_read32(port->user, off);
}

static inline void fast_pp_wr(const Vp1902YoloPostprocPort *port, bool direct_hw, uint32_t off, uint32_t val)
{
#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
    if (__builtin_expect(direct_hw, 1)) { fx1_npu_mmio_write32(off, val); return; }
#else
    (void)direct_hw;
#endif
    port->npu_write32(port->user, off, val);
}

static inline uint32_t fast_pp_cycles(const Vp1902YoloPostprocPort *port, bool direct_hw)
{
#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
    if (__builtin_expect(direct_hw, 1)) return fx1_cycles();
#else
    (void)direct_hw;
#endif
    return (port && port->cycles) ? port->cycles(port->user) : 0u;
}

__attribute__((optimize("Os")))
void vp1902_yolo_postproc_set_coord_from_isp(Vp1902YoloPostprocConfig *cfg,
                                             uint32_t isp_w,
                                             uint32_t isp_h,
                                             bool crop_en,
                                             uint32_t crop_x,
                                             uint32_t crop_y,
                                             uint32_t crop_w,
                                             uint32_t crop_h)
{
    if (!cfg || isp_w == 0u || isp_h == 0u) return;
    const uint32_t src_w = (crop_en && crop_w > 0u) ? crop_w : isp_w;
    const uint32_t src_h = (crop_en && crop_h > 0u) ? crop_h : isp_h;
    const uint32_t ox = crop_en ? crop_x : 0u;
    const uint32_t oy = crop_en ? crop_y : 0u;
    /* m_q16 = round(65536 * src_span / 640) */
    cfg->m_x_q16 = (int32_t)(((uint64_t)src_w * 65536u + 320u) / 640u);
    cfg->m_y_q16 = (int32_t)(((uint64_t)src_h * 65536u + 320u) / 640u);
    cfg->p_x_q4 = 0;
    cfg->p_y_q4 = 0;
    cfg->crop_x_q4 = (int32_t)(ox * 16u);
    cfg->crop_y_q4 = (int32_t)(oy * 16u);
    cfg->w_lim_q4 = (int32_t)(isp_w * 16u);
    cfg->h_lim_q4 = (int32_t)(isp_h * 16u);
}

__attribute__((optimize("Os")))
void vp1902_yolo_postproc_default_config(Vp1902YoloPostprocConfig *cfg,
                                         Vp1902YoloCoordMode coord_mode)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = VP1902_POSTPROC_NPU_HYBRID;
    cfg->q_min = 116; /* conf >= 0.25 */
    cfg->k_cap = VP1902_YOLO_K_CAP_MAX;
    cfg->max_det = VP1902_YOLO_DEFAULT_MAX_DET;
    cfg->nms_n = 7u;
    cfg->nms_d = 10u; /* IoU 0.70 */
    cfg->vpr = 1u;    /* 509ede1 GVU MAXPOOL 4x4 s=4 writes packed layout: 1 vector/row, 32 lanes/vector (1,728 B) */
    cfg->lpt = 32u;
    if (coord_mode == VP1902_COORD_ISP_CROP_1920X1080) {
        vp1902_yolo_postproc_set_coord_from_isp(cfg, 1920u, 1080u, true, 420u, 0u, 1080u, 1080u);
    } else if (coord_mode == VP1902_COORD_DIRECT_1920X1080) {
        vp1902_yolo_postproc_set_coord_from_isp(cfg, 1920u, 1080u, false, 0u, 0u, 1920u, 1080u);
    } else {
        vp1902_yolo_postproc_set_coord_from_isp(cfg, 640u, 640u, false, 0u, 0u, 640u, 640u);
    }
}

__attribute__((optimize("Os")))
int32_t vp1902_yolo_postproc_qmin_from_conf_pct(uint32_t conf_pct)
{
    if (conf_pct == 0u) return -128;
    if (conf_pct >= 100u) return PP_Q_NONE;
    const uint64_t rhs = (uint64_t)conf_pct << 24;
    for (uint32_t qi = 0u; qi < 256u; ++qi) {
        const uint32_t bits = kYoloV8nSigF32Bits[qi];
        const uint32_t exp = (bits >> 23) & 0xFFu;
        if (exp > 127u) return (int32_t)qi - 128;
        const uint32_t shift = 127u - exp;
        if (shift >= 25u) continue;
        const uint32_t mant24 = (bits & 0x007FFFFFu) | 0x00800000u;
        const uint32_t val_q24 = (shift == 0u) ? (mant24 << 1) : ((mant24 << 1) >> shift);
        if ((uint64_t)val_q24 * 100u >= rhs) {
            return (int32_t)qi - 128;
        }
    }
    return PP_Q_NONE;
}

uint32_t vp1902_yolo_postproc_sig_f32_bits(int8_t q)
{
    return kYoloV8nSigF32Bits[(uint32_t)((int32_t)q + 128)];
}

/* Exact 0-ULP integer conversion of non-negative Q4 value (val = q4 * 2^-4) to IEEE-754 binary32.
 * Zero FPU, zero soft-float library calls, zero __clzsi2 call, zero 0x80000000 literal. */
uint32_t vp1902_yolo_postproc_q4_to_f32_bits(uint32_t q4)
{
    if (q4 == 0u) return 0u;
    const uint32_t lz = pp_clz32(q4);
    const uint32_t exp = (31u - lz) + (127u - 4u);
    const uint32_t mant = ((q4 << lz) >> 8u) & 0x007FFFFFu;
    return (exp << 23) | mant;
}

const char *vp1902_yolo_postproc_mode_name(Vp1902YoloPostprocMode mode)
{
    switch (mode) {
    case VP1902_POSTPROC_NPU_HYBRID: return "npu_hybrid";
    case VP1902_POSTPROC_NPU_N1_DDR: return "npu_n1_ddr";
    case VP1902_POSTPROC_CPU_BRAM:   return "cpu_bram";
    case VP1902_POSTPROC_CPU_ONLY:   return "cpu_only";
    default:                         return "unknown";
    }
}

/* ---- Low-level VP1902 ReDMA / GVU helpers (inline MMIO, following neo_dma_tensor_copy.md) ---- */
static __attribute__((noinline)) int pp_dma1d(const Vp1902YoloPostprocPort *port,
                    bool direct_hw,
                    uint32_t raddr,
                    uint32_t waddr,
                    uint32_t btt,
                    uint32_t poll_limit)
{
    while (btt > 0u) {
        const uint32_t chunk = (btt > PP_DMA1D_MAX_BTT) ? PP_DMA1D_MAX_BTT : btt;
        fast_pp_wr(port, direct_hw, PP_DMA_RADDR, raddr);
        fast_pp_wr(port, direct_hw, PP_DMA_WADDR, waddr);
        fast_pp_wr(port, direct_hw, PP_DMA_BTT,   chunk);
        fast_pp_wr(port, direct_hw, PP_DMA_CTRL,  0x3u);
        bool done = false;
        for (uint32_t k = 0u; k < poll_limit; ++k) {
            if ((k & (PP_DMA_POLL_STRIDE - 1u)) == 0u || (k + 1u) == poll_limit) {
                if ((fast_pp_rd(port, direct_hw, PP_DMA_ISR) & 0x3u) == 0x3u) {
                    fast_pp_wr(port, direct_hw, PP_DMA_ISR, 0x3u);
                    done = true;
                    break;
                }
            }
        }
        if (!done) return -10;
        raddr += chunk;
        waddr += chunk;
        btt -= chunk;
    }
    return 0;
}

static __attribute__((noinline)) int pp_tdma_exec(const Vp1902YoloPostprocPort *port,
                        bool direct_hw,
                        uint32_t op_word,
                        uint32_t raddr,
                        uint32_t waddr,
                        uint32_t n0,
                        uint32_t n1,
                        uint32_t n2,
                        uint32_t row_bytes,
                        uint32_t rs0,
                        uint32_t ws0,
                        uint32_t rs1,
                        uint32_t ws1,
                        uint32_t rs2,
                        uint32_t ws2,
                        uint32_t padl,
                        uint32_t padr,
                        uint32_t full_row,
                        uint32_t poll_limit,
                        vp1902_pp_service_fn service_cb,
                        void *service_user)
{
    uint32_t ctrl = fast_pp_rd(port, direct_hw, PP_TDMA_CTRL);
    if ((ctrl & 0x2u) != 0u) return -11;
    if ((ctrl & 0x4u) != 0u) {
        fast_pp_wr(port, direct_hw, PP_TDMA_CTRL, 0x2u);
        if (!direct_hw) {
            if (port->npu_fence) port->npu_fence(port->user);
            pp_mem_fence();
        }
        if ((fast_pp_rd(port, direct_hw, PP_TDMA_CTRL) & 0x6u) != 0u) return -11;
    }

    fast_pp_wr(port, direct_hw, PP_DMA_ISR,        0x2u);
    fast_pp_wr(port, direct_hw, PP_TDMA_OP,        op_word);
    fast_pp_wr(port, direct_hw, PP_TDMA_RADDR,     raddr);
    fast_pp_wr(port, direct_hw, PP_TDMA_WADDR,     waddr);
    fast_pp_wr(port, direct_hw, PP_TDMA_CNT01,     (n0 & 0xFFFFu) | ((n1 & 0xFFFFu) << 16));
    fast_pp_wr(port, direct_hw, PP_TDMA_CNT2,      n2 & 0xFFFFu);
    fast_pp_wr(port, direct_hw, PP_TDMA_GRP_BYTES, 0u);
    fast_pp_wr(port, direct_hw, PP_TDMA_ROW_BYTES, row_bytes);
    fast_pp_wr(port, direct_hw, PP_TDMA_RS0,       rs0);
    fast_pp_wr(port, direct_hw, PP_TDMA_WS0,       ws0);
    fast_pp_wr(port, direct_hw, PP_TDMA_RS1,       rs1);
    fast_pp_wr(port, direct_hw, PP_TDMA_WS1,       ws1);
    fast_pp_wr(port, direct_hw, PP_TDMA_RS2,       rs2);
    fast_pp_wr(port, direct_hw, PP_TDMA_WS2,       ws2);
    fast_pp_wr(port, direct_hw, PP_TDMA_PADL,      padl);
    fast_pp_wr(port, direct_hw, PP_TDMA_PADR,      padr);
    fast_pp_wr(port, direct_hw, PP_TDMA_FULL,      full_row);
    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        pp_mem_fence();
    }
    fast_pp_wr(port, direct_hw, PP_TDMA_CTRL,      0x1u);

    bool done = false;
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if ((k & (PP_TDMA_POLL_STRIDE - 1u)) == 0u || (k + 1u) == poll_limit) {
            ctrl = fast_pp_rd(port, direct_hw, PP_TDMA_CTRL);
            if ((ctrl & 0x4u) != 0u && (ctrl & 0x2u) == 0u) {
                done = true;
                break;
            }
        }
        if (service_cb && ((k & 2047u) == 2047u)) service_cb(service_user);
    }
    if (!done) return -12;

    fast_pp_wr(port, direct_hw, PP_TDMA_CTRL, 0x2u);
    fast_pp_wr(port, direct_hw, PP_DMA_ISR,   0x3u);
    return 0;
}

/* Executes N1 on NPU hardware:
 *   1. TDMA_OP=2 PAD2D: cls_src_bus [2,105,80] -> on-chip SRAM_A [2,108,96] (pad_r=16, pad_b=3, fill=0x80)
 *   2. On-chip DMA_1D: SRAM_A -> GVU VBANK0 (20,736 B)
 *   3. GVU MAXPOOL 4x4 s=4 (opcode 7, exact Q3 Step 108 regs) -> VBANK2 (1,728 B packed / 5,184 B tile)
 *   4. Errata-1-safe 64-B TDMA_OP=0 readback VBANK2 -> sum_dst_bus. */
static __attribute__((noinline, optimize("Os"))) int pp_run_n1_npu(const Vp1902YoloPostprocPort *port,
                         bool direct_hw,
                         uint32_t cls_src_bus,
                         uint32_t sum_dst_bus,
                         uint32_t vpr,
                         bool sum_in_bram,
                         uint32_t poll_limit,
                         vp1902_pp_service_fn service_cb,
                         void *service_user)
{
    const uint32_t fill_byte = 0x80u; /* int8 -128 */
    const uint32_t pad2d_op = 2u | (0u << 2) | (3u << 10) | (fill_byte << 24);

    /* 1. PAD2D directly into on-chip SRAM_A (eliminates 20.7 KiB PL DDR4 STAGE write+read). */
    int rc = pp_tdma_exec(port, direct_hw, pad2d_op,
                          cls_src_bus, PP_NPU_BUS_SRAMA,
                          1u, PP_VIEW_ROWS, 2u, PP_VIEW_W,
                          0u, 0u,
                          PP_VIEW_W, PP_VIEW_PITCH,
                          VP1902_YOLO_ANCHORS, PP_VIEW_ROWS_PAD * PP_VIEW_PITCH,
                          0u, PP_VIEW_PITCH - PP_VIEW_W, PP_VIEW_PITCH,
                          poll_limit, service_cb, service_user);
    if (rc != 0) return -20;

    /* 2. On-chip 128-bit burst SRAM_A -> VBANK0 (20,736 B). */
    rc = pp_dma1d(port, direct_hw, PP_NPU_BUS_SRAMA, PP_NPU_BUS_VBANK0,
                  VP1902_YOLO_N1_VIEW_BYTES, poll_limit);
    if (rc != 0) return -21;

    /* 3. GVU MAXPOOL 4x4 stride-4 (exact Q3 Step 108 register sequence). */
    fast_pp_wr(port, direct_hw, PP_GVU_POOLING,  0x00000012u); /* mode=2 (4x4), stride=4 */
    fast_pp_wr(port, direct_hw, PP_GVU_AGU_DIM0, 0x00030003u);
    fast_pp_wr(port, direct_hw, PP_GVU_AGU_DIM1, 0x00020001u);
    fast_pp_wr(port, direct_hw, PP_GVU_AGU_DIM2, 0x001A000Cu);
    fast_pp_wr(port, direct_hw, PP_GVU_AGU_DIM3, 0x00010144u);
    fast_pp_wr(port, direct_hw, PP_GVU_OPCODE,   PP_GVU_OP_MAXPOOL);
    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        pp_mem_fence();
    }
    fast_pp_wr(port, direct_hw, PP_GVU_CTRL,     0x00000001u);

    bool gvu_done = false;
    for (uint32_t k = 0u; k < poll_limit; ++k) {
        if ((fast_pp_rd(port, direct_hw, PP_GVU_CTRL) & 0x2u) == 0x2u) {
            gvu_done = true;
            break;
        }
    }
    fast_pp_wr(port, direct_hw, PP_GVU_CTRL, 0x0000000Cu); /* clear done + swap VBANK2 to DMA side */
    if (!gvu_done) return -22;

    /* 4. Readback from VBANK2 (1,728 B for packed vpr=1; 5,184 B for tile vpr=3):
     *    Use Q7 1-shot DMA_1D when runtime verified long-read cap >= sum_bytes; else Errata-1 64-B TDMA. */
    const uint32_t sum_bytes = 2u * PP_WIN_ROWS * vpr * 32u;
    if (port->gvu_read_cap >= sum_bytes) {
        rc = pp_dma1d(port, direct_hw, PP_NPU_BUS_VBANK2, sum_dst_bus, sum_bytes, poll_limit);
        if (rc != 0) return -23;
    } else {
        const uint32_t n64 = sum_bytes / PP_VBANK2_SEG_MAX;
        if (sum_in_bram) {
            rc = pp_tdma_exec(port, direct_hw, 0u,
                              PP_NPU_BUS_VBANK2, sum_dst_bus,
                              n64, 1u, 1u, PP_VBANK2_SEG_MAX,
                              PP_VBANK2_SEG_MAX, PP_VBANK2_SEG_MAX,
                              0u, 0u, 0u, 0u, 0u, 0u, 0u,
                              poll_limit, NULL, NULL);
            if (rc != 0) return -23;
        } else {
            /* Stage on-chip VBANK2 -> SRAM_A first, then 1 single 128-bit burst SRAM_A -> PL DDR4. */
            rc = pp_tdma_exec(port, direct_hw, 0u,
                              PP_NPU_BUS_VBANK2, PP_NPU_BUS_SRAMA,
                              n64, 1u, 1u, PP_VBANK2_SEG_MAX,
                              PP_VBANK2_SEG_MAX, PP_VBANK2_SEG_MAX,
                              0u, 0u, 0u, 0u, 0u, 0u, 0u,
                              poll_limit, NULL, NULL);
            if (rc != 0) return -23;
            rc = pp_dma1d(port, direct_hw, PP_NPU_BUS_SRAMA, sum_dst_bus,
                          sum_bytes, poll_limit);
            if (rc != 0) return -24;
        }
    }

    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        pp_mem_fence();
    }
    return 0;
}

/* ---- C1 helpers (SWAR 4-lane parallel threshold, specialized vpr=1, zero divu, zero memcpy) ---- */
static inline uint32_t pp_pack_swar4_bits(uint32_t hb)
{
    /* Packs bits [7, 15, 23, 31] into bits [0, 1, 2, 3]. */
    return ((hb >> 7) & 1u) | ((hb >> 14) & 2u) | ((hb >> 21) & 4u) | (hb >> 28);
}

static inline uint32_t pp_hit_mask(const uint8_t *sum, const Vp1902YoloPostprocConfig *cfg, uint32_t R)
{
    uint32_t m = 0u;
    const uint32_t vpr = cfg->vpr;
    const int32_t q_min = cfg->q_min;
    const uint32_t row_stride = vpr * 32u;
    const uint8_t *r0 = sum + R * row_stride;
    const uint8_t *r1 = r0 + PP_WIN_ROWS * row_stride;

    if (vpr == 1u && q_min >= 0) {
        /* Hot path on 509ede1 VP1902: packed layout (5 consecutive words/row), exact SWAR 4-lane compare! */
        const uint32_t add_q = (uint32_t)(128 - q_min) * 0x01010101u;
        for (uint32_t U = 0u; U < PP_WIN_COLS; U += 4u) {
            const uint32_t w0 = pp_rd32(r0, U);
            const uint32_t w1 = pp_rd32(r1, U);
            const uint32_t hb = pp_swar_ge_mask(w0, add_q) | pp_swar_ge_mask(w1, add_q);
            if (hb != 0u) {
                m |= pp_pack_swar4_bits(hb) << U;
            }
        }
        return m;
    }

    const uint32_t lpt = cfg->lpt;
    const bool swar_ok = (q_min >= 0);
    const uint32_t add_q = swar_ok ? ((uint32_t)(128 - q_min) * 0x01010101u) : 0u;
    for (uint32_t U = 0u; U < PP_WIN_COLS; U += 4u) {
        const uint32_t col = (vpr == 1u) ? U : ((U / lpt) * 32u + (U % lpt));
        const uint32_t w0 = pp_rd32(r0, col);
        const uint32_t w1 = pp_rd32(r1, col);
        if (swar_ok) {
            const uint32_t hb = pp_swar_ge_mask(w0, add_q) | pp_swar_ge_mask(w1, add_q);
            if (hb != 0u) m |= pp_pack_swar4_bits(hb) << U;
        } else {
            for (uint32_t l = 0u; l < 4u; ++l) {
                const int32_t s0 = (int8_t)(w0 >> (8u * l));
                const int32_t s1 = (int8_t)(w1 >> (8u * l));
                if (pp_max(s0, s1) >= q_min) {
                    m |= (1u << (U + l));
                }
            }
        }
    }
    return m;
}

static __attribute__((noinline)) uint32_t pp_build_hit_masks(const uint8_t *sum_ptr,
                                                             const Vp1902YoloPostprocConfig *cfg,
                                                             uint32_t row_masks[PP_WIN_ROWS])
{
    uint32_t hits = 0u;
    for (uint32_t R = 0u; R < PP_WIN_ROWS; ++R) {
        const uint32_t hm = pp_hit_mask(sum_ptr, cfg, R);
        row_masks[R] = hm;
        if (hm != 0u) hits += pp_popcnt20(hm);
    }
    return hits;
}

static __attribute__((noinline)) uint32_t pp_c1_scan_windows(const uint8_t *cls_ptr,
                                                             const uint32_t row_masks[PP_WIN_ROWS],
                                                             int32_t q_min,
                                                             uint32_t k_cap,
                                                             vp1902_pp_service_fn service_cb,
                                                             void *service_user,
                                                             bool *over_out)
{
    uint32_t K = 0u;
    bool over = false;
    const bool swar_c1 = (q_min >= 0 && q_min < PP_Q_NONE);
    const uint32_t add_q = swar_c1 ? ((uint32_t)(128 - q_min) * 0x01010101u) : 0u;
    for (uint32_t R = 0u; R < PP_WIN_ROWS && !over; ++R) {
        if ((R & 3u) == 3u && service_cb) service_cb(service_user);
        const uint32_t hm = row_masks[R];
        if (hm == 0u) continue;
        const uint32_t r_end = (4u * R + 4u < PP_VIEW_ROWS) ? (4u * R + 4u) : PP_VIEW_ROWS;
        for (uint32_t r = 4u * R; r < r_end && !over; ++r) {
            uint32_t mask = hm;
            const uint32_t row_base = r * PP_VIEW_W;
            while (mask != 0u && !over) {
                const uint32_t U = pp_ctz32(mask);
                mask &= (mask - 1u);
                const uint32_t a0 = row_base + (U << 2);
                const uint32_t w0 = pp_rd32(cls_ptr, a0);
                const uint32_t w1 = pp_rd32(cls_ptr, VP1902_YOLO_ANCHORS + a0);
                if (swar_c1) {
                    const uint32_t hb = pp_swar_ge_mask(w0, add_q) | pp_swar_ge_mask(w1, add_q);
                    if (hb == 0u) continue;
                    uint32_t lmask = pp_pack_swar4_bits(hb);
                    while (lmask != 0u) {
                        const uint32_t l = pp_ctz32(lmask);
                        lmask &= (lmask - 1u);
                        const uint32_t sh = l << 3;
                        const int32_t c0 = (int8_t)(w0 >> sh);
                        const int32_t c1 = (int8_t)(w1 >> sh);
                        const uint8_t k = (c1 > c0) ? 1u : 0u;
                        const int32_t q = k ? c1 : c0;
                        if (K == k_cap) { over = true; break; }
                        g_pp_cand[K].a = (uint16_t)(a0 + l);
                        g_pp_cand[K].k = k;
                        g_pp_cand[K].q = (int8_t)q;
                        ++g_pp_cnt[k][q + 128];
                        ++K;
                    }
                } else {
                    for (uint32_t l = 0u; l < 4u; ++l) {
                        const int32_t c0 = (int8_t)(w0 >> (8u * l));
                        const int32_t c1 = (int8_t)(w1 >> (8u * l));
                        const uint8_t k = (c1 > c0) ? 1u : 0u;
                        const int32_t q = k ? c1 : c0;
                        if (q < q_min) continue;
                        if (K == k_cap) { over = true; break; }
                        g_pp_cand[K].a = (uint16_t)(a0 + l);
                        g_pp_cand[K].k = k;
                        g_pp_cand[K].q = (int8_t)q;
                        ++g_pp_cnt[k][q + 128];
                        ++K;
                    }
                }
            }
        }
    }
    *over_out = over;
    return K;
}

/* ---- C2 integer DFL + anchor box decode (bit-exact twin of Q3 PostProcYolov8.cpp) ----
 * Optimizations (100% bit-exact):
 *   1. Direct pointer stepping (p += stride_c) + 4x unrolled max-finder in int8_t[16].
 *   2. Fully unrolled Horner reverse accumulation (b=15..0): eliminates b*e multiply,
 *      skips BRAM kYoloV8nExp16[] load whenever d >= 28 (since exp16[28..31] == 0),
 *      eliminates all 16 inner loop branches per side!
 *   3. Exact reciprocal anchor decode: r = (a * 3277) >> 18 (verified exact for 0..8399),
 *      eliminating slow RV32M divu/remu! */
static inline int16_t pp_to_q4(int32_t g, uint32_t lam)
{
    return (int16_t)((g * (int32_t)(1u << lam) + 8) >> 4);
}

#define PP_HORNER_BIN(B) do { \
    D += exp_lut[(uint32_t)(m - (int32_t)x[B])]; \
    N += D; \
} while (0)

static inline void pp_decode_dfl_finish_anchor(const uint32_t E[4], YoloCand *c)
{
    const uint32_t a = (uint32_t)c->a;
    /* Exact reciprocal division for 0 <= a < 8400: r = a / 80, u = a % 80. */
    const uint32_t r = (a * 3277u) >> 18;
    const uint32_t u = a - r * PP_VIEW_W;
    uint32_t i, j, lam;
    if (r < 80u) {
        i = r;
        j = u;
        lam = 3u;
    } else if (r < 100u) {
        const uint32_t h = (u >= 40u) ? 1u : 0u;
        i = 2u * (r - 80u) + h;
        j = u - 40u * h;
        lam = 4u;
    } else {
        const uint32_t q20 = (u * 13108u) >> 18; /* Exact u / 20 for 0 <= u < 80 */
        i = 4u * (r - 100u) + q20;
        j = u - q20 * 20u;
        lam = 5u;
    }
    const int32_t gx = (int32_t)((j << 8) + 128u);
    const int32_t gy = (int32_t)((i << 8) + 128u);
    c->x1 = pp_to_q4(gx - (int32_t)E[0], lam);
    c->y1 = pp_to_q4(gy - (int32_t)E[1], lam);
    c->x2 = pp_to_q4(gx + (int32_t)E[2], lam);
    c->y2 = pp_to_q4(gy + (int32_t)E[3], lam);
}

static __attribute__((noinline)) uint32_t pp_dfl_side_horner(const int8_t x[16], int32_t m)
{
    const uint16_t *exp_lut = kYoloV8nExp16;
#if defined(__GNUC__) && defined(__riscv)
    /* Keep LUT base pointer in register across all 16 unrolled branchless bins. */
    __asm__("" : "+r"(exp_lut));
#endif
    uint32_t D = 0u;
    uint32_t N = 0u;
    PP_HORNER_BIN(15); PP_HORNER_BIN(14); PP_HORNER_BIN(13); PP_HORNER_BIN(12);
    PP_HORNER_BIN(11); PP_HORNER_BIN(10); PP_HORNER_BIN( 9); PP_HORNER_BIN( 8);
    PP_HORNER_BIN( 7); PP_HORNER_BIN( 6); PP_HORNER_BIN( 5); PP_HORNER_BIN( 4);
    PP_HORNER_BIN( 3); PP_HORNER_BIN( 2); PP_HORNER_BIN( 1);
    D += exp_lut[(uint32_t)(m - (int32_t)x[0])];
    return ((N << 8) + (D >> 1)) / D;
}

/* Zero-copy 32-bit word-accelerated DFL decode for 4-B aligned contiguous 64-B BRAM packed records. */
static __attribute__((noinline)) void pp_decode_dfl_packed64(const uint8_t *p64, YoloCand *c)
{
    uint32_t E[4];
    for (uint32_t side = 0u; side < 4u; ++side, p64 += 16u) {
        int32_t m = -128;
        for (uint32_t b = 0u; b < 16u; b += 4u) {
            const uint32_t w = pp_rd32(p64, b);
            const int32_t v0 = (int8_t)w;
            const int32_t v1 = (int8_t)(w >> 8);
            const int32_t v2 = (int8_t)(w >> 16);
            const int32_t v3 = (int8_t)(w >> 24);
            const int32_t m01 = (v0 > v1) ? v0 : v1;
            const int32_t m23 = (v2 > v3) ? v2 : v3;
            const int32_t m03 = (m01 > m23) ? m01 : m23;
            if (m03 > m) m = m03;
        }
        E[side] = pp_dfl_side_horner((const int8_t *)p64, m);
    }
    pp_decode_dfl_finish_anchor(E, c);
}

static __attribute__((noinline)) void pp_decode_dfl_from_buf(const uint8_t *reg_col_base, uint32_t stride_c, YoloCand *c)
{
    uint32_t E[4];
    const uint8_t *p = reg_col_base;
    for (uint32_t side = 0u; side < 4u; ++side) {
        int8_t x[16];
        int32_t m = -128;
        for (uint32_t b = 0u; b < 16u; b += 4u) {
            const int32_t v0 = (int8_t)*p; p += stride_c;
            const int32_t v1 = (int8_t)*p; p += stride_c;
            const int32_t v2 = (int8_t)*p; p += stride_c;
            const int32_t v3 = (int8_t)*p; p += stride_c;
            x[b + 0u] = (int8_t)v0;
            x[b + 1u] = (int8_t)v1;
            x[b + 2u] = (int8_t)v2;
            x[b + 3u] = (int8_t)v3;
            const int32_t m01 = (v0 > v1) ? v0 : v1;
            const int32_t m23 = (v2 > v3) ? v2 : v3;
            const int32_t m03 = (m01 > m23) ? m01 : m23;
            if (m03 > m) m = m03;
        }
        E[side] = pp_dfl_side_horner(x, m);
    }
    pp_decode_dfl_finish_anchor(E, c);
}

/* Quad-grouped aligned 32-bit PL DDR4 gather for 1..4 candidates sharing q_base = (a & ~3u).
 * Single candidate reads 64 direct bytes without stack bounce; 2..4 candidates share 64 aligned lw! */
static __attribute__((noinline)) void pp_decode_dfl_quad_ddr(const uint8_t *reg_ddr, uint32_t lo_idx, uint32_t hi_idx)
{
    if (lo_idx == hi_idx) {
        pp_decode_dfl_from_buf(reg_ddr + (uint32_t)g_pp_cand[lo_idx].a, VP1902_YOLO_ANCHORS, &g_pp_cand[lo_idx]);
        return;
    }
    const uint32_t q_base = (uint32_t)g_pp_cand[lo_idx].a & ~3u;
    uint32_t qwords[64];
    const uint8_t *rp = reg_ddr + q_base;
    for (uint32_t c = 0u; c < 64u; c += 4u) {
        qwords[c + 0u] = pp_rd32(rp, 0u); rp += VP1902_YOLO_ANCHORS;
        qwords[c + 1u] = pp_rd32(rp, 0u); rp += VP1902_YOLO_ANCHORS;
        qwords[c + 2u] = pp_rd32(rp, 0u); rp += VP1902_YOLO_ANCHORS;
        qwords[c + 3u] = pp_rd32(rp, 0u); rp += VP1902_YOLO_ANCHORS;
    }
    for (uint32_t m_idx = lo_idx; m_idx <= hi_idx; ++m_idx) {
        const uint32_t shift = ((uint32_t)g_pp_cand[m_idx].a & 3u) << 3;
        uint32_t E[4];
        const uint32_t *qw = qwords;
        for (uint32_t side = 0u; side < 4u; ++side, qw += 16u) {
            int8_t x[16];
            int32_t m = -128;
            for (uint32_t b = 0u; b < 16u; b += 4u) {
                const int32_t v0 = (int8_t)(qw[b + 0u] >> shift);
                const int32_t v1 = (int8_t)(qw[b + 1u] >> shift);
                const int32_t v2 = (int8_t)(qw[b + 2u] >> shift);
                const int32_t v3 = (int8_t)(qw[b + 3u] >> shift);
                x[b + 0u] = (int8_t)v0;
                x[b + 1u] = (int8_t)v1;
                x[b + 2u] = (int8_t)v2;
                x[b + 3u] = (int8_t)v3;
                const int32_t m01 = (v0 > v1) ? v0 : v1;
                const int32_t m23 = (v2 > v3) ? v2 : v3;
                const int32_t m03 = (m01 > m23) ? m01 : m23;
                if (m03 > m) m = m03;
            }
            E[side] = pp_dfl_side_horner(x, m);
        }
        pp_decode_dfl_finish_anchor(E, &g_pp_cand[m_idx]);
    }
}

/* ---- C3 fast-reject division-free greedy NMS (bit-exact to Q3 PostProcYolov8.cpp) ----
 * Uses 32-bit IoU arithmetic whenever nd*max_area fits in 31 bits (2 mul vs 9 mul/mulhu),
 * plus word-bitmask skipping over suppressed candidates via inline pp_ctz32(). */
/* Resumable per-row flat-SoA greedy NMS (yields <150 us when should_yield() triggers). */
static bool pp_nms_step(uint32_t *t_io,
                        uint32_t hi,
                        const Vp1902YoloPostprocConfig *cfg,
                        bool fast_u32,
                        uint32_t *kept_io,
                        uint32_t *ev_io,
                        vp1902_pp_yield_fn should_yield,
                        void *yield_user,
                        vp1902_pp_service_fn service_cb,
                        void *service_user)
{
    uint32_t kept = *kept_io;
    uint32_t ev = *ev_io;
    const uint32_t nms_n32 = cfg->nms_n;
    const uint32_t nd32 = cfg->nms_n + cfg->nms_d;
    const uint64_t nms_n64 = (uint64_t)nms_n32;
    const uint64_t nd64 = (uint64_t)nd32;
    const uint32_t hi_w = (hi + 31u) >> 5;

    for (uint32_t t = *t_io; t < hi; ++t) {
        if ((t & 3u) == 3u && service_cb) service_cb(service_user);
        if (!pp_bit_get(g_pp_alive, t)) continue;
        if (should_yield && should_yield(yield_user)) {
            *t_io = t;
            *kept_io = kept;
            *ev_io = ev;
            return false;
        }
        pp_bit_set(g_pp_keep, t);
        ++kept;
        const YoloNmsBox *bt = &g_pp_nms_box[t];
        const int32_t bx1 = (int32_t)bt->x1;
        const int32_t by1 = (int32_t)bt->y1;
        const int32_t bx2 = (int32_t)bt->x2;
        const int32_t by2 = (int32_t)bt->y2;
        const uint32_t at32 = bt->area;

        const uint32_t u0 = t + 1u;
        if (u0 >= hi) continue;
        const uint32_t w_start = u0 >> 5;
        for (uint32_t wi = w_start; wi < hi_w; ++wi) {
            uint32_t mask = g_pp_alive[wi];
            if (wi == w_start) {
                mask &= (~0u << (u0 & 31u));
            }
            const uint32_t base_u = wi << 5;
            if (base_u + 32u > hi) {
                const uint32_t rem = hi - base_u;
                if (rem < 32u) mask &= ((1u << rem) - 1u);
            }
            while (mask != 0u) {
                const uint32_t bit_idx = pp_ctz32(mask);
                mask &= (mask - 1u);
                const uint32_t u = base_u + bit_idx;
                ++ev;
                const YoloNmsBox *bu = &g_pp_nms_box[u];
                if ((int32_t)bu->x1 >= bx2 || bx1 >= (int32_t)bu->x2 ||
                    (int32_t)bu->y1 >= by2 || by1 >= (int32_t)bu->y2) {
                    continue;
                }
                const int32_t w = pp_min(bx2, (int32_t)bu->x2) - pp_max(bx1, (int32_t)bu->x1);
                const int32_t h = pp_min(by2, (int32_t)bu->y2) - pp_max(by1, (int32_t)bu->y1);
                const uint32_t inter32 = (uint32_t)w * (uint32_t)h;
                if (fast_u32) {
                    if (nd32 * inter32 > nms_n32 * (at32 + bu->area)) {
                        g_pp_alive[wi] &= ~(1u << bit_idx);
                    }
                } else {
                    if (nd64 * (uint64_t)inter32 > nms_n64 * ((uint64_t)at32 + (uint64_t)bu->area)) {
                        g_pp_alive[wi] &= ~(1u << bit_idx);
                    }
                }
            }
        }
    }
    *t_io = hi;
    *kept_io = kept;
    *ev_io = ev;
    return true;
}

static inline int32_t pp_restore_q4(int32_t v, int32_t p_off, int32_t m_q16, int32_t crop_q4, int32_t lim_q4)
{
    const int32_t scaled = (int32_t)(((int64_t)(v - p_off) * (int64_t)m_q16 + 32768) >> 16);
    const int32_t r = scaled + crop_q4;
    if (r < 0) return 0;
    if (r > lim_q4) return lim_q4;
    return r;
}

static __attribute__((noinline)) void pp_pack_reg64(const uint8_t *src_col, uint32_t stride, uint8_t *dst64)
{
    for (uint32_t ch = 0u; ch < 64u; ++ch) {
        dst64[ch] = src_col[ch * stride];
    }
}

__attribute__((optimize("Os")))
int vp1902_yolo_postproc_begin(const Vp1902YoloPostprocPort *port,
                               const Vp1902YoloPostprocConfig *cfg,
                               const Vp1902YoloPostprocBuffers *bufs,
                               bool pack_for_async,
                               vp1902_pp_service_fn service_cb,
                               void *service_user,
                               Vp1902YoloPostprocJob *job)
{
    if (!port || !cfg || !bufs || !job ||
        bufs->cls_bus_addr == 0u || bufs->reg_bus_addr == 0u || bufs->boxes_dst_bus_addr == 0u) {
        return -1;
    }
    memset(job, 0, sizeof(*job));
    if (cfg->k_cap == 0u || cfg->k_cap > VP1902_YOLO_K_CAP_MAX ||
        cfg->max_det == 0u || cfg->max_det > VP1902_YOLO_MAX_BBOX_PER_SLOT ||
        cfg->nms_n == 0u || cfg->nms_d == 0u ||
        cfg->q_min < -128 || cfg->q_min > PP_Q_NONE) {
        return -2;
    }

    const bool have_npu = (port->npu_read32 != NULL && port->npu_write32 != NULL);
    const bool have_bram = (bufs->bram_work_bus_addr != 0u &&
                            bufs->bram_work_bytes >= VP1902_YOLO_BRAM_WORK_MIN);
    const bool have_ddr_scratch = (bufs->ddr_scratch_bus_addr != 0u);
    const uint32_t poll_limit = port->poll_limit ? port->poll_limit : PP_DEFAULT_POLL_LIMIT;

    /* Resolve effective execution mode gracefully if hardware resources are unavailable. */
    Vp1902YoloPostprocMode eff_mode = cfg->mode;
    if (eff_mode == VP1902_POSTPROC_NPU_HYBRID && (!have_npu || !have_bram)) {
        eff_mode = (have_npu && have_ddr_scratch) ? VP1902_POSTPROC_NPU_N1_DDR
                 : (have_npu && have_bram)        ? VP1902_POSTPROC_CPU_BRAM
                                                  : VP1902_POSTPROC_CPU_ONLY;
    } else if (eff_mode == VP1902_POSTPROC_NPU_N1_DDR && (!have_npu || !have_ddr_scratch)) {
        eff_mode = VP1902_POSTPROC_CPU_ONLY;
    } else if (eff_mode == VP1902_POSTPROC_CPU_BRAM && (!have_npu || !have_bram)) {
        eff_mode = VP1902_POSTPROC_CPU_ONLY;
    }

    const bool use_npu_n1 = (eff_mode == VP1902_POSTPROC_NPU_HYBRID || eff_mode == VP1902_POSTPROC_NPU_N1_DDR);
    const bool use_bram = (eff_mode == VP1902_POSTPROC_NPU_HYBRID || eff_mode == VP1902_POSTPROC_CPU_BRAM);
#if defined(FX1_VP1902) || (defined(NEON_FX1_FPGA) && defined(__riscv))
    const bool direct_hw = (port->npu_read32 == hw_pp_rd &&
                            port->npu_write32 == hw_pp_wr &&
                            port->cycles == hw_pp_cycles);
#else
    const bool direct_hw = false;
#endif

    Vp1902YoloPostprocStats st;
    memset(&st, 0, sizeof(st));
    st.mode_used = eff_mode;
    st.used_npu_n1 = use_npu_n1;
    st.used_bram_stage = use_bram;

    if (!direct_hw) {
        if (port->npu_fence) port->npu_fence(port->user);
        pp_mem_fence();
    } else {
        pp_mem_fence();
    }
    const uint32_t t_all0 = fast_pp_cycles(port, direct_hw);

    if (have_npu && (use_npu_n1 || use_bram)) {
        fast_pp_wr(port, direct_hw, PP_DMA_IE, 0u); /* Polling mode */
    }

    const uint32_t bram_sum_bus = bufs->bram_work_bus_addr + PP_BRAM_SUM_OFF;
    const uint32_t bram_cls_bus = bufs->bram_work_bus_addr + PP_BRAM_CLS_OFF;
    const uint32_t bram_work_bus = bufs->bram_work_bus_addr + PP_BRAM_WORK_OFF;
    const uint32_t bram_work_avail = use_bram ? (bufs->bram_work_bytes - PP_BRAM_WORK_OFF) : 0u;

    uint32_t active_cls_bus = bufs->cls_bus_addr;
    uint32_t sum_bus = 0u;
    uint32_t row_masks[PP_WIN_ROWS];
    uint32_t hits = 0u;

    if (use_npu_n1 && cfg->q_min < PP_Q_NONE) {
        const uint32_t t0 = fast_pp_cycles(port, direct_hw);
        const uint32_t vpr = (cfg->vpr >= 1u && cfg->vpr <= 3u) ? cfg->vpr : 1u;
        sum_bus = use_bram ? bram_sum_bus : (bufs->ddr_scratch_bus_addr + VP1902_YOLO_N1_SUM_OFF);
        const int n1_rc = pp_run_n1_npu(port, direct_hw, bufs->cls_bus_addr, sum_bus, vpr, use_bram,
                                        poll_limit, service_cb, service_user);
        st.n1_npu_cycles = fast_pp_cycles(port, direct_hw) - t0;
        if (n1_rc != 0) return n1_rc;
    } else if (use_bram && cfg->q_min < PP_Q_NONE) {
        const uint32_t t0 = fast_pp_cycles(port, direct_hw);
        if (pp_dma1d(port, direct_hw, bufs->cls_bus_addr, bram_cls_bus, VP1902_YOLO_CLS_BYTES, poll_limit) != 0) {
            return -3;
        }
        if (!direct_hw && port->npu_fence) port->npu_fence(port->user);
        pp_mem_fence();
        st.cls_dma_cycles = fast_pp_cycles(port, direct_hw) - t0;
        active_cls_bus = bram_cls_bus;
    }

    /* ---- Stage C1: Candidate extraction (ascending anchor order, SWAR 4-lane fast-skip) ---- */
    const uint32_t t_c1_0 = fast_pp_cycles(port, direct_hw);
    uint32_t K = 0u;
    bool over = false;
    const int32_t q_min = cfg->q_min;
    const uint32_t k_cap = cfg->k_cap;
    const uint32_t q_lo = (q_min < PP_Q_NONE) ? (uint32_t)(q_min + 128) : 256u;
    const bool swar_c1 = (q_min >= 0 && q_min < PP_Q_NONE);
    const uint32_t add_q = swar_c1 ? ((uint32_t)(128 - q_min) * 0x01010101u) : 0u;

    if (q_min < PP_Q_NONE) {
        if (use_npu_n1) {
            const uint8_t *sum_ptr = pp_bus_ptr(port, sum_bus);
            hits = pp_build_hit_masks(sum_ptr, cfg, row_masks);
            if (hits == 0u) {
                st.c1_scan_cycles = fast_pp_cycles(port, direct_hw) - t_c1_0;
                st.n1_hits = 0u;
                st.candidates = 0u;
                st.total_cycles = fast_pp_cycles(port, direct_hw) - t_all0;
                job->port = port;
                job->cfg = cfg;
                job->boxes_dst_bus_addr = bufs->boxes_dst_bus_addr;
                job->direct_hw = direct_hw;
                job->K = 0u;
                job->q_lo = q_lo;
                job->begin_cycles = st.total_cycles;
                job->st = st;
                job->active = true;
                return 0;
            }
            if (use_bram && hits >= 3u) {
                const uint32_t td0 = fast_pp_cycles(port, direct_hw);
                if (pp_dma1d(port, direct_hw, bufs->cls_bus_addr, bram_cls_bus, VP1902_YOLO_CLS_BYTES, poll_limit) != 0) {
                    return -3;
                }
                if (!direct_hw && port->npu_fence) port->npu_fence(port->user);
                pp_mem_fence();
                st.cls_dma_cycles = fast_pp_cycles(port, direct_hw) - td0;
                active_cls_bus = bram_cls_bus;
            }
            const uint8_t *cls_ptr = pp_bus_ptr(port, active_cls_bus);
            for (uint32_t qi = q_lo; qi < 256u; ++qi) {
                g_pp_cnt[0][qi] = 0u;
                g_pp_cnt[1][qi] = 0u;
            }
            K = pp_c1_scan_windows(cls_ptr, row_masks, q_min, k_cap, service_cb, service_user, &over);
        } else {
            /* CPU fallback scan over all 8,400 anchors (2,100 word pairs; SWAR fast-skip!). */
            const uint8_t *cls_ptr = pp_bus_ptr(port, active_cls_bus);
            for (uint32_t qi = q_lo; qi < 256u; ++qi) {
                g_pp_cnt[0][qi] = 0u;
                g_pp_cnt[1][qi] = 0u;
            }
            for (uint32_t a0 = 0u; a0 < VP1902_YOLO_ANCHORS && !over; a0 += 4u) {
                if ((a0 & 1023u) == 0u && service_cb) service_cb(service_user);
                const uint32_t w0 = pp_rd32(cls_ptr, a0);
                const uint32_t w1 = pp_rd32(cls_ptr, VP1902_YOLO_ANCHORS + a0);
                if (swar_c1) {
                    const uint32_t hb = pp_swar_ge_mask(w0, add_q) | pp_swar_ge_mask(w1, add_q);
                    if (hb == 0u) continue;
                    uint32_t lmask = pp_pack_swar4_bits(hb);
                    while (lmask != 0u) {
                        const uint32_t l = pp_ctz32(lmask);
                        lmask &= (lmask - 1u);
                        const uint32_t sh = l << 3;
                        const int32_t c0 = (int8_t)(w0 >> sh);
                        const int32_t c1 = (int8_t)(w1 >> sh);
                        const uint8_t k = (c1 > c0) ? 1u : 0u;
                        const int32_t q = k ? c1 : c0;
                        if (K == k_cap) { over = true; break; }
                        g_pp_cand[K].a = (uint16_t)(a0 + l);
                        g_pp_cand[K].k = k;
                        g_pp_cand[K].q = (int8_t)q;
                        ++g_pp_cnt[k][q + 128];
                        ++K;
                    }
                } else {
                    for (uint32_t l = 0u; l < 4u; ++l) {
                        const int32_t c0 = (int8_t)(w0 >> (8u * l));
                        const int32_t c1 = (int8_t)(w1 >> (8u * l));
                        const uint8_t k = (c1 > c0) ? 1u : 0u;
                        const int32_t q = k ? c1 : c0;
                        if (q < q_min) continue;
                        if (K == k_cap) { over = true; break; }
                        g_pp_cand[K].a = (uint16_t)(a0 + l);
                        g_pp_cand[K].k = k;
                        g_pp_cand[K].q = (int8_t)q;
                        ++g_pp_cnt[k][q + 128];
                        ++K;
                    }
                }
            }
        }
    }
    /* Subtract cls_dma_cycles from c1_scan_cycles when lazy cls DMA ran inside C1. */
    const uint32_t c1_elapsed = fast_pp_cycles(port, direct_hw) - t_c1_0;
    st.c1_scan_cycles = (use_npu_n1 && c1_elapsed >= st.cls_dma_cycles)
        ? (c1_elapsed - st.cls_dma_cycles)
        : c1_elapsed;
    st.n1_hits = hits;
    st.candidates = K;
    st.k_overflow = over;

    /* Fast empty-frame exit: zero detections -> skip C2/C3/C4 completely! */
    if (K == 0u) {
        st.total_cycles = fast_pp_cycles(port, direct_hw) - t_all0;
        job->port = port;
        job->cfg = cfg;
        job->boxes_dst_bus_addr = bufs->boxes_dst_bus_addr;
        job->direct_hw = direct_hw;
        job->K = 0u;
        job->q_lo = q_lo;
        job->begin_cycles = st.total_cycles;
        job->st = st;
        job->active = true;
        return 0;
    }

    /* ---- Stage C2: Coalesced NPU TDMA reg gather -> DATA BRAM (+ optional pack for CPU||NPU async) ---- */
    if (service_cb) service_cb(service_user);
    const bool do_pack = pack_for_async && use_bram && (bufs->bram_work_bytes >= 131072u);
    const uint32_t c2_scratch_bus = do_pack ? bufs->bram_work_bus_addr : bram_work_bus;
    const uint32_t c2_scratch_avail = do_pack ? 65536u : bram_work_avail;
    const uint32_t pack_bram_bus = do_pack ? (bufs->bram_work_bus_addr + 65536u) : 0u;
    const uint8_t *reg_ddr_ptr = pp_bus_ptr(port, bufs->reg_bus_addr);
    const uint8_t *bram_reg_ptr = use_bram ? pp_bus_ptr(port, c2_scratch_bus) : NULL;
    uint8_t *pack_bram_ptr = do_pack ? pp_bus_ptr(port, pack_bram_bus) : NULL;
    const uint32_t max_span = use_bram ? ((c2_scratch_avail / VP1902_YOLO_REG_CHANNELS) & ~3u) : 0u;

    uint32_t i = 0u;
    while (i < K) {
        if (service_cb) service_cb(service_user);
        if (use_bram && max_span >= 8u) {
            const uint32_t a_lo = (uint32_t)g_pp_cand[i].a & ~3u;
            uint32_t j = i;
            uint32_t unique_quads = 1u;
            uint32_t last_q = a_lo;
            while (j + 1u < K) {
                const uint32_t next_a = g_pp_cand[j + 1u].a;
                const uint32_t next_q = next_a & ~3u;
                const uint32_t next_hi = next_q + 4u;
                if ((next_a - g_pp_cand[j].a) > PP_REG_COALESCE_GAP || (next_hi - a_lo) > max_span) {
                    break;
                }
                if (next_q != last_q) {
                    ++unique_quads;
                    last_q = next_q;
                }
                ++j;
            }
            const uint32_t a_hi = ((uint32_t)g_pp_cand[j].a & ~3u) + 4u;
            const uint32_t span = a_hi - a_lo;

            if (unique_quads >= 2u) {
                const uint32_t td0 = fast_pp_cycles(port, direct_hw);
                const int grc = pp_tdma_exec(port, direct_hw, 0u,
                                             bufs->reg_bus_addr + a_lo, c2_scratch_bus,
                                             VP1902_YOLO_REG_CHANNELS, 1u, 1u, span,
                                             VP1902_YOLO_ANCHORS, span,
                                             0u, 0u, 0u, 0u, 0u, 0u, 0u,
                                             poll_limit, service_cb, service_user);
                if (!direct_hw && port->npu_fence) port->npu_fence(port->user);
                pp_mem_fence();
                st.c2_dma_cycles += fast_pp_cycles(port, direct_hw) - td0;
                if (grc != 0) return -30;
                ++st.reg_dma_descs;
                st.reg_dma_bytes += span * VP1902_YOLO_REG_CHANNELS;

                const uint32_t tc0 = fast_pp_cycles(port, direct_hw);
                if (do_pack) {
                    for (uint32_t m = i; m <= j; ++m) {
                        pp_pack_reg64(bram_reg_ptr + ((uint32_t)g_pp_cand[m].a - a_lo), span, pack_bram_ptr + m * 64u);
                    }
                } else {
                    for (uint32_t m = i; m <= j; ++m) {
                        if ((m & 7u) == 7u && service_cb) service_cb(service_user);
                        const uint32_t rel = (uint32_t)g_pp_cand[m].a - a_lo;
                        pp_decode_dfl_from_buf(bram_reg_ptr + rel, span, &g_pp_cand[m]);
                    }
                }
                st.c2_dfl_cycles += fast_pp_cycles(port, direct_hw) - tc0;
                i = j + 1u;
                continue;
            }
            const uint32_t tc0 = fast_pp_cycles(port, direct_hw);
            if (do_pack) {
                for (uint32_t m = i; m <= j; ++m) {
                    pp_pack_reg64(reg_ddr_ptr + (uint32_t)g_pp_cand[m].a, VP1902_YOLO_ANCHORS, pack_bram_ptr + m * 64u);
                }
            } else {
                pp_decode_dfl_quad_ddr(reg_ddr_ptr, i, j);
            }
            st.c2_dfl_cycles += fast_pp_cycles(port, direct_hw) - tc0;
            i = j + 1u;
        } else {
            const uint32_t q_base = (uint32_t)g_pp_cand[i].a & ~3u;
            uint32_t j = i;
            while (j + 1u < K && (((uint32_t)g_pp_cand[j + 1u].a & ~3u) == q_base)) {
                ++j;
            }
            const uint32_t tc0 = fast_pp_cycles(port, direct_hw);
            pp_decode_dfl_quad_ddr(reg_ddr_ptr, i, j);
            st.c2_dfl_cycles += fast_pp_cycles(port, direct_hw) - tc0;
            i = j + 1u;
        }
    }

    job->port = port;
    job->cfg = cfg;
    job->service_cb = service_cb;
    job->service_user = service_user;
    job->boxes_dst_bus_addr = bufs->boxes_dst_bus_addr;
    job->bram_work_bus = bram_work_bus;
    job->bram_work_avail = bram_work_avail;
    job->pack_bram_bus = pack_bram_bus;
    job->poll_limit = poll_limit;
    job->K = K;
    job->q_lo = q_lo;
    job->begin_cycles = fast_pp_cycles(port, direct_hw) - t_all0;
    job->direct_hw = direct_hw;
    job->use_bram = use_bram;
    job->reg_packed_in_bram = do_pack;
    job->st = st;
    job->active = true;
    return 0;
}

int vp1902_yolo_postproc_step(Vp1902YoloPostprocJob *job,
                              bool allow_dma_writeback,
                              vp1902_pp_yield_fn should_yield,
                              void *yield_user,
                              Vp1902YoloPostprocStats *stats_out)
{
    if (!job || !job->active || !job->port || !job->cfg) return -1;
    const Vp1902YoloPostprocPort *port = job->port;
    const Vp1902YoloPostprocConfig *cfg = job->cfg;
    const bool direct_hw = job->direct_hw;
    const uint32_t K = job->K;
    const uint32_t q_lo = job->q_lo;

    if (K == 0u) {
        job->active = false;
        if (stats_out) *stats_out = job->st;
        return 0;
    }

    const uint32_t t_fin0 = fast_pp_cycles(port, direct_hw);

    /* Phase 0: Packed BRAM C2 DFL decode (yields per candidate ~110 us). */
    if (job->phase == 0u) {
        if (job->reg_packed_in_bram && job->dfl_done < K) {
            const uint32_t tc0 = fast_pp_cycles(port, direct_hw);
            const uint8_t *pack_ptr = pp_bus_ptr(port, job->pack_bram_bus);
            for (uint32_t m = job->dfl_done; m < K; ++m) {
                if ((m & 7u) == 7u && job->service_cb) job->service_cb(job->service_user);
                if (should_yield && should_yield(yield_user)) {
                    const uint32_t now = fast_pp_cycles(port, direct_hw);
                    job->dfl_done = m;
                    job->st.c2_dfl_cycles += now - tc0;
                    job->finish_cycles += now - t_fin0;
                    return 1;
                }
                pp_decode_dfl_packed64(pack_ptr + m * 64u, &g_pp_cand[m]);
            }
            job->dfl_done = K;
            job->st.c2_dfl_cycles += fast_pp_cycles(port, direct_hw) - tc0;
        }
        job->phase = 1u;
    }

    /* Phase 1: Per-class Counting Sort + Flat-SoA box scatter. */
    if (job->phase == 1u) {
        if (should_yield && should_yield(yield_user)) {
            job->finish_cycles += fast_pp_cycles(port, direct_hw) - t_fin0;
            return 1;
        }
        const uint32_t t_c3_0 = fast_pp_cycles(port, direct_hw);
        uint32_t pos = 0u;
        const int32_t qi_lo = (int32_t)q_lo;
        for (uint32_t k = 0u; k < 2u; ++k) {
            for (int32_t qi = 255; qi >= qi_lo; --qi) {
                const uint32_t c = g_pp_cnt[k][qi];
                g_pp_cnt[k][qi] = (uint16_t)pos;
                pos += c;
            }
        }
        uint32_t n0 = 0u;
        uint32_t max_area = 0u;
        for (uint32_t n = 0u; n < K; ++n) {
            const YoloCand *c = &g_pp_cand[n];
            const uint32_t dst = g_pp_cnt[c->k][c->q + 128]++;
            g_pp_order[dst] = (uint16_t)n;
            const int32_t bw = (int32_t)c->x2 - (int32_t)c->x1;
            const int32_t bh = (int32_t)c->y2 - (int32_t)c->y1;
            const uint32_t ar = (bw > 0 && bh > 0) ? ((uint32_t)bw * (uint32_t)bh) : 0u;
            g_pp_nms_box[dst].x1 = c->x1;
            g_pp_nms_box[dst].y1 = c->y1;
            g_pp_nms_box[dst].x2 = c->x2;
            g_pp_nms_box[dst].y2 = c->y2;
            g_pp_nms_box[dst].area = ar;
            if (ar > max_area) max_area = ar;
            if (c->k == 0u) ++n0;
        }
        const uint32_t words = (K + 31u) >> 5;
        for (uint32_t w = 0u; w < words; ++w) {
            g_pp_alive[w] = ~0u;
            g_pp_keep[w] = 0u;
        }
        const uint64_t nd_u64 = (uint64_t)cfg->nms_n + (uint64_t)cfg->nms_d;
        job->fast_u32 = (nd_u64 * (uint64_t)max_area <= 0x7FFFFFFFull) &&
                        ((uint64_t)cfg->nms_n * (uint64_t)max_area * 2ull <= 0xFFFFFFFFull);
        job->n0 = n0;
        job->nms_t = 0u;
        job->nms_kept = 0u;
        job->nms_evals = 0u;
        job->st.c3_nms_cycles += fast_pp_cycles(port, direct_hw) - t_c3_0;
        job->phase = 2u;
    }

    /* Phase 2: Resumable NMS class 0 (HEAD). */
    if (job->phase == 2u) {
        const uint32_t tn0 = fast_pp_cycles(port, direct_hw);
        const bool done0 = pp_nms_step(&job->nms_t, job->n0, cfg, job->fast_u32,
                                       &job->nms_kept, &job->nms_evals, should_yield, yield_user,
                                       job->service_cb, job->service_user);
        const uint32_t now = fast_pp_cycles(port, direct_hw);
        job->st.c3_nms_cycles += now - tn0;
        if (!done0) {
            job->finish_cycles += now - t_fin0;
            return 1;
        }
        job->nms_t = job->n0;
        job->phase = 3u;
    }

    /* Phase 3: Resumable NMS class 1 (PERSON). */
    if (job->phase == 3u) {
        const uint32_t tn1 = fast_pp_cycles(port, direct_hw);
        const bool done1 = pp_nms_step(&job->nms_t, K, cfg, job->fast_u32,
                                       &job->nms_kept, &job->nms_evals, should_yield, yield_user,
                                       job->service_cb, job->service_user);
        const uint32_t now = fast_pp_cycles(port, direct_hw);
        job->st.c3_nms_cycles += now - tn1;
        if (!done1) {
            job->finish_cycles += now - t_fin0;
            return 1;
        }
        job->st.kept_nms = job->nms_kept;
        job->st.iou_evals = job->nms_evals;
        job->phase = 4u;
    }

    /* Phase 4: Merge (q desc, class 0 first), restore to ISP pixels, 0-ULP FP32 emit. */
    if (should_yield && should_yield(yield_user)) {
        job->finish_cycles += fast_pp_cycles(port, direct_hw) - t_fin0;
        return 1;
    }

    const uint32_t n0 = job->n0;
    Vp1902YoloPostprocStats st = job->st;
    job->active = false;

    const uint32_t t_c4_0 = fast_pp_cycles(port, direct_hw);
    const bool stage_boxes_in_bram =
        (allow_dma_writeback && job->use_bram && job->bram_work_avail >= VP1902_YOLO_BBOX_PAYLOAD_MAX);
    uint8_t *emit_ptr = stage_boxes_in_bram
        ? pp_bus_ptr(port, job->bram_work_bus)
        : pp_bus_ptr(port, job->boxes_dst_bus_addr);

    uint32_t i0 = 0u;
    uint32_t i1 = n0;
    uint32_t count = 0u;
    bool truncated = false;

    for (;;) {
        while (i0 < n0 && !pp_bit_get(g_pp_keep, i0)) ++i0;
        while (i1 < K && !pp_bit_get(g_pp_keep, i1)) ++i1;
        if (i0 >= n0 && i1 >= K) break;

        uint32_t t;
        if (i1 >= K || (i0 < n0 && g_pp_cand[g_pp_order[i0]].q >= g_pp_cand[g_pp_order[i1]].q)) {
            t = i0++;
        } else {
            t = i1++;
        }
        const YoloCand *c = &g_pp_cand[g_pp_order[t]];
        const int32_t X1 = pp_restore_q4(c->x1, cfg->p_x_q4, cfg->m_x_q16, cfg->crop_x_q4, cfg->w_lim_q4);
        const int32_t X2 = pp_restore_q4(c->x2, cfg->p_x_q4, cfg->m_x_q16, cfg->crop_x_q4, cfg->w_lim_q4);
        const int32_t Y1 = pp_restore_q4(c->y1, cfg->p_y_q4, cfg->m_y_q16, cfg->crop_y_q4, cfg->h_lim_q4);
        const int32_t Y2 = pp_restore_q4(c->y2, cfg->p_y_q4, cfg->m_y_q16, cfg->crop_y_q4, cfg->h_lim_q4);
        if (X2 <= X1 || Y2 <= Y1) continue;

        if (count >= cfg->max_det) {
            truncated = true;
            break;
        }
        const uint32_t off = count * VP1902_YOLO_BBOX_RECORD_SIZE;
        pp_wr32(emit_ptr, off +  0u, (uint32_t)c->k);
        pp_wr32(emit_ptr, off +  4u, vp1902_yolo_postproc_sig_f32_bits(c->q));
        pp_wr32(emit_ptr, off +  8u, vp1902_yolo_postproc_q4_to_f32_bits((uint32_t)X1));
        pp_wr32(emit_ptr, off + 12u, vp1902_yolo_postproc_q4_to_f32_bits((uint32_t)Y1));
        pp_wr32(emit_ptr, off + 16u, vp1902_yolo_postproc_q4_to_f32_bits((uint32_t)X2));
        pp_wr32(emit_ptr, off + 20u, vp1902_yolo_postproc_q4_to_f32_bits((uint32_t)Y2));
        ++count;
        if ((count & 31u) == 31u && job->service_cb) job->service_cb(job->service_user);
    }

    if (stage_boxes_in_bram && count > 0u) {
        const uint32_t payload_bytes = count * VP1902_YOLO_BBOX_RECORD_SIZE;
        if (count >= 3u) {
            const uint32_t aligned_bytes = (payload_bytes + 15u) & ~15u;
            for (uint32_t o = payload_bytes; o < aligned_bytes; o += 4u) {
                pp_wr32(emit_ptr, o, 0u);
            }
            pp_mem_fence();
            if (!direct_hw && port->npu_fence) port->npu_fence(port->user);
            if (pp_dma1d(port, direct_hw, job->bram_work_bus, job->boxes_dst_bus_addr, aligned_bytes, job->poll_limit) != 0) {
                return -31;
            }
        } else {
            uint8_t *dst_ddr = pp_bus_ptr(port, job->boxes_dst_bus_addr);
            for (uint32_t o = 0u; o < payload_bytes; o += 4u) {
                pp_wr32(dst_ddr, o, pp_rd32(emit_ptr, o));
            }
        }
    }

    if (!direct_hw && port->npu_fence) port->npu_fence(port->user);
    pp_mem_fence();
    const uint32_t t_fin_end = fast_pp_cycles(port, direct_hw);
    st.c4_emit_cycles = t_fin_end - t_c4_0;
    st.bbox_count = count;
    st.truncated = truncated;
    st.total_cycles = job->begin_cycles + job->finish_cycles + (t_fin_end - t_fin0);

    if (stats_out) *stats_out = st;
    return 0;
}

int vp1902_yolo_postproc_finish(Vp1902YoloPostprocJob *job,
                                bool allow_dma_writeback,
                                Vp1902YoloPostprocStats *stats_out)
{
    return vp1902_yolo_postproc_step(job, allow_dma_writeback, NULL, NULL, stats_out);
}

int vp1902_yolo_postproc_run(const Vp1902YoloPostprocPort *port,
                             const Vp1902YoloPostprocConfig *cfg,
                             const Vp1902YoloPostprocBuffers *bufs,
                             vp1902_pp_service_fn service_cb,
                             void *service_user,
                             Vp1902YoloPostprocStats *stats_out)
{
    Vp1902YoloPostprocJob job;
    const int rc = vp1902_yolo_postproc_begin(port, cfg, bufs, false, service_cb, service_user, &job);
    if (rc != 0) return rc;
    return vp1902_yolo_postproc_finish(&job, true, stats_out);
}
